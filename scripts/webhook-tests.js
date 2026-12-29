// npm run test:webhooks. Run the server's pre-js with a fake HTTPS transport.
const { test } = require('node:test');
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { Readable } = require('node:stream');
const { setImmediate: turn } = require('node:timers/promises');
const vm = require('node:vm');

const filename = path.join(__dirname, '../cpp/server/node/webhooks.js');
const base = '/api/v1/webhooks';
const first = { url: 'https://first.example/game', token: 'a'.repeat(32), secret: 'b'.repeat(32) };
const second = { url: 'https://second.example/feed', token: 'c'.repeat(32), secret: 'd'.repeat(32) };
const chat = { events: ['chat.message'] };

function fixture(t) {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'flowrix-hooks-'));
    const db = path.join(dir, 'inventory.json');
    const sent = [];
    const timers = new Set();
    const replies = [];
    let hooks;
    const reload = (config = [first, second]) => {
        hooks?.close();
        const Module = {};
        vm.runInNewContext(fs.readFileSync(filename, 'utf8'), {
            Module, require, Buffer, URL, AbortSignal, AbortController, setImmediate,
            process: { env: { FLIX_WEBHOOKS: JSON.stringify(config) } },
            setTimeout(fn) { timers.add(fn); return fn; },
            clearTimeout(fn) { timers.delete(fn); },
            async fetch(url, options) {
                sent.push({ url, ...options });
                const reply = replies.shift();
                if (reply instanceof Error) throw reply;
                return { status: reply || 204 };
            },
        }, { filename });
        hooks = Module.createWebhooks(db);
    };
    reload();
    t.after(() => { hooks.close(); fs.rmSync(dir, { recursive: true, force: true }); });
    function request(method, data, token = first.token, url = base, mime = 'application/json') {
        const req = Readable.from(data === undefined ? [] : [
            Buffer.from(typeof data === 'string' ? data : JSON.stringify(data)),
        ]);
        req.method = method;
        req.headers = { 'content-type': mime, authorization: 'Bearer ' + token };
        return new Promise(resolve => {
            const res = {
                writeHead(status, headers) {
                    assert.equal(headers['Cache-Control'], 'no-store');
                    this.status = status;
                },
                end(body) { resolve({ status: this.status, data: body && JSON.parse(body) }); },
            };
            hooks.handle(req, res, url);
        });
    }
    return { request, reload, sent, db, replies, timers, get hooks() { return hooks; } };
}

test('discovery is public, management is scoped and disabled without valid provisioning', async t => {
    const f = fixture(t);
    const catalog = await f.request('GET', undefined, '', base + '/events');
    assert.deepEqual(catalog.data.events, ['chat.message', 'craft.result', 'mob.spawn']);
    assert.equal((await f.request('GET', undefined, '')).status, 401);
    assert.equal((await f.request('POST', chat, first.secret)).status, 401);
    assert.equal((await f.request('PATCH', chat)).status, 405);
    assert.equal((await f.request('GET', undefined, first.token, base + '/files')).status, 404);
    for (const config of [[], [{ ...first, url: 'http://first.example/game' }], [first, first]]) {
        f.reload(config);
        assert.equal((await f.request('POST', chat)).status, 503);
        assert.equal(f.hooks.mask, 0);
    }
});

test('bounded, strictly validated requests cannot override the destination or keys', async t => {
    const f = fixture(t);
    for (const body of ['{', {}, { events: [] }, { events: ['chat.message', 'chat.message'] },
                        { events: ['whisper'] }, { ...chat, url: second.url }, { ...chat, secret: 'x' },
                        { ...chat, minMobRarity: 'rare' }, { events: ['mob.spawn'], minMobRarity: 6 }]) {
        assert.equal((await f.request('PUT', body)).status, 400);
    }
    assert.equal((await f.request('POST', ' '.repeat(4097))).status, 413);
    assert.equal((await f.request('POST', chat, first.token, base, 'text/plain')).status, 415);
    assert.equal(f.hooks.mask, 0);
    f.reload();
    for (let i = 0; i < 30; ++i) await f.request('PUT', chat);
    assert.equal((await f.request('PUT', chat)).status, 429);
    assert.equal((await f.request('PUT', chat, second.token)).status, 201);
});

