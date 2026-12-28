// Run with npm run test:push. No push provider, player data or browser profile.
const { test } = require('node:test');
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const vm = require('node:vm');
const { Readable } = require('node:stream');
const { setImmediate: turn } = require('node:timers/promises');

function run(file, globals) {
    const filename = path.join(__dirname, '../cpp', file);
    vm.runInNewContext(fs.readFileSync(filename, 'utf8'), globals, { filename });
}

function browser(answer, accept = true) {
    const calls = [];
    const posts = [];
    let serverMuted;
    const entries = new Map();
    const caches = {
        async open(name) {
            return {
                match: async key => entries.get(name + key)?.clone(),
                put: async (key, value) => entries.set(name + key, value),
            };
        },
    };
    let subscription;
    const Notification = {
        permission: 'default',
        async requestPermission() {
            calls.push('permission');
            return this.permission = answer;
        },
    };
    const window = { Notification, PushManager: {}, isSecureContext: true,
                     addEventListener(name, listener) { this[name] = listener; } };
    window.top = window;
    const registration = {
        active: {
            scriptURL: 'https://game.example/push-worker.js',
            postMessage: data => calls.push(data.type),
        },
        update: async () => calls.push('update'),
        pushManager: {
            getSubscription: async () => subscription,
            async subscribe(options) {
                calls.push(['subscribe', options.userVisibleOnly, options.applicationServerKey]);
                return subscription = {
                    toJSON: () => ({ endpoint: 'test' }),
                    async unsubscribe() {
                        calls.push('unsubscribe');
                        subscription = null;
                        return true;
                    },
                };
            },
        },
    };
    const navigator = { serviceWorker: {
        addEventListener(name, listener) { this[name] = listener; },
        register: async (url) => calls.push(url),
        getRegistration: async () => registration,
        ready: Promise.resolve(registration),
    } };
    async function fetch(url, { method = 'GET', body }) {
        calls.push(method + ' ' + url);
        if (method === 'POST') {
            const sub = JSON.parse(body);
            posts.push(sub);
            if (accept && sub.sync) {
                serverMuted ??= sub.muted;
                return { ok: true, status: 200, text: async () => String(serverMuted) };
            }
            if (accept) serverMuted = sub.muted;
        }
        if (method === 'DELETE') serverMuted = undefined;
        return { ok: method === 'GET' || accept, text: async () => 'public-key' };
    }
    function load(origin = 'https://game.example') {
        const Module = {};
        run('client/web/push.js', { Module, window, navigator, Notification, fetch, AbortSignal, caches, Response,
                                    setTimeout, clearTimeout, location: new URL(origin) });
        return Module.webPush;
    }
    return { calls, posts, load, window, worker: navigator.serviceWorker, caches,
             rejectSaves() { accept = false; }, clearCache() { entries.clear(); } };
}

test('worker certificate failures point only localhost players to the local HTTP URL', async () => {
    for (const host of ['localhost:2096', '127.0.0.1:4242', '[::1]:2096', 'game.example']) {
        const { load, worker, calls } = browser('granted');
        worker.register = async () => { throw new Error('SSL certificate error'); };
        const push = load('https://' + host);
        await push.toggle();
        assert.equal(push.enabled, false);
        assert.equal(push.busy, false);
        assert.ok(!calls.includes('POST /push/subscription'));
        if (host === 'game.example') {
            assert.match(push.hint, /certificate/);
            assert.ok(!push.hint.includes('http://'));
        } else {
            assert.ok(push.hint.includes('http://' + host));
        }
    }
});

test('only an explicit click prompts, and disabling survives a reload with permission granted', async () => {
    const { calls, load } = browser('granted');
    let push = load();
    assert.equal(push.enabled, false);
    assert.deepEqual(calls, []);
    await Promise.all([push.toggle(), push.toggle()]);
    assert.equal(push.enabled, true);
    assert.deepEqual(calls, ['permission', 'GET /push/key', '/push-worker.js',
                             ['subscribe', true, 'public-key'], 'POST /push/subscription']);
    calls.length = 0;
    push = load();
    await turn();
    assert.equal(push.enabled, true);
    await push.toggle();
    assert.equal(push.enabled, false);
    push = load();
    await turn();
    assert.equal(push.enabled, false);
    assert.deepEqual(calls, ['update', 'POST /push/subscription', 'unsubscribe',
                             'DELETE /push/subscription', 'update']);
});

