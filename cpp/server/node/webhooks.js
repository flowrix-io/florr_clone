// Linked into the Node server only. Public readers have a connection-local
// filter. Only operator-provisioned receivers ever get the full event or an
// outbound HTTPS request. Both use the same source mask across the cluster.
Module.createWebhooks = (databasePath) => {
    const crypto = require('crypto');
    const fs = require('fs');
    const path = require('path');
    const base = '/api/v1/webhooks';
    const events = ['chat.message', 'craft.result', 'mob.spawn'];
    const websocket = { path: '/ws', protocol: 'flowrix.events.v1',
                        events: ['chat.message', 'craft.result', 'mob.spawn'] };
    // Keep in rarityName() order. Bits 0 and 1 belong to chat and crafts.
    const rarities = ['common', 'uncommon', 'rare', 'epic', 'legendary', 'mythic',
                      'ultra', 'super', 'eternal', 'apex', 'universal'];
    const directory = databasePath + '.webhooks';
    const clients = new Map();
    const readers = new Set();
    const digest = value => crypto.createHash('sha256').update(value).digest('hex');
    let closed = false;
    let mask = 0;

    function preferences(value, allowed = events) {
        if (!value || !Array.isArray(value.events) || !value.events.length ||
            Object.keys(value).some(k => k !== 'events' && k !== 'minMobRarity') ||
            value.events.some(name => !allowed.includes(name)) ||
            new Set(value.events).size !== value.events.length) throw new Error();
        const prefs = { events: value.events };
        if (value.minMobRarity !== undefined) {
            if (!value.events.includes('mob.spawn') || !rarities.includes(value.minMobRarity))
                throw new Error();
            prefs.minMobRarity = value.minMobRarity;
        }
        return prefs;
    }

    function eventBits(prefs) {
        let bits = 0;
        if (prefs.events.includes('chat.message')) bits |= 1;
        if (prefs.events.includes('craft.result')) bits |= 2;
        if (prefs.events.includes('mob.spawn')) {
            for (let i = rarities.indexOf(prefs.minMobRarity || 'common'); i < rarities.length; ++i)
                bits |= 4 << i;
        }
        return bits;
    }

    function refreshMask() {
        mask = 0;
        for (const c of clients.values()) mask |= c.subscription?.bits || 0;
        for (const reader of readers) mask |= reader.bits;
    }

    function configure(client, prefs) {
        // An update, unsubscribe or cluster role change invalidates queued work
        // and retries, even when this token subscribes again immediately.
        const old = client.subscription;
        if (old) {
            clearTimeout(old.retry);
            old.request?.abort();
        }
        client.subscription = prefs
            ? { prefs, bits: eventBits(prefs), pending: [], busy: false, dropped: 0, delivered: 0 }
            : null;
        refreshMask();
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
            const headers = { 'Access-Control-Allow-Origin': '*', 'Access-Control-Allow-Methods': 'GET' };
            if (req.method === 'OPTIONS') return reply(204, undefined, headers);
            if (req.method !== 'GET') return reply(405, undefined, { Allow: 'GET, OPTIONS' });
            return reply(200, { version: 1, events, rarities, websocket }, headers);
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

    // Project each public payload from scratch, even for trusted publishers.
    // New webhook fields and nested objects must never become public by accident.
    function publicData(type, data) {
        if (type === 'chat.message' && data.channel === 'global' &&
            typeof data.author === 'string' && data.author.length > 0 && data.author.length <= 128 &&
            typeof data.text === 'string' && data.text.length > 0 && data.text.length <= 200 &&
            !data.text.startsWith('/')) {
            return { channel: 'global', author: data.author, text: data.text };
        }
        if (type === 'craft.result' && typeof data.success === 'boolean' &&
            ['table', 'oracle', 'assembler', 'titan'].includes(data.method)) {
            return { method: data.method, success: data.success };
        }
        // Rarity has already been checked against the public ladder in publish().
        const id = value => typeof value === 'string' && /^[a-zA-Z0-9_+-]{1,64}$/.test(value);
        if (type === 'mob.spawn' && id(data.mob) && id(data.biome) &&
            !['custom', 'admin_arena', 'trials'].includes(data.biome)) {
            return { mob: data.mob, rarity: data.rarity, biome: data.biome };
        }
        return null;
    }

    // One ephemeral subscription per socket. No persistent state, delivery
    // destinations, credentials or game session are involved in this path.
    function openStream(address, send, disconnect) {
        if (closed || readers.size >= 128) return null;
        let peers = 0;
        for (const r of readers) if (r.address === address && ++peers >= 8) return null;

        let commands = 0, resetAt = 0;
        let idle, flush;
        const reader = { address, bits: 0, pending: [], dropped: 0, enqueue, stop };
        readers.add(reader);

        function reset(bits) {
            clearTimeout(idle);
            clearTimeout(flush);
            reader.pending.length = 0;
            reader.dropped = 0;
            reader.bits = bits;
            refreshMask();
            if (!bits && readers.has(reader)) idle = setTimeout(() => stop(1008), 10000);
        }

        function detach() {
            if (readers.delete(reader)) reset(0);
        }

        function stop(code) {
            detach();
            disconnect(code);
        }

        // Bound both the backlog and how often a burst can trigger writes.
        function enqueue(event) {
            if (reader.pending.length >= 32) {
                ++reader.dropped;
                return;
            }
            reader.pending.push(event);
            if (reader.pending.length === 1) {
                flush = setTimeout(() => {
                    send({ op: 'events', events: reader.pending, dropped: reader.dropped });
                    reader.pending = [];
                    reader.dropped = 0;
                }, 100);
            }
        }

        function receive(text) {
            if (!readers.has(reader)) return;
            const now = Date.now();
            if (now >= resetAt) {
                commands = 0;
                resetAt = now + 60000;
            }
            if (++commands > 30) return stop(1008);
            let prefs;
            try {
                const { op, ...params } = JSON.parse(text);
                if (op === 'subscribe') prefs = preferences(params, websocket.events);
                else if (op !== 'unsubscribe' || Object.keys(params).length) throw new Error();
            } catch {
                return send({ op: 'error', error: 'Invalid subscription request' });
            }
            // Repeated unsubscribe requests cannot extend the idle deadline.
            if (prefs || reader.bits) reset(prefs ? eventBits(prefs) : 0);
            send(prefs ? { op: 'subscribed', ...prefs } : { op: 'unsubscribed' });
        }

        const ready = { op: 'ready', version: 1, events: websocket.events, rarities };
        reset(0);
        return { ready, receive, detach };
    }

    function publish(type, json) {
        if (!mask || !events.includes(type)) return;
        let data;
        try { data = JSON.parse(json); } catch { return; }
        if (!data || typeof data !== 'object' || Array.isArray(data)) return;
        const tier = type === 'mob.spawn' ? rarities.indexOf(data.rarity) : 0;
        if (tier < 0) return;
        const bit = type === 'mob.spawn' ? 4 << tier : type === 'craft.result' ? 2 : 1;
        if (!(mask & bit)) return;
        const event = { type, timestamp: Date.now(), data };
        if (readers.size) {
            const fields = publicData(type, data);
            if (fields) {
                const item = { type, timestamp: event.timestamp, data: fields };
                for (const reader of readers) if (reader.bits & bit) reader.enqueue(item);
            }
        }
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
        for (const reader of readers) reader.stop(1001);
        for (const client of clients.values()) configure(client, null);
    }
    return { handle, publish, close, websocket, openStream, get mask() { return mask; } };
};