test('create, read, replace and delete persist only preferences for this receiver', async t => {
    const f = fixture(t);
    assert.equal((await f.request('POST', chat)).status, 201);
    assert.equal((await f.request('POST', chat)).status, 409);
    assert.equal((await f.request('GET', undefined, second.token)).status, 404);
    const prefs = { events: ['mob.spawn'], minMobRarity: 'super' };
    assert.equal((await f.request('PUT', prefs)).status, 200);
    assert.equal(f.hooks.mask, 4 * (128 + 256 + 512 + 1024));
    const dir = f.db + '.webhooks';
    const files = fs.readdirSync(dir);
    assert.equal(files.length, 1);
    assert.deepEqual(JSON.parse(fs.readFileSync(path.join(dir, files[0]))), prefs);
    f.reload([{ ...first, url: second.url }]);
    assert.equal(f.hooks.mask, 0);
    f.reload();
    assert.deepEqual((await f.request('GET')).data, { ...prefs, delivered: 0, dropped: 0 });
    assert.equal((await f.request('DELETE')).status, 204);
    f.reload();
    assert.equal((await f.request('GET')).status, 404);
    assert.equal(f.hooks.mask, 0);
});

test('one signed, ordered batch per receiver with independent events and rarity filters', async t => {
    const f = fixture(t);
    await f.request('PUT', { events: ['mob.spawn', 'craft.result'], minMobRarity: 'super' });
    await f.request('POST', chat, second.token);
    const spawn = { mob: 'bee', rarity: 'super', biome: 'garden' };
    const text = { channel: 'global', author: 'snow', text: '雪 "hello" 🐝' };
    f.hooks.publish('mob.spawn', '{"rarity":"ultra"}');
    f.hooks.publish('mob.spawn', JSON.stringify(spawn));
    f.hooks.publish('chat.message', JSON.stringify(text));
    f.hooks.publish('craft.result', '{"success":false}');
    f.hooks.publish('unknown', '{}');
    assert.equal(f.sent.length, 0);
    await turn();
    assert.equal(f.sent.length, 2);
    for (const client of [first, second]) {
        const call = f.sent.find(s => s.url === client.url);
        assert.equal(call.method, 'POST');
        assert.equal(call.redirect, 'manual');
        assert.equal(call.headers['X-Flowrix-Signature'],
            'sha256=' + crypto.createHmac('sha256', client.secret).update(call.body).digest('hex'));
        assert.ok(!JSON.stringify(call).includes(client.token));
        const batch = JSON.parse(call.body);
        assert.equal(batch.version, 1);
        assert.ok(batch.id);
        assert.ok(batch.events.every(event => Number.isInteger(event.timestamp)));
        assert.deepEqual(batch.events.map(e => [e.type, e.data]), client === first
            ? [['mob.spawn', spawn], ['craft.result', { success: false }]]
            : [['chat.message', text]]);
    }
});

test('transient failures retry identical bytes twice, redirects are terminal', async t => {
    const f = fixture(t);
    await f.request('PUT', chat);
    f.replies.push(new Error('timeout'), 429, 503, 302);
    f.hooks.publish('chat.message', '{}');
    await turn();
    for (let i = 0; i < 2; ++i) {
        const [timer] = f.timers;
        f.timers.delete(timer);
        await timer();
    }
    f.hooks.publish('chat.message', '{}');
    await turn();
    assert.equal(f.sent.length, 4);
    assert.equal(f.timers.size, 0);
    assert.equal(f.sent[0].body, f.sent[1].body);
    assert.equal(f.sent[0].body, f.sent[2].body);
    assert.notEqual(f.sent[0].body, f.sent[3].body);
    assert.equal((await f.request('GET')).data.dropped, 2);
});

test('backlog is bounded and unsubscribe or role changes cancel pending work', async t => {
    const f = fixture(t);
    await f.request('PUT', chat);
    for (let i = 0; i < 600; ++i) f.hooks.publish('chat.message', '{}');
    assert.equal((await f.request('GET')).data.dropped, 88);
    f.replies.push(500);
    await turn();
    assert.equal(JSON.parse(f.sent[0].body).events.length, 32);
    assert.equal(f.timers.size, 1);
    await f.request('DELETE');
    assert.equal(f.timers.size, 0);
    await f.request('PUT', chat);
    f.hooks.publish('chat.message', '{}');
    f.hooks.close();
    await turn();
    assert.equal(f.sent.length, 1);
    assert.equal(f.hooks.mask, 0);
});