test('alert types persist for this browser across tabs, reloads and disabling push', async () => {
    const { calls, posts, load, window } = browser('granted');
    const first = load();
    await first.toggleKind(1);
    assert.deepEqual(calls, []);
    await first.toggle();
    assert.equal(first.muted, 0);
    const second = load();
    await turn();
    await first.toggleKind(1); // Super craft
    await window.focus();
    assert.equal(second.muted, 2);
    await second.toggleKind(6); // Universal spawn
    assert.deepEqual(posts.at(-1), { endpoint: 'test', muted: 66 });
    const reloaded = load();
    await turn();
    assert.equal(reloaded.muted, 66);
    assert.equal(posts.at(-1).muted, 66);
    await reloaded.toggleKind(1);
    await reloaded.toggle();
    await reloaded.toggle();
    assert.equal(reloaded.muted, 64);
    assert.equal(posts.at(-1).muted, 64);
    assert.equal(calls.filter(call => call === 'permission').length, 1);
});

test('a rejected preference change keeps the confirmed choices and subscription', async () => {
    const { load, rejectSaves, posts } = browser('granted');
    const push = load();
    await push.toggle();
    await push.toggleKind(4);
    rejectSaves();
    await push.toggleKind(3);
    assert.equal(posts.at(-1).muted, 24);
    assert.equal(push.enabled, true);
    assert.equal(push.busy, false);
    assert.equal(push.muted, 16);
    assert.match(push.hint, /Could not save/);
    const reloaded = load();
    await turn();
    assert.equal(reloaded.muted, 16);
});

test('a startup sync restores server choices after the browser cache is cleared', async () => {
    const { load, posts, clearCache } = browser('granted');
    const push = load();
    await push.toggle();
    await push.toggleKind(6);
    clearCache();
    const reloaded = load();
    await turn();
    assert.deepEqual(posts.at(-1), { endpoint: 'test', muted: 0, sync: true });
    assert.equal(reloaded.muted, 64);
    await reloaded.toggle();
    const next = load();
    await turn();
    await next.toggle();
    assert.equal(posts.at(-1).muted, 64);
});

test('only an opted-in game accepts alerts from its own notification worker', async () => {
    const { calls, load, worker } = browser('granted');
    const push = load();
    const { active: source } = await worker.getRegistration();
    const data = { type: 'flowrix-notice', body: 'Test' };
    await push.test();
    worker.message({ source, data });
    assert.equal(push.notice, null);
    assert.deepEqual(calls, []);
    await push.toggle();
    worker.message({ source: { scriptURL: 'https://game.example/other.js' }, data });
    assert.equal(push.notice, null);
    worker.message({ source, data });
    worker.message({ source, data: { ...data, body: 'Most recent' } });
    assert.equal(push.notice.body, 'Most recent');
    assert.equal(push.notice.until, 0);
    await push.test();
    assert.equal(calls.at(-1), 'flowrix-test');
    worker.message({ source, data: { ...data, test: true } });
    assert.equal(push.busy, false);
    assert.equal(push.notice.body, 'Test');
    worker.message({ source, data: { type: 'flowrix-display-error' } });
    assert.match(push.hint, /failed/);
    await push.toggle();
    worker.message({ source, data });
    assert.equal(push.notice, null);
});

test('unsupported, dismissed, denied or failed signups stay off', async () => {
    const unavailable = browser();
    unavailable.window.isSecureContext = false;
    assert.equal(unavailable.load().toggle, undefined);
    for (const answer of ['default', 'denied']) {
        const { load, calls } = browser(answer);
        const push = load();
        await push.toggle();
        if (answer === 'denied') await push.toggle();
        assert.equal(push.enabled, false);
        assert.deepEqual(calls, ['permission']);
    }
    const { load, calls } = browser('granted', false);
    const push = load();
    await push.toggle();
    assert.equal(push.enabled, false);
    assert.equal(calls.at(-1), 'unsubscribe');
});

test('worker displays the feed text and focuses the game or opens it', async () => {
    const events = {};
    const calls = [];
    const windows = [];
    const self = {
        addEventListener(name, fn) { events[name] = fn; },
        registration: { showNotification: async (title, options) => calls.push([title, options.body]) },
        clients: { matchAll: async () => windows, openWindow: async url => calls.push(url) },
    };
    run('client/web/push-worker.js', { self, URL });
    function fire(name, fields) {
        let pending;
        events[name]({ ...fields, waitUntil(promise) { pending = promise; } });
        return pending;
    }
    await fire('push', { data: { text: () => 'A Universal has spawned' } });
    const notification = { close() { calls.push('close'); } };
    await fire('notificationclick', { notification });
    windows.push({ url: 'https://game.example/', focus: () => calls.push('focus') });
    await fire('notificationclick', { notification });
    assert.deepEqual(calls, [['flowrix.sussybite.dev', 'A Universal has spawned'], 'close', '/', 'close', 'focus']);
});

