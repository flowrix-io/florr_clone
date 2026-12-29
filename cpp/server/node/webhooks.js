// Linked into the Node server only. Each bearer token controls exactly one
// operator-provisioned HTTPS destination. No URL ever comes from HTTP input.
Module.createWebhooks = (databasePath) => {
    const crypto = require('crypto');
    const fs = require('fs');
    const path = require('path');
    const base = '/api/v1/webhooks';
    const events = ['chat.message', 'craft.result', 'mob.spawn'];
    // Keep in rarityName() order. Bits 0 and 1 belong to chat and crafts.
    const rarities = ['common', 'uncommon', 'rare', 'epic', 'legendary', 'mythic',
                      'ultra', 'super', 'eternal', 'apex', 'universal'];
    const directory = databasePath + '.webhooks';
    const clients = new Map();
    const digest = value => crypto.createHash('sha256').update(value).digest('hex');
    let closed = false;
    let mask = 0;

    function preferences(value) {
        if (!value || !Array.isArray(value.events) || !value.events.length ||
            Object.keys(value).some(k => k !== 'events' && k !== 'minMobRarity') ||
            value.events.some(name => !events.includes(name)) ||
            new Set(value.events).size !== value.events.length) throw new Error();
        const prefs = { events: value.events };
        if (value.minMobRarity !== undefined) {
            if (!value.events.includes('mob.spawn') || !rarities.includes(value.minMobRarity))
                throw new Error();
            prefs.minMobRarity = value.minMobRarity;
        }
        return prefs;
    }

    function configure(client, prefs) {
        // An update, unsubscribe or cluster role change invalidates queued work
        // and retries, even when this token subscribes again immediately.
        const old = client.subscription;
        if (old) {
            clearTimeout(old.retry);
            old.request?.abort();
        }
        client.subscription = null;
        if (prefs) {
            let bits = 0;
            if (prefs.events.includes('chat.message')) bits |= 1;
            if (prefs.events.includes('craft.result')) bits |= 2;
            if (prefs.events.includes('mob.spawn')) {
                for (let i = rarities.indexOf(prefs.minMobRarity || 'common'); i < rarities.length; ++i)
                    bits |= 4 << i;
            }
            client.subscription = { prefs, bits, pending: [], busy: false, dropped: 0, delivered: 0 };
        }
        mask = 0;
        for (const c of clients.values()) mask |= c.subscription?.bits || 0;
    }

    try {
        const config = JSON.parse(process.env.FLIX_WEBHOOKS || '[]');
        if (!Array.isArray(config) || config.length > 32) throw new Error();
        const keys = new Set();
        for (const { url: address, token, secret } of config) {
            const target = new URL(address);
            if (typeof address !== 'string' || !address.startsWith('https://') ||
                target.protocol !== 'https:' || target.username || target.password ||
                address.includes('#')) throw new Error();
            const url = target.href;
            for (const key of [token, secret]) {
                if (typeof key !== 'string' || !/^[A-Za-z0-9_-]{32,128}$/.test(key) ||
                    keys.has(key)) throw new Error();
                keys.add(key);
            }
            // Save only the event selection. Changing the URL can't transfer
            // a previous destination's opt-in to a different receiver.
            const file = path.join(directory, digest(token + '\n' + url) + '.json');
            const client = { url, secret, file, resetAt: 0, writes: 0 };
            clients.set(digest(token), client);
            if (fs.existsSync(file)) {
                try {
                    configure(client, preferences(JSON.parse(fs.readFileSync(file, 'utf8'))));
                } catch {
                    console.warn('[webhooks] Cannot restore a subscription');
                }
            }
        }
    } catch {
        console.warn('[webhooks] Invalid FLIX_WEBHOOKS configuration, delivery disabled');
        clients.clear();
        mask = 0;
    }

    function handle(req, res, url) {
        const reply = (status, body, headers = {}) => {
            res.writeHead(status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store',
                                    ...headers });
            res.end(body === undefined ? undefined : JSON.stringify(body));
        };
        if (closed) return reply(503);
        if (url === base + '/events') {
            if (req.method !== 'GET') return reply(405, undefined, { Allow: 'GET' });
            return reply(200, { version: 1, events, rarities });
        }
        if (url !== base) return reply(404);
        if (!clients.size) return reply(503, { error: 'Webhooks are disabled' });
        const bearer = /^Bearer ([A-Za-z0-9_-]{32,128})$/i.exec(req.headers.authorization || '');
        const client = bearer && clients.get(digest(bearer[1]));
        if (!client) return reply(401, { error: 'Invalid token' }, { 'WWW-Authenticate': 'Bearer' });
        if (req.method === 'GET') {
            const sub = client.subscription;
            if (!sub) return reply(404, { error: 'No subscription' });
            return reply(200, { ...sub.prefs, delivered: sub.delivered, dropped: sub.dropped });
        }
        if (!['POST', 'PUT', 'DELETE'].includes(req.method))
            return reply(405, undefined, { Allow: 'GET, POST, PUT, DELETE' });
        const now = Date.now();
        if (now >= client.resetAt) {
            client.writes = 0;
            client.resetAt = now + 60000;
        }
        if (++client.writes > 30) return reply(429, { error: 'Too many changes' });
        if (req.method === 'DELETE') {
            try {
                fs.rmSync(client.file, { force: true });
                configure(client, null);
                return reply(204);
            } catch {
                return reply(503, { error: 'Cannot remove subscription' });
            }
        }
        if ((req.headers['content-type'] || '').split(';')[0].trim().toLowerCase() !== 'application/json')
            return reply(415, { error: 'Expected application/json' });
        const chunks = [];
        let size = 0;
        req.on('error', () => {});
        req.on('data', chunk => {
            size += chunk.length;
            if (size <= 4096) chunks.push(chunk);
        });
        req.on('end', () => {
            if (closed) return reply(503);
            if (size > 4096) return reply(413);
            let prefs;
            try {
                prefs = preferences(JSON.parse(Buffer.concat(chunks).toString('utf8')));
            } catch {
                return reply(400, { error: 'Invalid events or minMobRarity' });
            }
            const existing = client.subscription;
            if (existing && req.method === 'POST') return reply(409, { error: 'Already subscribed' });
            const json = JSON.stringify(prefs);
            if (existing && JSON.stringify(existing.prefs) === json) return reply(200, prefs);
            try {
                fs.mkdirSync(directory, { recursive: true, mode: 0o700 });
                fs.writeFileSync(client.file + '.tmp', json, { mode: 0o600 });
                fs.renameSync(client.file + '.tmp', client.file);
            } catch {
                return reply(503, { error: 'Cannot save subscription' });
            }
            configure(client, prefs);
            reply(existing ? 200 : 201, prefs);
        });
    }

    // One in-flight batch per receiver keeps order without tying other
    // receivers to it. Retries reuse the exact bytes, signature and delivery ID.
    async function deliver(client, sub, batch, attempt = 0) {
        if (client.subscription !== sub) return;
        let retry = false;
        let ok = false;
        try {
            sub.request = new AbortController();
            const response = await fetch(client.url, {
                method: 'POST', redirect: 'manual',
                signal: AbortSignal.any([sub.request.signal, AbortSignal.timeout(5000)]),
                headers: { 'Content-Type': 'application/json', 'X-Flowrix-Signature': batch.signature },
                body: batch.body,
            });
            ok = response.status >= 200 && response.status < 300;
            retry = response.status === 429 || response.status >= 500;
            if (response.body) await response.body.cancel();
        } catch {
            retry = true;
        }
        if (client.subscription !== sub) return;
        if (!ok && retry && attempt < 2) {
            sub.retry = setTimeout(() => deliver(client, sub, batch, attempt + 1),
                                   attempt === 0 ? 1000 : 4000);
            return;
        }
        if (ok) sub.delivered += batch.count;
        else sub.dropped += batch.count;
        sub.busy = false;
        schedule(client, sub);
    }

    function schedule(client, sub) {
        if (sub.busy || !sub.pending.length) return;
        sub.busy = true;
        setImmediate(() => {
            if (client.subscription !== sub) return;
            const items = sub.pending.splice(0, 32);
            const body = JSON.stringify({ version: 1, id: crypto.randomUUID(), events: items });
            const signature = 'sha256=' + crypto.createHmac('sha256', client.secret)
                                                .update(body).digest('hex');
            deliver(client, sub, { body, signature, count: items.length });
        });
    }

    function publish(type, json) {
        if (!mask || !events.includes(type)) return;
        let data;
        try { data = JSON.parse(json); } catch { return; }
        if (!data || typeof data !== 'object' || Array.isArray(data)) return;
        const tier = type === 'mob.spawn' ? rarities.indexOf(data.rarity) : 0;
        if (tier < 0) return;
        const bit = type === 'mob.spawn' ? 4 << tier : type === 'craft.result' ? 2 : 1;
        const event = { type, timestamp: Date.now(), data };
        for (const client of clients.values()) {
            const sub = client.subscription;
            if (!sub || !(sub.bits & bit)) continue;
            if (sub.pending.length >= 512) {
                ++sub.dropped;
                continue;
            }
            sub.pending.push(event);
            schedule(client, sub);
        }
    }

    function close() {
        closed = true;
        for (const client of clients.values()) configure(client, null);
    }
    return { handle, publish, close, get mask() { return mask; } };
};
