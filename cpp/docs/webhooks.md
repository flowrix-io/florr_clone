# Flowrix event API v1

The standalone Node server or cluster gateway serves a public, read-only
WebSocket feed and operator-managed HTTPS webhooks. Connect to the game
origin. A simulation shard forwards events to its gateway.

## Subscribe from a browser or bot

Use the game's existing `/ws` endpoint with the `flowrix.events.v1` subprotocol.
It accepts clients from any origin, including clients without an Origin header.
No account, API key, callback URL or `FLIX_WEBHOOKS` configuration is needed.
The server ignores cookies and authentication headers for this feed. Use
`wss://` in production and forward the WebSocket upgrade and subprotocol
headers through your proxy. The regular game continues to use `binary`.

Replace the example host with the game host and port. This example runs in
a browser or Node 22+.

```js
const feed = new WebSocket('wss://game.example/ws', 'flowrix.events.v1')
feed.onmessage = ({ data }) => {
    const message = JSON.parse(data)
    if (message.op === 'ready') {
        feed.send(JSON.stringify({
            op: 'subscribe',
            events: ['chat.message', 'craft.result', 'mob.spawn'],
            minMobRarity: 'super'
        }))
    } else if (message.op === 'events') {
        for (const event of message.events) console.log(event.type, event.data)
        if (message.dropped) console.warn('Missed events', message.dropped)
    } else if (message.op === 'error') {
        console.warn(message.error)
    }
}
```

Each WebSocket text message contains one JSON object. The initial `ready`
message lists `version`, `events` and `rarities`. For discovery before connecting,
any origin can also read `GET /api/v1/webhooks/events`. Its `websocket` object
lists the path, subprotocol (`protocol`) and public event names.

Send `subscribe` with one or more distinct event names. The optional
`minMobRarity` applies only to `mob.spawn` and includes the named tier.
The reply is `{"op":"subscribed","events":["chat.message"]}` for a chat-only
subscription. A new subscription replaces the previous filter and discards
unsent events. Invalid commands return `op: "error"` and preserve the filter.
Send `{"op":"unsubscribe"}` for an `unsubscribed` reply or close the socket.
Each connection starts empty. Reconnect with backoff and subscribe again
after a disconnect. Changes can take about a second to reach shards.

The public feed sends only these fields in each event's `data` object.

| Event | Public fields |
| --- | --- |
| `chat.message` | `channel` (always `global`), the public `author` name and moderated `text` |
| `craft.result` | `method` (table, oracle, assembler or titan) and boolean `success` |
| `mob.spawn` | `mob`, `rarity` and `biome` |

Treat chat as untrusted user text. Display it with `textContent`, avoid
loading embedded URLs and disable mentions when relaying to a chat service.
Only accepted global player messages appear. Private chat, commands and
history are excluded. Players may type sensitive information into public
chat. Later moderation cannot recall a message already delivered.

```json
{
  "op": "events",
  "dropped": 0,
  "events": [
    { "type": "craft.result", "timestamp": 1798522393980,
      "data": { "method": "table", "success": true } }
  ]
}
```

Timestamps are Unix milliseconds. Delivery is live and best effort. Each
reader receives up to 32 events per 100 ms batch. The `dropped` count covers
overflow in that batch. There is no replay.

The server admits 128 readers overall and eight per client address (IPv6
/64). A full pool returns HTTP 429. Subscribe within ten seconds of connecting
or unsubscribing. Each reader may send 30 commands per minute, at most 1 KiB
and 32 fragments per command, and 64 frames per second including controls.
Standard WebSocket clients answer the server's 30-second pings automatically.
Close codes include 1003 for binary input, 1007 for invalid UTF-8, 1009 for
oversized input, 1008 for idle or over-limit clients and 1013 for slow readers.

## Set up a private HTTPS receiver

Webhooks deliver signed JSON batches with additional craft details.
Keep the bearer token and signing secret on the receiving server. Each
token manages one subscription at a destination approved by the operator.

1. Give the operator your HTTPS callback URL. Each receiver can subscribe to
   player names, public chat and crafting results, so grant access only to
   integrations you trust with that data.
2. On the server, set `FLIX_WEBHOOKS` to a JSON array of up to 32 entries. Generate
   a separate random token and signing secret for each entry. For example, run
   `openssl rand -hex 32` twice. Each value must be unique and contain 32–128
   letters, digits, underscores or hyphens. Use a secret store for production.
3. Give the integration its token and signing secret privately. The token is
   for managing the subscription. The secret verifies incoming deliveries.
4. Start the rebuilt server and create the subscription below. For a cluster,
   update the clients, gateway and shards together and configure only the gateway.

For example, export the two generated values as `FLOWRIX_TOKEN` and
`FLOWRIX_SECRET`, then replace the example URL with your receiver.

```sh
export FLIX_WEBHOOKS="$(node -e '
  const { FLOWRIX_TOKEN: token, FLOWRIX_SECRET: secret } = process.env
  console.log(JSON.stringify([{ url: "https://receiver.example/flowrix", token, secret }]))
')"
npm run start_nobuild
```

