// Linked into server.js with --pre-js. Updates install dist/ without npm.
// Web Push state belongs to the browser, separate from account saves/backups.
Module.createWebPush = (databasePath) => {
    const crypto = require('crypto');
    const fs = require('fs');
    const path = require('path');
    const directory = databasePath + '.webpush';
    const keyPath = path.join(directory, 'vapid.pem');
    const subject = process.env.FLIX_PUSH_SUBJECT || 'https://flowrix.sussybite.dev';
    const subscriptions = new Map();
    const fileFor = (endpoint) => path.join(directory,
        crypto.createHash('sha256').update(endpoint).digest('hex') + '.json');

    // The endpoint is untrusted input, never a general-purpose URL to fetch.
    // Accept only browser push services on their default HTTPS port, with no
    // credentials or redirects. Check the public point before storing it.
    function parseSubscription({ endpoint, keys: { p256dh, auth }, muted }) {
        // One bit per net::NotificationKind, Generic through UniversalSpawn.
        // Older clients and stored subscriptions omit the mask.
        if (muted !== undefined && (!Number.isInteger(muted) || muted < 0 || muted > 0x7f)) {
            throw new Error();
        }
        if (typeof endpoint !== 'string' || endpoint.length > 2048 ||
            typeof auth !== 'string' || typeof p256dh !== 'string') throw new Error();
        const url = new URL(endpoint);
        const host = url.hostname;
        const allowed = (host === 'fcm.googleapis.com' && /^\/(fcm\/send|wp)\//.test(url.pathname)) ||
            (host === 'updates.push.services.mozilla.com' && url.pathname.startsWith('/wpush/')) ||
            host === 'web.push.apple.com' || host.endsWith('.notify.windows.com');
        if (!allowed || url.protocol !== 'https:' || url.port || url.username || url.password ||
            url.hash || url.pathname === '/' || url.href !== endpoint) throw new Error();
        const point = Buffer.from(p256dh, 'base64url');
        const secret = Buffer.from(auth, 'base64url');
        if (point.length !== 65 || point[0] !== 4 || point.toString('base64url') !== p256dh ||
            secret.length !== 16 || secret.toString('base64url') !== auth) throw new Error();
        crypto.ECDH.convertKey(point, 'prime256v1');
        return { endpoint, keys: { p256dh, auth }, muted };
    }

    let privateKey, publicKey;
    function loadKey(create = true) {
        if (privateKey) return;
        fs.mkdirSync(directory, { recursive: true, mode: 0o700 });
        if (create && !fs.existsSync(keyPath)) {
            const pair = crypto.generateKeyPairSync('ec', { namedCurve: 'prime256v1' });
            fs.writeFileSync(keyPath, pair.privateKey.export({ format: 'pem', type: 'pkcs8' }),
                             { flag: 'wx', mode: 0o600 });
        }
        const key = crypto.createPrivateKey(fs.readFileSync(keyPath));
        const { x, y } = crypto.createPublicKey(key).export({ format: 'jwk' });
        publicKey = Buffer.concat([Buffer.from([4]), Buffer.from(x, 'base64url'),
                                   Buffer.from(y, 'base64url')]).toString('base64url');
        privateKey = key;
    }

    // First use creates the key. A missing or unreadable existing key must
    // never take down the game or silently re-sign existing subscriptions.
    try {
        if (fs.existsSync(directory)) {
            loadKey(false);
            for (const name of fs.readdirSync(directory)) {
                if (!name.endsWith('.json')) continue;
                try {
                    const file = path.join(directory, name);
                    const sub = parseSubscription(JSON.parse(fs.readFileSync(file, 'utf8')));
                    if (fileFor(sub.endpoint) === file) subscriptions.set(sub.endpoint, sub);
                } catch {
                    console.warn('[push] Skipping invalid subscription');
                }
            }
        }
    } catch {
        console.warn('[push] Cannot read Web Push state');
        return null;
    }

    function remove(sub) {
        fs.rmSync(fileFor(sub.endpoint), { force: true });
        subscriptions.delete(sub.endpoint);
    }

    // Bound writes for anonymous signups and preference changes. A refresh
    // without preferences must never clear a newer client's choices.
    let resetAt = 0;
    const writes = new Map();
    function update(req, text, reply) {
        let sub, sync;
        try {
            const data = JSON.parse(text);
            sub = parseSubscription(data);
            sync = data.sync === true;
        } catch {
            return reply(400);
        }
        const old = subscriptions.get(sub.endpoint);
        if (old && (sub.keys.auth !== old.keys.auth || sub.keys.p256dh !== old.keys.p256dh)) {
            return reply(403);
        }
        if (req.method === 'DELETE') {
            if (old) remove(old);
            return reply(204);
        }
        // At startup the browser's copy is only a fallback for a rotated
        // endpoint. A stale tab must not overwrite a saved preference.
        if (old && sync) return reply(200, String(old.muted ?? 0));
        if (!old || (sub.muted !== undefined && sub.muted !== (old.muted ?? 0))) {
            const now = Date.now();
            if (now >= resetAt) {
                writes.clear();
                resetAt = now + 60000;
            }
            const ip = req.socket.remoteAddress;
            const count = writes.get(ip) || 0;
            if (count >= 30 || (!old && subscriptions.size >= 4096)) return reply(429);
            writes.set(ip, count + 1);
            loadKey();
            const file = fileFor(sub.endpoint);
            fs.writeFileSync(file + '.tmp', JSON.stringify(sub), { mode: 0o600 });
            fs.renameSync(file + '.tmp', file);
            // Queued deliveries refer to this object. Keep unrelated alerts
            // in flight when just one category changes.
            if (old) old.muted = sub.muted;
            else subscriptions.set(sub.endpoint, sub);
        }
        return sync ? reply(200, String(sub.muted ?? 0)) : reply(204);
    }

    function handle(req, res, url) {
        const reply = (status, body) => {
            res.writeHead(status, { 'Content-Type': 'text/plain', 'Cache-Control': 'no-store' });
            res.end(body);
        };
        if (url === '/push/key' && req.method === 'GET') {
            try {
                loadKey();
                return reply(200, publicKey);
            } catch {
                return reply(503);
            }
        }
        if (url !== '/push/subscription') return reply(404);
        if (req.method !== 'POST' && req.method !== 'DELETE') return reply(405);
        if (req.headers['content-type'] !== 'application/json' ||
            (req.headers['sec-fetch-site'] && req.headers['sec-fetch-site'] !== 'same-origin')) {
            return reply(403);
        }
        let size = 0;
        const chunks = [];
        req.on('data', (chunk) => {
            size += chunk.length;
            if (size <= 4096) chunks.push(chunk);
        });
        req.on('error', () => {});
        req.on('end', () => {
            if (size > 4096) return reply(413);
            try {
                update(req, Buffer.concat(chunks).toString('utf8'), reply);
            } catch {
                reply(503);
            }
        });
    }

    // RFC 8292. Reuse a short-lived VAPID token per push service origin.
    const tokens = new Map();
    function authorization(origin) {
        const now = Math.floor(Date.now() / 1000);
        const cached = tokens.get(origin);
        if (cached && cached.exp > now + 60) return cached.value;
        const encode = (data) => Buffer.from(JSON.stringify(data)).toString('base64url');
        const exp = now + 12 * 3600;
        const jwt = encode({ typ: 'JWT', alg: 'ES256' }) + '.' + encode({ aud: origin, exp, sub: subject });
        const signature = crypto.sign('sha256', Buffer.from(jwt),
            { key: privateKey, dsaEncoding: 'ieee-p1363' }).toString('base64url');
        const value = 'vapid t=' + jwt + '.' + signature + ', k=' + publicKey;
        tokens.set(origin, { exp, value });
        return value;
    }

    // One RFC 8291 aes128gcm record. Each delivery gets a fresh salt and
    // ephemeral ECDH key, distinct from the persistent VAPID signing key.
    function encrypt(keys, message) {
        const receiver = Buffer.from(keys.p256dh, 'base64url');
        const ecdh = crypto.createECDH('prime256v1');
        const sender = ecdh.generateKeys();
        const info = Buffer.concat([Buffer.from('WebPush: info\0'), receiver, sender]);
        const ikm = crypto.hkdfSync('sha256', ecdh.computeSecret(receiver),
                                    Buffer.from(keys.auth, 'base64url'), info, 32);
        const salt = crypto.randomBytes(16);
        const key = crypto.hkdfSync('sha256', ikm, salt, 'Content-Encoding: aes128gcm\0', 16);
        const nonce = crypto.hkdfSync('sha256', ikm, salt, 'Content-Encoding: nonce\0', 12);
        const cipher = crypto.createCipheriv('aes-128-gcm', key, nonce);
        const header = Buffer.from([0, 0, 16, 0, sender.length]); // rs = 4096
        return Buffer.concat([salt, header, sender, cipher.update(message + '\x02'),
                              cipher.final(), cipher.getAuthTag()]);
    }

    // Keep crypto and network IO off the tick. Limit both burst backlog and
    // parallel sends, and skip subscriptions removed while waiting in line.
    const pending = [];
    let active = 0;
    let nextWarning = 0;
    function warn(status) {
        // Never log an endpoint, credentials or message text.
        if (Date.now() < nextWarning) return;
        nextWarning = Date.now() + 60000;
        console.warn('[push] Delivery failed (' + status + ')');
    }
    async function deliver() {
        const batch = pending[0];
        const sub = batch.recipients.pop();
        if (!batch.recipients.length) pending.shift();
        if (subscriptions.get(sub.endpoint) !== sub || (sub.muted & batch.bit) ||
            Date.now() > batch.deadline) return;
        try {
            const response = await fetch(sub.endpoint, {
                method: 'POST', redirect: 'error', signal: AbortSignal.timeout(10000),
                headers: {
                    Authorization: authorization(new URL(sub.endpoint).origin),
                    TTL: '300', 'Content-Encoding': 'aes128gcm', 'Content-Type': 'application/octet-stream',
                },
                body: encrypt(sub.keys, batch.message),
            });
            if (response.body) await response.body.cancel();
            if (response.status === 404 || response.status === 410) {
                if (subscriptions.get(sub.endpoint) === sub) remove(sub);
            } else if (response.status >= 400) {
                warn(response.status);
            }
        } catch {
            // A temporary delivery failure does not revoke an opt-in.
            warn('request failed');
        }
    }
    function pump() {
        while (pending.length && active < 8) {
            ++active;
            deliver().finally(() => {
                --active;
                if (pending.length) setImmediate(pump);
            });
        }
    }
    function publish(message, kind = 0) {
        if (!subscriptions.size) return;
        const bit = 1 << kind;
        const recipients = [];
        for (const sub of subscriptions.values()) {
            if (!(sub.muted & bit)) recipients.push(sub);
        }
        if (!recipients.length) return;
        if (pending.length >= 16) pending.shift();
        pending.push({ recipients, bit, message: message.slice(0, 512), deadline: Date.now() + 300000 });
        setImmediate(pump);
    }
    return { handle, publish, get size() { return subscriptions.size; } };
};