test('distinct system alerts, a private display test and a fallback when display fails', async () => {
    const handlers = {};
    const alerts = [];
    const messages = [[], []];
    const windows = messages.map(list => ({ type: 'window', postMessage: msg => list.push(msg) }));
    const self = {
        addEventListener(name, fn) { handlers[name] = fn; },
        clients: { matchAll: async () => windows },
        registration: {
            async showNotification(title, options) {
                alerts.push(options);
                if (options.body === 'blocked') throw new Error('blocked');
            },
        },
    };
    run('client/web/push-worker.js', { self });
    function fire(name, fields) {
        let pending;
        handlers[name]({ ...fields, waitUntil(promise) { pending = promise; } });
        return pending;
    }
    for (const body of ['one', 'two', 'blocked']) {
        await fire('push', { data: { text: () => body } });
    }
    for (const list of messages) {
        assert.deepEqual(list.slice(0, 3).map(m => m.body), ['one', 'two', 'blocked']);
        assert.equal(list[3].type, 'flowrix-display-error');
    }
    await fire('message', { source: windows[0], data: { type: 'flowrix-test' } });
    assert.equal(messages[0][4].test, true);
    assert.equal(messages[0][4].body, alerts[3].body);
    assert.equal(messages[1].length, 4);
    assert.ok(alerts.every(alert => !alert.tag));
});

test('the worker carries alert types through renewal and never recreates a removed subscription', async () => {
    const { caches, load } = browser('granted');
    const push = load();
    await push.toggle();
    await push.toggleKind(5);
    const calls = [];
    const handlers = {};
    const self = { addEventListener(name, fn) { handlers[name] = fn; } };
    async function fetch(url, options) {
        calls.push([url, options.method, JSON.parse(options.body)]);
    }
    run('client/web/push-worker.js', { self, fetch, caches });
    const old = { endpoint: 'before' };
    const next = { toJSON: () => ({ endpoint: 'after' }) };
    for (const [oldSubscription, newSubscription] of [[old, next], [next, null]]) {
        let pending;
        handlers.pushsubscriptionchange({
            oldSubscription, newSubscription, waitUntil(promise) { pending = promise; },
        });
        await pending;
    }
    assert.deepEqual(calls, [
        ['/push/subscription', 'DELETE', { endpoint: 'before' }],
        ['/push/subscription', 'POST', { endpoint: 'after', muted: 32 }],
        ['/push/subscription', 'DELETE', { endpoint: 'after' }],
    ]);
});

// RFC 8291 section 5 test vector, including deterministic sender and salt.
// https://www.rfc-editor.org/rfc/rfc8291#section-5
const subscription = {
    endpoint: 'https://fcm.googleapis.com/fcm/send/test',
    keys: {
        auth: 'BTBZMqHH6r4Tts7J_aSIgg',
        p256dh: 'BCVxsr7N_eNgVRqvHtD0zTZsEc6-VV-JvLexhqUzORcxaOzi6-AYWXvTBHm4bjyPjs7Vd8pZGH6SRpkNtoIAiw4',
    },
};
const encrypted = 'DGv6ra1nlYgDCS1FRnbzlwAAEABBBP4z9KsN6nGRTbVYI_c7VJSPQTBtkgcy27ml' +
                  'mlMoZIIgDll6e3vCYLocInmYWAmS6TlzAC8wEqKK6PBru3jl7A_yl95bQpu6cVPT' +
                  'pK4Mqgkf1CXztLVBSt2Ks3oZwbuwXPXLWyouBWLVWGNWQexSgSxsj_Qulcy4a-fN';
const fixtureCrypto = {
    ...crypto,
    randomBytes: n => Buffer.from(encrypted, 'base64url').subarray(0, n),
    createECDH(curve) {
        const sender = crypto.createECDH(curve);
        sender.setPrivateKey(Buffer.from('yfWPiYE-n46HLnH0KqZOF1fJJU3MYrct3AELtAQ-oRw', 'base64url'));
        sender.generateKeys = () => sender.getPublicKey();
        return sender;
    },
};

function server(t) {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'flowrix-push-'));
    t.after(() => fs.rmSync(temp, { recursive: true, force: true }));
    const Module = {};
    const sends = [];
    let status = 201;
    run('server/node/push.js', {
        Module, Buffer, URL, AbortSignal, process, setImmediate,
        require: name => name === 'crypto' ? fixtureCrypto : require(name),
        fetch: async (url, options) => { sends.push({ url, ...options }); return { status }; },
    });
    const start = () => Module.createWebPush(path.join(temp, 'inventory.json'));
    let push = start();
    function request(method, sub, site = 'same-origin') {
        const req = Readable.from([Buffer.from(JSON.stringify(sub || {}))]);
        req.method = method;
        req.socket = { remoteAddress: '127.0.0.1' };
        req.headers = { 'content-type': 'application/json', 'sec-fetch-site': site };
        return new Promise(resolve => push.handle(req, {
            writeHead(code) { this.status = code; },
            end(body) { resolve(body || this.status); },
        }, method === 'GET' ? '/push/key' : '/push/subscription'));
    }
    return {
        request, sends, restart() { push = start(); },
        async publish(code, kind) {
            status = code;
            push.publish('When I grow up, I want to be a watermelon', kind);
            await turn();
        },
    };
}