Use a Node runtime with built-in `fetch` and `AbortSignal.any`. The server
reads `FLIX_WEBHOOKS` at boot. Missing or invalid configuration disables
delivery. Callback URLs must use HTTPS and cannot contain credentials or
fragments. Redirects are never followed. Preferences are saved separately in
`<database>.webhooks/`. Changing the token or URL requires a new subscription.

## Manage HTTPS webhooks

Set `FLOWRIX_ORIGIN` to the HTTPS origin of your game server. This request
subscribes to global chat, craft results and Super or rarer mobs.

```sh
curl -i -X PUT "$FLOWRIX_ORIGIN/api/v1/webhooks" \
  -H "Authorization: Bearer $FLOWRIX_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"events":["chat.message","mob.spawn","craft.result"],"minMobRarity":"super"}'
```

All methods below use `/api/v1/webhooks` and require the bearer token.

| Method | Result |
| --- | --- |
| POST | Create a subscription. Returns 201 or 409 if one already exists. |
| PUT | Create or replace all preferences. Returns 201 or 200. |
| GET | Read preferences and event counters `delivered` and `dropped`. Returns 404 if unsubscribed. |
| DELETE | Unsubscribe and discard queued deliveries. Returns 204 even if already unsubscribed. |

Check the current subscription and counters with

```sh
curl "$FLOWRIX_ORIGIN/api/v1/webhooks" -H "Authorization: Bearer $FLOWRIX_TOKEN"
```

POST and PUT accept up to 4096 bytes of JSON. Supply one or more distinct event
names in `events`. The only optional field is `minMobRarity`, valid with
`mob.spawn` and inclusive of the named tier. Omitting it includes every tier.
The catalog lists accepted tiers in ascending order. Expect a burst when a
world first fills. Changes can take one heartbeat (about one second) to reach
a simulation server.

Invalid preferences return 400, invalid credentials 401, oversized bodies 413
and unsupported content types 415. More than 30 write requests per token per
minute return 429. A disabled service or storage failure returns 503.

## Receive webhook events

Each POST is one delivery with a unique `id` and 1–32 events in arrival order.
Each `timestamp` is the publishing server's Unix time in milliseconds.

```json
{
  "version": 1,
  "id": "13710b18-3bc6-4071-abca-a2d1d224b43e",
  "events": [
    {
      "type": "chat.message",
      "timestamp": 1798522393780,
      "data": { "channel": "global", "author": "smith", "text": "hello everyone" }
    },
    {
      "type": "mob.spawn",
      "timestamp": 1798522393845,
      "data": { "mob": "bee", "rarity": "super", "biome": "garden" }
    },
    {
      "type": "craft.result",
      "timestamp": 1798522393980,
      "data": {
        "player": "smith",
        "method": "table",
        "success": true,
        "inputs": [{ "petal": "rose", "rarity": "common", "count": 5 }],
        "outputs": [{ "petal": "rose", "rarity": "uncommon", "count": 1 }],
        "returned": 0
      }
    }
  ]
}
```

- **chat.message** carries an accepted global player message after moderation.
  Commands, private and local channels, bots, system notices and history are
  excluded. Treat author names and text as untrusted input when displaying them.
- **mob.spawn** reports the first activation of a root mob. Waking the same
  mob, changing its form, individual body segments, escorts, invisible spawns
  and permanent fixtures are excluded. Only the biome is reported.
- **craft.result** reports one resolved request for `table`, `oracle`,
  `assembler` or `titan`. Inputs are the submitted amounts. For a table pool,
  `returned` counts unconsumed inputs. A failed roll has `success: false` and
  empty outputs. Rejected requests and untracked admin forges emit nothing.
  Assembly includes each recipe row multiplied by the number of runs.

Trial Grounds, the admin arena and Custom mode are excluded from spawn and
craft events. The service omits internal account IDs, IP addresses and session
keys. Players may still include sensitive information in the text they send.

## Verify and acknowledge

Verify `X-Flowrix-Signature` against the **raw request body** before parsing.
The signing key is the literal UTF-8 secret, including when its characters
look like hexadecimal. Here is a Node verifier.

```js
const { createHmac, timingSafeEqual } = require('node:crypto')

function validDelivery(rawBody, signature, secret) {
    const mac = createHmac('sha256', secret).update(rawBody).digest('hex')
    const expected = Buffer.from('sha256=' + mac)
    const received = Buffer.from(signature || '')
    return received.length === expected.length && timingSafeEqual(received, expected)
}
```

Deduplicate by delivery ID and return a 2xx response within five seconds.
Network failures, timeouts, HTTP 429 and 5xx responses get two retries after
one and four seconds using the same ID and bytes. Other failures are final.

Delivery is best effort. Each receiver has one batch in flight and space for
512 additional events. A full queue drops new events. GET counters count
events, including drops from overflow or failed deliveries. Replacing the
preferences or restarting the host clears the queue and counters. There is
no history replay.