test('only validated browser endpoints and matching keys can change a subscription', async t => {
    const { request, publish, sends } = server(t);
    for (const endpoint of ['http://127.0.0.1/', 'https://fcm.googleapis.com.example/fcm/send/a',
                            'https://fcm.googleapis.com:9443/fcm/send/a']) {
        assert.equal(await request('POST', { ...subscription, endpoint }), 400);
    }
    assert.equal(await request('POST', { ...subscription, keys: {} }), 400);
    for (const muted of [-1, 128, 2.5, null, '1', false]) {
        assert.equal(await request('POST', { ...subscription, muted }), 400);
    }
    assert.equal(await request('POST', subscription, 'cross-site'), 403);
    assert.equal(await request('POST', { data: 'x'.repeat(4096) }), 413);
    assert.equal(await request('POST', subscription), 204);
    const keys = { ...subscription.keys, auth: crypto.randomBytes(16).toString('base64url') };
    assert.equal(await request('POST', { ...subscription, keys, muted: 127 }), 403);
    assert.equal(await request('DELETE', { ...subscription, keys }), 403);
    assert.equal(await request('DELETE', subscription), 204);
    await publish();
    assert.equal(sends.length, 0);
});

test('each browser receives only its chosen kinds, even after a legacy refresh and restart', async t => {
    const { request, sends, restart, publish } = server(t);
    const other = { ...subscription, endpoint: subscription.endpoint + '-other' };
    assert.equal(await request('POST', subscription), 204);
    assert.equal(await request('POST', { ...other, muted: 0b1010101, sync: true }), '85');
    await publish(201, 6);
    assert.deepEqual(sends.map(s => s.url), [subscription.endpoint]);
    assert.equal(await request('POST', { ...subscription, muted: 0b0101010 }), 204);
    assert.equal(await request('POST', subscription), 204);
    restart();
    assert.equal(await request('POST', { ...subscription, muted: 0, sync: true }), '42');
    for (let kind = 0; kind < 7; ++kind) {
        sends.length = 0;
        await publish(201, kind);
        assert.deepEqual(sends.map(s => s.url), [kind % 2 ? other.endpoint : subscription.endpoint]);
    }
    assert.equal(await request('POST', { ...subscription, muted: 127 }), 204);
    sends.length = 0;
    await publish(201, 0);
    assert.equal(sends.length, 0);
    assert.equal(await request('POST', { ...subscription, muted: 0 }), 204);
    await publish(201, 0);
    assert.deepEqual(sends.map(s => s.url), [subscription.endpoint]);
});

test('changing a preference suppresses only that kind of queued delivery', async t => {
    const { request, sends, publish } = server(t);
    await request('POST', subscription);
    const queued = [publish(201, 1), publish(201, 6)];
    assert.equal(await request('POST', { ...subscription, muted: 2 }), 204);
    await Promise.all(queued);
    assert.equal(sends.length, 1);
});

test('restart preserves opt-in and VAPID identity, delivery matches RFC 8291, expired endpoints retire', async t => {
    const { request, sends, restart, publish } = server(t);
    const key = await request('GET');
    assert.equal(await request('POST', subscription), 204);
    assert.equal(await request('POST', subscription), 204);
    restart();
    assert.equal(await request('GET'), key);
    assert.equal(sends.length, 0);
    await publish(503);
    assert.equal(sends.length, 1);
    const { url, headers, body, redirect } = sends[0];
    assert.equal(url, subscription.endpoint);
    assert.equal(redirect, 'error');
    assert.equal(body.toString('base64url'), encrypted);
    const [, jwt, signature, publicKey] = /^vapid t=(.+)\.([\w-]+), k=(.+)$/.exec(headers.Authorization);
    assert.equal(publicKey, key);
    const point = Buffer.from(key, 'base64url');
    const jwk = { kty: 'EC', crv: 'P-256', x: point.subarray(1, 33).toString('base64url'),
                  y: point.subarray(33).toString('base64url') };
    assert.ok(crypto.verify('sha256', Buffer.from(jwt),
        { key: jwk, format: 'jwk', dsaEncoding: 'ieee-p1363' }, Buffer.from(signature, 'base64url')));
    assert.equal(JSON.parse(Buffer.from(jwt.split('.')[1], 'base64url')).aud, new URL(url).origin);
    await publish(410);
    restart();
    await publish(201);
    assert.equal(sends.length, 2);
});
