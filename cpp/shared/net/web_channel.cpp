// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/net/web_channel.h"

#ifdef __EMSCRIPTEN__

#include <emscripten.h>

// The JavaScript half lives here rather than in a .js library for the same
// reason canvas.cpp's does: it is the implementation of the C++ declarations
// directly above it, and splitting the two across files is how they drift.
//
// Everything hangs off one registry, Module.flixNet, whose slots hold either a
// channel or a listener. Slot indices are the handles C++ passes around, so a
// closed channel's slot is nulled rather than spliced out -- reusing an index
// for something else while C++ still holds it would be the one bug this design
// can have.
//
// A listener is one of two things, decided by what the runtime is. Under Node
// it is a real HTTP(S) server with a WebSocket upgrade path -- the deployed
// game server. In a page it is an in-page listener: a port number that
// connect() calls from the SAME page resolve to directly, handing the two ends
// a pair of queues instead of a socket. That is what lets one wasm carry both
// halves of the game and play them against each other with no network at all
// (offline/main.cpp); the Listener and Dialer above cannot tell the difference,
// and neither can the protocol.

// clang-format off
// Initialize browser networking.
// Time O(1), space O(1).
EM_JS(void, flix_net_init, (), {
  if (Module.flixNet) return;

  const net = {
    slots: [],
    httpsPorts: [443, 2053, 2083, 2087, 2096, 8443],
    isNode: typeof process !== "undefined" && process.versions && process.versions.node,
    // port -> slot id of an in-page listener. Only a page has these; Node
    // listens on real ports.
    local: {},
    // The names an in-page listener answers to. What a native Listener would
    // be reachable at from its own machine, and nothing else: any other host
    // is a real server somewhere and goes over the network as before.
    isLoopbackHost(host) {
      return host === "127.0.0.1" || host === "localhost" || host === "::1" || host === "[::1]";
    },

    // How long the transport picker waits for /transport-info, and for a
    // WebTransport handshake, before giving up and using WebSocket. Both are
    // one-off costs on the first connection of a page session: a handshake
    // that fails is remembered (see flix_ch_connect) and not tried again.
    infoTimeoutMs: 1500,
    webTransportTimeoutMs: 2500,

    // Called after bytes land in any channel's queue, when set. The Node
    // server sets it (server/main.cpp, flix_wake_on_arrival) to handle them
    // without waiting for its next timer; nothing else does. It may run with
    // the module mid-call -- an in-page pair delivers inside send() -- so
    // whatever it does to reach the module has to happen later.
    onDelivered: null,

    alloc(slot) {
      const reuse = this.slots.indexOf(null);
      if (reuse >= 0) { this.slots[reuse] = slot; return reuse; }
      this.slots.push(slot);
      return this.slots.length - 1;
    },
    get(id) { return (id >= 0 && id < this.slots.length) ? this.slots[id] : null; },
    release(id) { if (id >= 0 && id < this.slots.length) this.slots[id] = null; },

    channel() {
      return {
        listener: false,
        state: 0,
        peer: "",
        forwardedFor: "",
        path: "",
        realIp: "",
        cfConnectingIp: "",
        error: "",
        chunks: [],
        // When each of `chunks` landed, on performance.now(): what lets the
        // C++ side tell how long a message sat here before it was read.
        arrivals: [],
        head: 0,
        headAt: 0,
        queued: 0,
        wrote: false,
        sender: null,
        bufferedFn: null,
        closer: null,
        outstanding: 0,
      };
    },

    // Received bytes, appended whole. The reader never re-slices: recv() walks
    // the chunk list with an offset, so a large message is handed out across
    // as many calls as the caller's buffer needs without copying twice. Each
    // is stamped with when it landed.
    deliver(channel, bytes) {
      if (!channel || channel.state === 2 || !bytes || bytes.length === 0) return;
      channel.chunks.push(bytes);
      channel.arrivals.push(performance.now());
      channel.queued += bytes.length;
      if (this.onDelivered) this.onDelivered();
    },

    fail(channel, reason) {
      if (!channel) return;
      if (!channel.error) channel.error = String(reason || "closed");
      channel.state = 2;
    },
  };

  Module.flixNet = net;
});
// clang-format on

// --- client ----------------------------------------------------------------

// clang-format off
// Connect the browser to the server.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_ch_connect, (const char* hostPtr, int port, const char* pathPtr, int wss), {
  const net = Module.flixNet;
  const host = UTF8ToString(hostPtr);
  // A WebSocket at this path and nothing else: /link, or /reach. Empty for a
  // player's connection, which finds out what the server offers.
  const path = UTF8ToString(pathPtr);
  const link = path !== "";

  // A listener in this very page takes precedence over the network, exactly
  // as a native connect() to 127.0.0.1 reaches whatever is bound on that port
  // locally. The two ends are made together, the sender of each feeding the
  // receive queue of the other, and both are open at once: there is no
  // handshake to wait for when the peer is a function call away. The Dialer
  // still sees Connecting on this call and Open on its next poll, which is
  // the same sequence the network path gives it, only faster.
  if (net.local[port] !== undefined && net.isLoopbackHost(host)) {
    const listener = net.get(net.local[port]);
    if (!listener || !listener.listener) return -1;
    const client = net.channel();
    const server = net.channel();
    const wire = (from, to, peer) => {
      from.peer = peer;
      from.state = 1;
      // Handed over whole and unshared: send() already sliced the bytes out of
      // the heap, so the receiving queue may keep them as they are.
      from.sender = (bytes) => net.deliver(to, bytes);
      // Nothing is ever in flight between two queues in one thread.
      from.bufferedFn = () => 0;
      from.closer = () => net.fail(to, "peer closed");
    };
    // The peer string of the server end is what the account limiter keys on.
    // A page has exactly one player, so the name only has to be stable and
    // not collide with a real address.
    wire(client, server, "loopback:" + port);
    wire(server, client, "loopback");
    const clientId = net.alloc(client);
    listener.pending.push(net.alloc(server));
    return clientId;
  }

  // A page dials its own scheme: a document served over https may not open a
  // ws:// socket, and https is also the only context WebTransport exists in.
  // Servers choose ws or wss explicitly for both /link and /reach. A wss
  // connection uses Node's normal hostname and certificate verification.
  // A player sent to a domain on an https port (443, or another of
  // Cloudflare's) speaks TLS there whatever this page was served over: a page
  // from a gateway's own plain port is sent on to a proxied hostname, and
  // Cloudflare answers only TLS on those ports. A plain page may open wss.
  // Cloudflare proxies names, never this machine or a bare address, so a
  // local server on one of those ports (the default 2096) is dialled plainly.
  const bareHost = String(host).toLowerCase().replace(/^\[|\]$/g, "");
  const proxiable = bareHost !== "localhost" && !/^[0-9.]+$/.test(bareHost) &&
                    bareHost.indexOf(":") < 0;
  const secure = link ? !!wss
                      : (typeof location !== "undefined" && location.protocol === "https:") ||
                        (proxiable && net.httpsPorts.includes(port));
  const origin = (secure ? "https://" : "http://") + host + ":" + port;
  const channel = net.channel();
  const id = net.alloc(channel);


  const openWebSocket = () => {
    const url = origin.replace(/^http/, "ws") + (link ? path : "/ws");
    // The page has always had WebSocket; Node has had it as a global since
    // 22, which is the floor the deployment already sets for other reasons.
    // There is deliberately no npm fallback -- see the server half below.
    const socket = new WebSocket(url, "binary");
    socket.binaryType = "arraybuffer";
    channel.sender = (bytes) => socket.send(bytes);
    // Browser WebSocket.send copies a typed array during the call. The
    // Node link, loopback and async stream writers still get owned bytes.
    channel.copiesPayload = !net.isNode;
    channel.bufferedFn = () => socket.bufferedAmount || 0;
    channel.closer = () => { try { socket.close(); } catch (e) { } };
    socket.onopen = () => { channel.peer = origin; channel.state = 1; };
    socket.onmessage = (event) => {
      const data = event.data;
      if (data instanceof ArrayBuffer) net.deliver(channel, new Uint8Array(data));
      else if (ArrayBuffer.isView(data)) {
        net.deliver(channel, new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
      }
    };
    // A browser's error event says nothing (by design); the close event that
    // always follows it carries the code, which is what the player's
    // "Disconnected:" line shows and the only clue to which hop let go.
    socket.onclose = (event) => {
      const code = event && event.code ? event.code : 1005;
      const meaning = {
        1000: "closed normally", 1001: "server going away", 1002: "protocol error",
        1005: "no status", 1006: "dropped without a close", 1008: "policy violation",
        1009: "message too big", 1011: "server error", 1012: "service restart",
        1013: "try again later", 1015: "TLS failure",
      }[code];
      const why = event && event.reason ? ": " + String(event.reason).slice(0, 80) : "";
      net.fail(channel, "websocket closed (" + code + (meaning ? ", " + meaning : "") + why + ")");
    };
  };

  const openWebTransport = async (info) => {
    const base = new URL(origin);
    const host = info.host || base.hostname;
    const port = info.port || base.port;
    const path = info.path || "/wt";
    const options = {};
    if (Array.isArray(info.certHashes) && info.certHashes.length > 0) {
      // A development certificate no public CA vouches for is pinned by
      // digest, which is the only way a self-signed localhost setup works
      // without launching the browser with special flags.
      options.serverCertificateHashes = info.certHashes.map((hash) => ({
        algorithm: "sha-256",
        value: Uint8Array.from(atob(hash), (c) => c.charCodeAt(0)),
      }));
    }
    const session = new WebTransport("https://" + host + ":" + port + path, options);
    channel.closer = () => { try { session.close(); } catch (e) { } };
    // Bound the whole attempt. A QUIC handshake can finish while opening
    // the first stream is still blocked, which must also allow fallback.
    let timer;
    let stream;
    try {
      stream = await Promise.race([
        session.ready.then(() => session.createBidirectionalStream()),
        new Promise((_, reject) => {
          timer = setTimeout(() => reject(new Error("webtransport handshake timed out")),
                             net.webTransportTimeoutMs);
        }),
      ]);
    } catch (e) {
      channel.closer();
      throw e;
    } finally {
      clearTimeout(timer);
    }
    if (channel.state === 2) return;
    const writer = stream.writable.getWriter();
    const reader = stream.readable.getReader();

    channel.sender = (bytes) => {
      // Tracked by hand because a stream writer has no bufferedAmount: the
      // count goes up when the write is handed over and down when the
      // transport says it took it, which is the same signal.
      channel.outstanding += bytes.length;
      writer.write(bytes).then(
        () => { channel.outstanding -= bytes.length; },
        (e) => { channel.outstanding -= bytes.length; net.fail(channel, e); });
    };
    channel.bufferedFn = () => channel.outstanding;
    channel.peer = origin;
    channel.state = 1;

    (async () => {
      try {
        for (;;) {
          const result = await reader.read();
          if (result.done) break;
          net.deliver(channel, result.value);
        }
      } catch (e) {
        net.fail(channel, e);
        return;
      }
      net.fail(channel, "stream ended");
    })();
  };

  // A WebTransport handshake that failed earlier in this page session is not
  // tried again, and neither is the /transport-info round trip that led to
  // it. Behind a proxy that carries only TCP -- Cloudflare's, for one -- the
  // server still advertises WebTransport on its own port, the handshake can
  // never succeed, and its timeout would otherwise be paid on every
  // reconnect. Per origin, for the life of the tab: the same memo the
  // TypeScript client kept. Storage may be missing (Node) or refuse (a
  // page with site data blocked); either just means trying every time.
  const memoKey = "flix.webtransport.unavailable:" + origin;
  const webTransportRemembered = () => {
    try {
      return typeof sessionStorage !== "undefined" && sessionStorage.getItem(memoKey) !== null;
    } catch (e) { return false; }
  };
  const rememberWebTransportFailure = (why) => {
    try {
      if (typeof sessionStorage !== "undefined") sessionStorage.setItem(memoKey, String(why));
    } catch (e) { }
  };

  (async () => {
    let info = null;
    // Skip a round trip when this runtime cannot use WebTransport or the
    // bundle response already identified this exact origin as WS-only.
    if (!link && secure && typeof WebTransport !== "undefined" &&
        Module.flixWebSocketOrigin !== origin && !webTransportRemembered()) {
      let timer;
      try {
        const controller = new AbortController();
        channel.closer = () => controller.abort();
        timer = setTimeout(channel.closer, net.infoTimeoutMs);
        const response = await fetch(origin + "/transport-info",
                                    { signal: controller.signal, cache: "no-store" });
        if (response.ok) info = await response.json();
      } catch (e) {
        // No answer means WebSocket only, which is the safe assumption anyway.
      } finally {
        clearTimeout(timer);
      }
    }

    // A redial can retire this channel while discovery is in flight.
    if (channel.state === 2) return;
    if (info && info.webtransport) {
      try {
        await openWebTransport(info);
        return;
      } catch (e) {
        if (channel.state === 2) return;
        // Anything at all: no UDP path, an untrusted certificate, a timeout.
        // One wasted round trip is the whole cost of trying -- once.
        rememberWebTransportFailure(e);
        if (typeof console !== "undefined") {
          console.warn("[net] webtransport unavailable (" + e + "); using websocket");
        }
      }
    }
    try {
      openWebSocket();
    } catch (e) {
      net.fail(channel, e);
    }
  })();

  return id;
});
// clang-format on

// --- server ----------------------------------------------------------------

// clang-format off
// Listen for incoming connections.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_ch_listen,
      (int port, const char* hostPtr, const char* certPtr, const char* keyPtr, const char* rootPtr), {
  const net = Module.flixNet;

  if (!net.isNode) {
    // A page cannot bind a socket, but it can be the other end of its own
    // connect() calls -- see flix_ch_connect. One listener per port, as with
    // a real bind; the certificate and the web root mean nothing here, since
    // there is no HTTP to serve and nobody outside the page to serve it to.
    if (net.local[port] !== undefined) return -1;
    const listener = { listener: true, state: 1, pending: [], closer: null, error: "", port: port };
    const id = net.alloc(listener);
    net.local[port] = id;
    listener.closer = () => { if (net.local[port] === id) delete net.local[port]; };
    return id;
  }

  const fs = require("fs");

  const path = require("path");
  const crypto = require("crypto");
  const bindHost = UTF8ToString(hostPtr);

  // Where the client build sits, unless told otherwise: the emitted server
  // module and the client's page land in the same build directory, so the
  // default needs no argument and no guessing.
  const webRoot = path.resolve(UTF8ToString(rootPtr) || __dirname);

  const readPair = (certPath, keyPath) => {
    try {
      const pair = {
        cert: fs.readFileSync(certPath),
        key: fs.readFileSync(keyPath),
        name: path.basename(certPath),
        validTo: null,
        expired: false,
      };
      try {
        const parsed = new crypto.X509Certificate(pair.cert);
        pair.validTo = parsed.validTo;
        pair.expired = new Date(parsed.validTo) < new Date();
        // Only a short-lived certificate may be pinned by digest, which is
        // what lets a self-signed one work with no trust-store setup.
        const days = (new Date(parsed.validTo) - new Date(parsed.validFrom)) / 86400000;
        pair.digest = days <= 14
          ? crypto.createHash("sha256").update(parsed.raw).digest("base64") : null;
      } catch (e) {
        // Unparseable is still servable; TLS will say so if it is not.
      }
      return pair;
    } catch (e) {
      return null;
    }
  };

  const certPath = UTF8ToString(certPtr);
  const keyPath = UTF8ToString(keyPtr);
  let credentials = null;
  // "none" is a listener that is never TLS: the link between the servers of a
  // sharded game, which no browser dials.
  const wantsNone = certPath === "none" && keyPath === "none";
  if (wantsNone) {
    credentials = null;
  } else if (certPath && keyPath) {
    credentials = readPair(certPath, keyPath);
    if (!credentials) {
      console.warn("[net] cannot read " + certPath + "/" + keyPath + "; http only");
    }
  } else {
    // The named pairs, in the working directory: cert.crt/cert.key, a real
    // certificate put there by hand, and dev-cert.crt/dev-cert.key, the
    // localhost pair `npm run dev:cert` writes. VALIDITY decides, not order --
    // the rule the TypeScript server followed -- because either one can be
    // left lying there past its dates while the other is current. Serving the
    // dead one would cost every browser the connection and cost WebTransport
    // its pinnable digest.
    const found = [readPair("cert.crt", "cert.key"),
                   readPair("dev-cert.crt", "dev-cert.key")].filter(Boolean);
    credentials = found.find((pair) => !pair.expired) || found[0] || null;
  }

  if (credentials && credentials.expired) {
    // Reported, not repaired: scripts/gen-dev-cert.js (`npm run dev:cert`) is
    // the one writer of the dev pair, and a real certificate is renewed by
    // whoever installed it. Two writers is how these files come to disagree.
    console.warn("[net] " + credentials.name + " expired on " + credentials.validTo +
                 "; browsers will refuse it. Run `npm run dev:cert` for a fresh " +
                 "localhost certificate.");
  }
  // FLIX_TCP_PLAIN=1: the TCP listener (pages and WebSocket) speaks plain
  // http even with a certificate, which then serves WebTransport alone. For a
  // box whose TCP traffic all arrives through a TLS-terminating proxy on the
  // same host: encrypting every snapshot for a loopback hop, only for the
  // proxy to decrypt it again, was a large share of the send path's CPU.
  const tcpPlain = typeof process !== "undefined" && process.env &&
                   process.env.FLIX_TCP_PLAIN === "1";
  const tcpTls = credentials && !tcpPlain;
  console.log("[net] serving " + (tcpTls ? "https" : "http") + " from " + webRoot +
              (credentials ? " (" + credentials.name + (tcpTls ? "" : ", webtransport only") + ")" : ""));

  const listener = { listener: true, state: 1, pending: [], closer: null, error: "" };
  const id = net.alloc(listener);

  // Published at /transport-info, and the only thing a client needs to decide
  // between the two transports. Absent hashes mean ordinary CA validation.
  const advertisement = { webtransport: false, port: port, path: "/wt" };
  // A digest is published only for a certificate short-lived enough to be
  // pinned. A long-lived one is either publicly trusted already or will not be
  // accepted pinned, and ordinary CA validation is what applies to it.
  if (credentials && credentials.digest) advertisement.certHashes = [credentials.digest];

  // Cloudflare carries the WebSocket, but a QUIC handshake to the same
  // address cannot reach our WebTransport listener.
  const proxied = (request) => typeof request.headers["cf-ray"] === "string" ||
                             typeof request.headers["cf-connecting-ip"] === "string";

  // The extensions this actually serves. `application/wasm` is the one that
  // matters: without it the browser will not stream-compile the module and
  // falls back to buffering the whole thing, or refuses it outright.
  const mimeTypes = {
    ".html": "text/html; charset=utf-8",
    ".js": "application/javascript",
    ".mjs": "application/javascript",
    ".wasm": "application/wasm",
    ".json": "application/json",
    ".webmanifest": "application/manifest+json",
    ".css": "text/css",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".ico": "image/x-icon",
    ".ttf": "font/ttf",
    ".woff2": "font/woff2",
    ".map": "application/json",
    ".data": "application/octet-stream",
    ".txt": "text/plain; charset=utf-8",
  };

  // What this serves, by name: the web build's own files, at the top of the
  // root and nowhere below it. The root is NOT a directory of web content. On
  // every deployed box it is dist/, which is also the server's working
  // directory, so beside the page sit the live database (inventory.json, and
  // inventory.json.tmp while a save is landing) and the certificate pair read
  // at start-up (cert.crt, cert.key). Serving whatever file a path named
  // handed all of them to anyone who asked: every account's password hash,
  // the salt that keeps the address hashes anonymous, and the TLS private
  // key. The list is what the emscripten link emits for the page, the
  // deflated copies build-web.js stages beside them, and the page's icon.
  // The game's content is --embed-file'd into the wasm, so the page needs
  // nothing else from here, and any other path is answered exactly as a
  // missing file is.
  const servedFiles = new Set([
    // The page: bundle.html as the link names it, index.html as it is staged.
    "index.html", "bundle.html",
    // The glue and the module, and the deflated copies the page prefers.
    "bundle.js", "bundle.js.bin", "bundle.wasm", "bundle.wasm.bin",
    // The icon the shell links to (client/web/shell.html).
    "favicon.ico",
    // Install manifest, icons and Web Push worker (scripts/build-web.js PWA_FILES).
    "manifest.webmanifest", "icon-192.png", "icon-512.png", "icon-maskable-512.png",
    "apple-touch-icon.png", "push-worker.js",
    // The single-file pages, where they have been built.
    "offline.html", "offline-asmjs.html",
  ]);

  // Whether a conditional request's validators say the browser already holds
  // this exact file. If-None-Match first, and If-Modified-Since only when it
  // is absent (RFC 9110 13.2.2): an entity tag is the stronger statement, and
  // a client that sent one is asking that question. A GET or HEAD compares
  // tags weakly, so a W/ prefix is ignored, and "*" matches any file that
  // exists. A date is compared in whole seconds, which is all an HTTP date
  // carries, so a file is "not modified" when its mtime, cut to the second,
  // is no later than the date the browser was given.
  const notModified = (request, etag, mtime) => {
    const ifNoneMatch = request.headers["if-none-match"];
    if (typeof ifNoneMatch === "string") {
      return ifNoneMatch.split(",").some((candidate) => {
        const trimmed = candidate.trim();
        const tag = trimmed.startsWith("W/") ? trimmed.slice(2) : trimmed;
        return tag === "*" || tag === etag;
      });
    }
    const ifModifiedSince = request.headers["if-modified-since"];
    if (typeof ifModifiedSince === "string") {
      const since = Date.parse(ifModifiedSince);
      return !Number.isNaN(since) && Math.floor(mtime.getTime() / 1000) * 1000 <= since;
    }
    return false;
  };

  const sendFile = (request, response, file, head) => {
    let body;
    try {
      // BigInt stats for the validator: size and mtime to the nanosecond, so
      // a rebuild that lands within the same millisecond as the file it
      // replaces still changes the tag.
      const stat = fs.statSync(file, { bigint: true });
      if (!stat.isFile()) return false;
      // Strong: these bytes and only these. A wasm that validated as the one
      // before the last rebuild is the exact failure the no-cache below is
      // there to prevent, so the tag changes whenever the file does. (The
      // quote is a character rather than an escaped string: this is the body
      // of an EM_JS, stringified by the preprocessor, and the whole of it is
      // kept free of backslashes.)
      const quote = '"';
      const etag = quote + stat.size.toString(16) + "-" + stat.mtimeNs.toString(16) + quote;
      const headers = {
        // Revalidate every time. This serves a build directory, and the one
        // failure worth designing against is a page still running the wasm
        // from before the last rebuild. The validators are what make that
        // cheap: the shell fetches with cache: 'no-cache'
        // (client/web/shell.html), and an unchanged file is answered 304
        // with no body instead of a megabyte of the same wasm again.
        "Cache-Control": "no-cache",
        "ETag": etag,
        "Last-Modified": stat.mtime.toUTCString(),
        "Access-Control-Allow-Origin": "*",
        "Content-Security-Policy": [
          "default-src 'self'",
          "script-src 'self' https://static.cloudflareinsights.com 'wasm-unsafe-eval' 'unsafe-inline' blob:",
          "connect-src 'self' blob:" + (listener.clusterSources || ""),
          "style-src 'self' https://fonts.googleapis.com 'unsafe-inline'",
          "img-src *",
          "font-src *",
          "worker-src 'self' blob:",
          "object-src 'none'",
          "base-uri 'self'",
          // The wildcard excludes the file: parent when iframe.html is opened from disk.
          "frame-ancestors * file:",
        ].join("; "),
      };
      // Piggyback only the negative hint on the bundle download, including
      // cache revalidation. Direct QUIC clients still fetch fresh pins.
      if (path.basename(file).startsWith("bundle.")) {
        headers["X-Flowrix-Transport"] = !credentials || proxied(request) ? "websocket" : "auto";
      }
      if (notModified(request, etag, stat.mtime)) {
        // Before any read: the browser has these bytes, so neither the disk
        // nor the event loop pays for them.
        response.writeHead(304, headers);
        response.end();
        return true;
      }
      body = head ? null : fs.readFileSync(file);
      headers["Content-Type"] =
          mimeTypes[path.extname(file).toLowerCase()] || "application/octet-stream";
      headers["Content-Length"] = head ? Number(stat.size) : body.length;
      response.writeHead(200, headers);
      response.end(body === null ? undefined : body);
      return true;
    } catch (e) {
      return false;
    }
  };

  const onRequest = (request, response) => {
    const url = (request.url || "/").split("?")[0];
    if (Module.flixWebhooks && (url === "/api/v1/webhooks" || url.startsWith("/api/v1/webhooks/"))) {
      Module.flixWebhooks.handle(request, response, url);
      return;
    }
    if (Module.flixPush && url.startsWith("/push/")) {
      Module.flixPush.handle(request, response, url);
      return;
    }
    const head = request.method === "HEAD";
    if (request.method !== "GET" && !head) {
      response.writeHead(405, { "Content-Type": "text/plain", "Allow": "GET, HEAD" });
      response.end("method not allowed\n");
      return;
    }

    if (url === "/transport-info") {
      // A request that came through Cloudflare's proxy was dialled at a
      // Cloudflare address, and Cloudflare carries TCP only: a WebTransport
      // handshake to that host can never land, and the client would wait out
      // its whole handshake timeout before falling back -- on every new tab,
      // since the client remembers the failure per tab only. So the answer
      // through the proxy is WebSocket, and the advertisement stands for
      // anyone who reached this server directly.
      const body = JSON.stringify(proxied(request)
          ? { webtransport: false, port: advertisement.port, path: advertisement.path }
          : advertisement);
      response.writeHead(200, {
        "Content-Type": "application/json",
        "Content-Length": Buffer.byteLength(body),
        "Cache-Control": "no-store",
        // The page is normally served from this very origin, so this is only
        // for a split setup -- a client build served from somewhere else.
        "Access-Control-Allow-Origin": "*",
      });
      response.end(head ? undefined : body);
      return;
    }

    // Decoded, normalised, and required to stay under the root: `..` and an
    // encoded `%2e%2e` are the same request, and neither may leave.
    let decoded;
    try {
      decoded = decodeURIComponent(url);
    } catch (e) {
      response.writeHead(400, { "Content-Type": "text/plain" });
      response.end("bad request\n");
      return;
    }
    const target = path.resolve(webRoot, "." + path.posix.normalize(decoded));
    if (target !== webRoot && !target.startsWith(webRoot + path.sep)) {
      response.writeHead(403, { "Content-Type": "text/plain" });
      response.end("forbidden\n");
      return;
    }

    // The root means its index. In cpp/build-web the client's page is named
    // after its output (bundle.html) rather than index.html, which is the
    // name it is staged into dist/ under, so both are tried. Only the root:
    // no directory below it holds anything of the web build's.
    //
    // Anything off the list is a 404, never a 403, and the same 404 whether
    // or not the file is there: a refusal that differed would tell a probe
    // which of the names it guessed exist.
    const name = path.relative(webRoot, target);
    const candidates = name === "" ? ["index.html", "bundle.html"]
                                   : servedFiles.has(name) ? [name] : [];
    for (const candidate of candidates) {
      if (sendFile(request, response, path.join(webRoot, candidate), head)) return;
    }

    response.writeHead(404, { "Content-Type": "text/plain" });
    response.end(head ? undefined : "not found\n");
  };

  const http = tcpTls ? require("https") : require("http");
  const server = tcpTls ? http.createServer(credentials, onRequest) : http.createServer(onRequest);

  // --- the WebSocket server --------------------------------------------------
  // Written out rather than required from npm, because a dependency here is a
  // dependency no deployed box has. The update ships dist/ and preserves
  // node_modules -- which is the right call, since node_modules holds native
  // builds for that host -- so an npm package this file reaches for is missing
  // on every box until somebody ssh`s in and installs it, and the failure lands
  // as a server that will not start. RFC 6455`s server half is a sha1 in the
  // handshake and a header of at most fourteen bytes per frame; owning that is
  // smaller than living with that failure mode. dist/ now needs nothing
  // installed beside it at all.
  //
  // Deliberately absent: permessage-deflate, which is never negotiated because
  // no extension is ever echoed -- these payloads are already-packed binary and
  // compressing them again would cost CPU per tick to save nothing.

  // The RFC`s constant. Hashed with the client`s key, it is the whole of the
  // handshake`s proof that a WebSocket server -- rather than something that
  // echoes headers -- read the request.
  const kAcceptGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  // The ceiling on one message, so that a corrupt or hostile length prefix
  // costs a dropped connection rather than the heap. protocol.h caps an
  // application frame at 1 MiB and transport.cpp hands the transport at most
  // 16 KiB at a time, so nothing legitimate comes close.
  const kMaxMessageBytes = 1 << 20;
  // What Node may be holding for a socket before a ping goes unanswered. A
  // pong is written here, inside the data handler, where the C++ backlog cap
  // (transport.cpp) never sees it until its next pass -- so a peer that pings
  // and never reads had this side queue pongs for it as fast as it could send
  // them, a hundred megabytes and more for one socket. The RFC lets a pong
  // answer only the most recent ping, and no browser pings at all.
  const kPongBacklogBytes = 64 * 1024;
  // How long a socket this side has closed is given to finish closing. end()
  // queues the close frame behind whatever is already buffered, and a peer
  // that has stopped reading never takes it: the socket, and every byte
  // queued on it, would stay for as long as the peer kept it open.
  const kCloseGraceMs = 5000;
  // How long a WebTransport session has from arriving to opening its stream.
  const kWebTransportOpenMs = 10000;

  // A frame this side sends: FIN always set, never masked (the RFC forbids a
  // server masking), and header and payload in one allocation so they leave as
  // one write -- two would be two segments on a NODELAY socket.
  const encode = (opcode, payload) => {
    const length = payload.length;
    const headerBytes = length < 126 ? 2 : length < 65536 ? 4 : 10;
    const out = Buffer.allocUnsafe(headerBytes + length);
    out[0] = 0x80 | opcode;
    if (length < 126) {
      out[1] = length;
    } else if (length < 65536) {
      out[1] = 126;
      out.writeUInt16BE(length, 2);
    } else {
      out[1] = 127;
      // The high half of a 64-bit length. Zero for anything this sends, and
      // kMaxMessageBytes is what keeps that true.
      out.writeUInt32BE(0, 2);
      out.writeUInt32BE(length, 6);
    }
    out.set(payload, headerBytes);
    return out;
  };

  // Every upgraded socket, so that closing the listener closes them too rather
  // than leaving a process alive on sockets nobody will read again.
  const open = new Set();

  const upgrade = (request, socket, head) => {
    const refuse = (status, reason, extra) => {
      socket.write("HTTP/1.1 " + status + " " + reason + "\r\n" +
                   (extra || "") + "Connection: close\r\n\r\n");
      socket.destroy();
    };

    const headers = request.headers;
    if (String(headers["upgrade"] || "").toLowerCase() !== "websocket") {
      return refuse(400, "Bad Request");
    }
    // 13 is the only version there has ever been, and the RFC`s answer to any
    // other is to say so rather than to guess.
    if (headers["sec-websocket-version"] !== "13") {
      return refuse(426, "Upgrade Required", "Sec-WebSocket-Version: 13\r\n");
    }
    const key = headers["sec-websocket-key"];
    if (!key) return refuse(400, "Bad Request");

    const response = [
      "HTTP/1.1 101 Switching Protocols",
      "Upgrade: websocket",
      "Connection: Upgrade",
      "Sec-WebSocket-Accept: " +
          crypto.createHash("sha1").update(key + kAcceptGuid).digest("base64"),
    ];
    // The public JSON stream shares the game upgrade and framing, but never
    // creates a game session. Do not downgrade an event request to binary
    // on a shard, a cluster link or an unsupported protocol version.
    const offered = String(headers["sec-websocket-protocol"] || "")
                        .split(",").map((name) => name.trim());
    const events = offered.some(name => name.startsWith("flowrix.events."));
    if (events) {
      if (!Module.flixWebhooks || wantsNone) return refuse(404, "Not Found");
      const api = Module.flixWebhooks.websocket;
      if (request.method !== "GET" || request.url !== api.path || offered.length !== 1 ||
          offered[0] !== api.protocol || !/^[A-Za-z0-9+/]{22}==$/.test(key)) {
        return refuse(400, "Bad Request");
      }
      response.push("Sec-WebSocket-Protocol: " + api.protocol);
    } else if (offered.includes("binary")) {
      response.push("Sec-WebSocket-Protocol: binary");
    }

    const channel = net.channel();
    channel.peer = (socket.remoteAddress || "") + ":" + (socket.remotePort || 0);
    // Verbatim, and believed by nobody here: the server decides which of these
    // a proxy in front of it vouches for, from who the peer is (clientAddress
    // in server/account_limits.h). Only the right-hand end of the hop list is
    // kept -- the entries a proxy appended are always the last ones, and the
    // rest is whatever the client chose to write.
    const header = (name) => {
      const value = headers[name];
      return typeof value === "string" ? value.slice(0, 200) : "";
    };
    const hops = typeof headers["x-forwarded-for"] === "string"
        ? headers["x-forwarded-for"].split(",") : [];
    channel.forwardedFor = hops.slice(-8).join(",").slice(-400);
    channel.realIp = header("x-real-ip");
    channel.cfConnectingIp = header("cf-connecting-ip");
    // Which socket this is: "/link" is another server of a sharded game.
    channel.path = (request.url || "/").split("?")[0].slice(0, 200);
    channel.state = 1;
    channel.sender = (bytes) => socket.write(encode(0x2, bytes));
    // encode() copies the payload into the frame it allocates before it
    // returns, so this sender keeps nothing of what it is handed: flix_ch_send
    // can give it a view straight into the heap and skip a copy of its own.
    channel.copiesPayload = true;
    // What Node is holding and has not handed to the kernel: the same question
    // bufferedAmount answers in the page, and the backpressure signal
    // writeAvailable() stops feeding.
    channel.bufferedFn = () => socket.writableLength || 0;

    // Every close this side makes, whoever asked for it: the close frame is
    // queued with end() rather than the socket destroyed, so that it is
    // actually flushed -- and the socket is destroyed anyway once
    // kCloseGraceMs have passed, for the peer that never takes it.
    let ending = false;
    let stream, heartbeat;
    const detach = () => {
      if (!stream) return;
      clearInterval(heartbeat);
      stream.detach();
    };
    const end = (payload) => {
      if (ending) return;
      ending = true;
      detach();
      try { socket.end(encode(0x8, payload)); } catch (e) { }
      setTimeout(() => { try { socket.destroy(); } catch (e) { } }, kCloseGraceMs).unref();
    };
    // 1000, not an empty close: the browser reports an empty one as 1005 "no
    // status", and a player's disconnect line should say the game server
    // let go (1000) as plainly as it says a hop in between did (1006).
    channel.closer = () => {
      const payload = Buffer.allocUnsafe(2);
      payload.writeUInt16BE(1000, 0);
      end(payload);
    };

    // A close this side starts over the peer`s own bytes: say why in the
    // frame, then stop reading, so a peer that keeps talking cannot keep this
    // connection`s buffer growing after it has been given up on.
    const drop = (reason, code) => {
      const payload = Buffer.allocUnsafe(2);
      payload.writeUInt16BE(code, 0);
      try { socket.pause(); } catch (e) { }
      end(payload);
      net.fail(channel, reason);
    };

    const writeEvent = (opcode, payload) => {
      if (ending || socket.destroyed) return;
      if (socket.writableLength + payload.length > 65536) return drop("slow event reader", 1013);
      try { socket.write(encode(opcode, payload)); } catch (e) { drop(e, 1011); }
    };
    if (events) {
      const address = Module.ccall("flix_event_address", "string",
          ["string", "string", "string", "string"],
          [channel.peer, channel.forwardedFor, channel.realIp, channel.cfConnectingIp]);
      stream = Module.flixWebhooks.openStream(address,
          msg => writeEvent(0x1, Buffer.from(JSON.stringify(msg))),
          code => drop("event stream closed", code));
      if (!stream) return refuse(429, "Too Many Requests");
    }
    open.add(socket);
    socket.write(response.join("\r\n") + "\r\n\r\n");
    socket.setNoDelay(true);

    // `held` is what has arrived and has been joined into one buffer; `parts`
    // is what has arrived since, not yet joined, and `need` how many bytes the
    // parser has to see before it can get any further. Joining every chunk on
    // arrival copied the whole of a half-delivered frame once per chunk -- a
    // 1 MiB frame paced out in small segments cost the server a second of CPU
    // per connection -- so chunks are only joined once there are enough of
    // them to finish what the parser is waiting for.
    // `fragments` is a message still being delivered across continuation
    // frames -- which no browser sends, and which the protocol allows.
    const empty = Buffer.alloc(0);
    let held = head && head.length ? head : empty;
    let parts = [];
    let partBytes = 0;
    let need = 2;
    let fragments = null;
    let fragmentBytes = 0;
    let frameWindow = 0, frameCount = 0;
    let awaitingPong = false;
    const messageLimit = stream ? 1024 : kMaxMessageBytes;
    const deliver = (bytes) => {
      if (!stream) return net.deliver(channel, bytes);
      if (!require("buffer").isUtf8(bytes)) return drop("invalid event text", 1007);
      stream.receive(bytes.toString("utf8"));
    };

    const consume = (chunk) => {
      if (ending || channel.state === 2) return;
      if (chunk && chunk.length) {
        // Most inputs arrive in one read. Node gives this socket ownership
        // of the chunk, so only a split frame needs reassembly.
        if (!held.length && !partBytes) {
          held = chunk;
        } else {
          parts.push(chunk);
          partBytes += chunk.length;
          if (held.length + partBytes < need) return;
          held = Buffer.concat([held, ...parts], held.length + partBytes);
          parts.length = 0;
          partBytes = 0;
        }
      }
      while (!ending) {
        if (held.length < 2) { need = 2; return; }
        const first = held[0];
        const second = held[1];
        // No extension was negotiated, so a reserved bit means the peer is
        // speaking something this cannot read.
        if ((first & 0x70) !== 0) return drop("reserved bits set", 1002);
        const fin = (first & 0x80) !== 0;
        const opcode = first & 0x0f;
        const control = opcode >= 0x8;
        let length = second & 0x7f;
        let at = 2;
        if (length === 126) {
          if (held.length < 4) { need = 4; return; }
          length = held.readUInt16BE(2);
          at = 4;
        } else if (length === 127) {
          if (held.length < 10) { need = 10; return; }
          // The high half of the 64-bit length: refused rather than read,
          // since anything in it is orders of magnitude past the cap.
          if (held.readUInt32BE(2) !== 0) return drop("frame too large", 1009);
          length = held.readUInt32BE(6);
          at = 10;
        }
        // Three of the RFC`s rules, and the three a corrupt stream breaks
        // first: a client frame is always masked, a control frame is short and
        // never fragmented, and nothing may claim more than the cap.
        if ((second & 0x80) === 0) return drop("client frame is not masked", 1002);
        if (control && (length > 125 || !fin)) return drop("bad control frame", 1002);
        if (length > messageLimit || (opcode === 0 && fragmentBytes + length > messageLimit))
          return drop("message too large", 1009);
        if (stream && opcode === 0x2) return drop("event stream requires text", 1003);
        if (held.length < at + 4 + length) { need = at + 4 + length; return; }
        if (stream) {
          const now = Date.now();
          if (now >= frameWindow) { frameCount = 0; frameWindow = now + 1000; }
          if (++frameCount > 64 || (opcode === 0 && fragments && fragments.length >= 32))
            return drop("too many event frames", 1008);
        }

        // The mask, payload and next frame occupy disjoint ranges. Unmask
        // in place and hand the queue a view until its next drain.
        const endAt = at + 4 + length;
        const payload = held.subarray(at + 4, endAt);
        for (let i = 0; i < length; ++i) payload[i] ^= held[at + (i & 3)];
        held = endAt === held.length ? empty : held.subarray(endAt);

        if (opcode === 0x8) {                  // close: echo the status back
          end(payload.subarray(0, 2));
          // The code the client closed with, for the disconnect log: 1001 is
          // a tab closed or navigated away, 1000 the page's own close().
          const code = payload.length >= 2 ? payload.readUInt16BE(0) : 1005;
          const why = payload.length > 2 ? payload.subarray(2, 2 + 80).toString("utf8") : "";
          net.fail(channel, "client closed (code " + code + (why ? ": " + why : "") + ")");
          return;
        }
        if (opcode === 0x9) {                  // ping: the pong carries it back
          if ((socket.writableLength || 0) < kPongBacklogBytes) {
            try {
              socket.write(encode(0xa, payload));
              channel.wrote = true;
            } catch (e) { }
          }
          continue;
        }
        if (opcode === 0xa) { awaitingPong = false; continue; }

        if (opcode === 0x0) {                  // continuation
          if (!fragments) return drop("continuation without a start", 1002);
          fragmentBytes += length;
          fragments.push(Buffer.from(payload));
          if (fin) {
            deliver(Buffer.concat(fragments, fragmentBytes));
            fragments = null;
            fragmentBytes = 0;
          }
          continue;
        }
        if (opcode !== 0x1 && opcode !== 0x2) return drop("unknown opcode", 1002);
        if (fragments) return drop("message inside a message", 1002);
        if (fin) { deliver(payload); continue; }
        // A fragment can outlive this turn. Do not pin a whole TCP read
        // behind a tiny piece of a message while waiting for the rest.
        fragments = [Buffer.from(payload)];
        fragmentBytes = length;
      }
    };

    socket.on("data", (chunk) => {
      // A throw in here would be an uncaught exception on an event handler,
      // which takes the whole server down over one peer`s bytes.
      try { consume(chunk); } catch (e) { drop(e, 1011); }
    });
    // The first of these to happen is the reason that sticks (net.fail keeps
    // it), so the disconnect log can tell a reset or a timeout (the socket
    // error's code) from a peer that hung up without a close frame -- a proxy
    // in front, or a client whose network went -- from a clean close above.
    socket.on("error", (e) => {
      detach();
      net.fail(channel, "socket error " + String((e && (e.code || e.message)) || "unknown"));
    });
    // An http.Server's sockets are half-open: a peer that hangs up (FIN) is
    // an `end` here, and no `close` follows until this side ends as well. Left
    // alone, the connection -- and the session, and a playing flower -- stayed
    // until something happened to write to it and failed. A peer that has
    // hung up is not coming back: end this side too.
    socket.on("end", () => {
      net.fail(channel, "connection ended without a close frame");
      channel.closer();
    });
    socket.on("close", () => {
      detach();
      open.delete(socket);
      net.fail(channel, "connection ended without a close frame");
    });

    if (stream) {
      // A quiet subscription may wait hours for a rare spawn. Automatic
      // WebSocket pongs keep it live and reclaim disconnected readers.
      heartbeat = setInterval(() => {
        if (awaitingPong) return drop("event reader timed out", 1008);
        awaitingPong = true;
        writeEvent(0x9, empty);
      }, 30000);
      writeEvent(0x1, Buffer.from(JSON.stringify(stream.ready)));
    } else {
      listener.pending.push(net.alloc(channel));
    }
    // The HTTP parser may have read past the handshake into the first frame.
    if (held.length) { try { consume(null); } catch (e) { drop(e, 1011); } }
  };
  server.on("upgrade", upgrade);

  // Direct links can still dial ws on a port that speaks https. The port
  // accepts both kinds of connection, told apart by their
  // first byte (a TLS handshake's is 0x16). Normally only /link is plain.
  let front = server;
  if (tcpTls) {
    // Service workers reject the self-signed development certificate even
    // after a browser lets the player visit the page. HTTP on loopback is a
    // secure context. Offer it only for the auto-detected development pair,
    // never for configured TLS, remote peers or a forwarded request.
    const dev = !certPath && credentials.name === "dev-cert.crt";
    if (dev) console.log("[net] for local Web Push open http://localhost:" + port);
    const localDevRequest = (request) => {
      if (!dev) return false;
      const peer = request.socket.remoteAddress;
      if (peer !== "::1" && peer !== "127.0.0.1" && peer !== "::ffff:127.0.0.1") return false;
      const headers = request.headers;
      if (headers.forwarded || headers["x-forwarded-for"] || headers["x-real-ip"] ||
          headers["cf-connecting-ip"] || headers["x-forwarded-host"]) return false;
      const host = (headers.host || "").toLowerCase();
      const suffix = port === 80 ? "" : ":" + port;
      return host === "localhost" + suffix || host === "127.0.0.1" + suffix ||
             host === "[::1]" + suffix;
    };
    const plain = require("http").createServer((request, response) => {
      if (localDevRequest(request)) return onRequest(request, response);
      response.writeHead(400, { "Content-Type": "text/plain" });
      response.end("this port speaks https\n");
    });
    plain.on("upgrade", (request, socket, head) => {
      const route = (request.url || "/").split("?")[0];
      const localGame = route === "/ws" && localDevRequest(request) &&
                        request.headers.origin === "http://" + request.headers.host;
      if (route !== "/link" && !localGame) {
        socket.write("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
        socket.destroy();
        return;
      }
      upgrade(request, socket, head);
    });
    // How long a socket may say nothing before it is let go of: until its
    // first byte nobody else has it to time it out.
    const kFirstByteMs = 15000;
    front = require("net").createServer((socket) => {
      socket.setTimeout(kFirstByteMs, () => socket.destroy());
      socket.on("error", () => { });
      socket.once("data", (chunk) => {
        socket.setTimeout(0);
        socket.pause();
        socket.unshift(chunk);
        (chunk[0] === 0x16 ? server : plain).emit("connection", socket);
        process.nextTick(() => socket.resume());
      });
    });
  }

  // EADDRINUSE and its kind arrive here, after listen() has returned. Fatal on
  // the game's own port, as it always was; the link between servers is an
  // addition to a running game, and its owner is told (Listener::lateError).
  front.on("error", (e) => {
    net.fail(listener, e && e.message ? e.message : e);
    if (!wantsNone) throw e;
  });
  front.listen(port, bindHost || undefined);
  listener.closer = () => {
    for (const socket of open) { try { socket.destroy(); } catch (e) { } }
    open.clear();
    try { front.close(); } catch (e) { }
    if (front !== server) { try { server.close(); } catch (e) { } }
  };

  // WebTransport is best-effort and entirely optional: the QUIC stack is a
  // native dependency that may not be installed or may not match this host,
  // and it needs the certificate the plain listener can do without. Failing
  // any of that costs the deployment WebTransport and nothing else.
  if (credentials) {
    const esmImport = new Function("specifier", "return import(specifier)");
    esmImport("@fails-components/webtransport").then((module) => {
      const quic = new module.Http3Server({
        port: port,
        host: bindHost || "::",
        // Signs the QUIC stack's address-validation tokens, which is what
        // stops a spoofed source address from getting a session. It never
        // leaves the process, so a fresh value per boot is right.
        secret: crypto.randomBytes(32).toString("hex"),
        cert: credentials.cert.toString(),
        privKey: credentials.key.toString(),
      });
      quic.startServer();
      return quic.ready.then(() => quic);
    }).then((quic) => {
      advertisement.webtransport = true;
      const previous = listener.closer;
      listener.closer = () => { previous(); try { quic.stopServer(); } catch (e) { } };
      console.log("[net] webtransport listening on udp/" + port);

      (async () => {
        const sessions = quic.sessionStream("/wt").getReader();
        for (;;) {
          const next = await sessions.read();
          if (next.done) break;
          const session = next.value;
          (async () => {
            const channel = net.channel();
            let slot = -1;
            // A session that never finishes its handshake, or never opens the
            // stream the client always opens first, is closed rather than held:
            // nothing else would ever let it go.
            const deadline = setTimeout(() => { try { session.close(); } catch (e) { } },
                                        kWebTransportOpenMs);
            try {
              await session.ready;
              const streams = session.incomingBidirectionalStreams.getReader();
              const first = await streams.read();
              clearTimeout(deadline);
              if (first.done || !first.value) throw new Error("no stream");
              const writer = first.value.writable.getWriter();
              const reader = first.value.readable.getReader();
              channel.peer = String(session.peerAddress || "");
              channel.state = 1;
              channel.sender = (bytes) => {
                channel.outstanding += bytes.length;
                writer.write(bytes).then(
                  () => { channel.outstanding -= bytes.length; },
                  (e) => { channel.outstanding -= bytes.length; net.fail(channel, e); });
              };
              channel.bufferedFn = () => channel.outstanding;
              channel.closer = () => { try { session.close(); } catch (e) { } };
              slot = net.alloc(channel);
              listener.pending.push(slot);
              for (;;) {
                const result = await reader.read();
                if (result.done) break;
                net.deliver(channel, result.value);
              }
              net.fail(channel, "stream ended");
            } catch (e) {
              clearTimeout(deadline);
              net.fail(channel, e);
              try { session.close(); } catch (ignored) { }
            }
          })();
        }
      })();
    }).catch((e) => {
      console.log("[net] webtransport unavailable (" + e + "); websocket only");
    });
  }

  return id;
});
// clang-format on

// clang-format off
// A page opened on any member can be sent to any other one. Allow only
// public game endpoints, never arbitrary policy text from a greeting.
EM_JS(void, flix_ch_cluster_hosts, (int listenerId, const char* hostsPtr), {
  const net = Module.flixNet;
  const listener = net.get(listenerId);
  if (!listener || !listener.listener) return;
  const sources = new Set();
  for (const endpoint of UTF8ToString(hostsPtr).split(" ")) {
    if (!/^[a-zA-Z0-9.-]+:[0-9]+$/.test(endpoint)) continue;
    const port = Number(endpoint.split(":")[1]);
    if (port < 1 || port > 65535) continue;
    sources.add(" wss://" + endpoint);
    sources.add(" https://" + endpoint);
    if (!net.httpsPorts.includes(port)) {
      sources.add(" ws://" + endpoint);
      sources.add(" http://" + endpoint);
    }
  }
  listener.clusterSources = Array.from(sources).join("");
});

// Accept the next pending connection.
// Time O(pending), space O(1).
EM_JS(int, flix_ch_accept, (int listenerId), {
  const listener = Module.flixNet.get(listenerId);
  if (!listener || !listener.listener || listener.pending.length === 0) return -1;
  return listener.pending.shift();
});
// clang-format on

// --- both ------------------------------------------------------------------

// clang-format off
// Read the connection state.
// Time O(1), space O(1).
EM_JS(int, flix_ch_state, (int id), {
  const slot = Module.flixNet.get(id);
  return slot ? slot.state : 2;
});
// clang-format on

// A transport backlog can only grow on a write. Check it once after each
// batch, including writes made by flush() outside the listener's poll.
// clang-format off
EM_JS(int, flix_ch_needs_service, (int id), {
  const channel = Module.flixNet.get(id);
  if (!channel || channel.state !== 1) return 1;
  if (!channel.wrote) return channel.queued !== 0;
  channel.wrote = false;
  return 1;
});
// clang-format on

// clang-format off
// Copy incoming bytes into the game buffer.
// Time O(bytes) amortized, space O(1).
EM_JS(int, flix_ch_recv, (int id, char* out, int capacity, double* agePtr), {
  const channel = Module.flixNet.get(id);
  if (!channel || channel.listener) return -1;
  // Closed AND drained is the only end-of-stream: bytes that arrived before
  // the close still belong to the caller.
  if (channel.chunks.length === 0) return channel.state === 2 ? -1 : 0;
  // From the oldest chunk only, never across two, so the one age written
  // back is true of every byte handed out.
  const chunk = channel.chunks[channel.head];
  const take = Math.min(capacity, chunk.length - channel.headAt);
  HEAPU8.set(take === chunk.length ? chunk : chunk.subarray(channel.headAt, channel.headAt + take), out);
  HEAPF64[agePtr >> 3] = Math.max(0, performance.now() - channel.arrivals[channel.head]);
  channel.headAt += take;
  channel.queued -= take;
  if (channel.headAt >= chunk.length) {
    // readAvailable drains to empty in one turn. Advance through a burst
    // without shifting every later chunk and timestamp on each read.
    if (++channel.head === channel.chunks.length) {
      channel.head = 0;
      channel.chunks.length = channel.arrivals.length = 0;
    }
    channel.headAt = 0;
  }
  return take;
});
// clang-format on

// clang-format off
// Send bytes over the network channel.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_ch_send, (int id, const char* data, int size), {
  const channel = Module.flixNet.get(id);
  if (!channel || channel.listener || channel.state !== 1 || !channel.sender) return 0;
  try {
    // Only synchronous, copying senders may see a view of the moving heap.
    const view = HEAPU8.subarray(data, data + size);
    channel.sender(channel.copiesPayload ? view : view.slice());
    channel.wrote = true;
    return 1;
  } catch (e) {
    Module.flixNet.fail(channel, e);
    return 0;
  }
});
// clang-format on

// clang-format off
// Count the bytes waiting to be sent.
// Time O(1), space O(1).
EM_JS(double, flix_ch_buffered, (int id), {
  const channel = Module.flixNet.get(id);
  if (!channel || channel.listener || !channel.bufferedFn) return 0;
  try { return channel.bufferedFn(); } catch (e) { return 0; }
});
// clang-format on

// clang-format off
// Close the network channel.
// Time O(connections), space O(1).
EM_JS(void, flix_ch_close, (int id), {
  const net = Module.flixNet;
  const slot = net.get(id);
  if (!slot) return;
  if (slot.listener) {
    // Anything accepted but never handed to C++ is closed too, rather than
    // left holding a socket nobody will ever read.
    for (const pending of slot.pending) {
      const channel = net.get(pending);
      if (channel && channel.closer) { try { channel.closer(); } catch (e) { } }
      net.release(pending);
    }
    slot.pending.length = 0;
  }
  if (slot.closer) { try { slot.closer(); } catch (e) { } }
  slot.state = 2;
  net.release(id);
});
// clang-format on

// The caller owns the buffer. The obvious shape -- return a malloc'd string --
// needs _malloc exported to JavaScript, which is a link setting a caller of
// this header would have no reason to expect it imposes.
// clang-format off
// Read text from the channel.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_ch_text, (int id, int which, char* out, int capacity), {
  const slot = Module.flixNet.get(id);
  const fields = ["peer", "error", "forwardedFor", "realIp", "cfConnectingIp", "path"];
  const value = !slot || !fields[which] ? "" : String(slot[fields[which]] || "");
  stringToUTF8(value, out, capacity);
});
// clang-format on

namespace flix::net::web {

namespace {

/// One init, lazily, so nothing has to be sequenced against startup order.
/// Ensure the init.
/// Time O(1), space O(1).
void ensureInit() {
    static bool done = false;
    if (done) return;
    flix_net_init();
    done = true;
}

/// Peers, close reasons and forwarding headers are all short -- the upgrade
/// handler caps the headers -- and a caller that wanted more would be logging
/// a JavaScript exception, which is worth truncating rather than allocating
/// for. `which` indexes flix_ch_text's field list: 0 the peer, 1 the close
/// reason, 2-4 the forwarding headers, 5 the WebSocket's path.
/// Get the text.
/// Time O(bytes), space O(bytes).
std::string text(int channel, int which) {
    char buffer[512] = {0};
    flix_ch_text(channel, which, buffer, static_cast<int>(sizeof buffer));
    return std::string(buffer);
}

} // namespace

// Open a network connection.
// Time O(bytes), space O(bytes).
int connect(const std::string& host, std::uint16_t port, const std::string& path, bool secure) {
    ensureInit();
    return flix_ch_connect(host.c_str(), static_cast<int>(port), path.c_str(), secure ? 1 : 0);
}

// Listen for incoming connections.
// Time O(bytes), space O(bytes).
int listen(std::uint16_t port, const std::string& bindHost, const std::string& certPath,
           const std::string& keyPath, const std::string& webRoot) {
    ensureInit();
    return flix_ch_listen(static_cast<int>(port), bindHost.c_str(), certPath.c_str(), keyPath.c_str(),
                          webRoot.c_str());
}

// Accept the next incoming connection.
// Time O(pending), space O(1).
int accept(int listener) {
    return flix_ch_accept(listener);
}

void setClusterHosts(int listener, const std::string& hosts) {
    if (listener != kInvalid) flix_ch_cluster_hosts(listener, hosts.c_str());
}

// Read the state of the web channel.
// Time O(1), space O(1).
State state(int channel) {
    return static_cast<State>(flix_ch_state(channel));
}

bool needsService(int channel) {
    return flix_ch_needs_service(channel) != 0;
}

// Read the next network message.
// Time O(bytes) amortized, space O(1).
int recv(int channel, void* buffer, int capacity, double& ageMillis) {
    return flix_ch_recv(channel, static_cast<char*>(buffer), capacity, &ageMillis);
}

// Send the message.
// Time O(bytes), space O(bytes).
bool send(int channel, const void* data, int size) {
    return flix_ch_send(channel, static_cast<const char*>(data), size) != 0;
}

// Measure the queued network data.
// Time O(1), space O(1).
std::size_t buffered(int channel) {
    const double bytes = flix_ch_buffered(channel);
    return bytes > 0 ? static_cast<std::size_t>(bytes) : 0;
}

// Close the web channel.
// Time O(connections), space O(1).
void close(int channel) {
    flix_ch_close(channel);
}

// Get the peer.
// Time O(bytes), space O(bytes).
std::string peer(int channel) {
    return text(channel, 0);
}
// Get the error.
// Time O(bytes), space O(bytes).
std::string error(int channel) {
    return text(channel, 1);
}

// Read the forwarded address information.
// Time O(bytes), space O(bytes).
ForwardedHeaders forwarded(int channel) {
    ForwardedHeaders headers;
    headers.forwardedFor = text(channel, 2);
    headers.realIp = text(channel, 3);
    headers.cfConnectingIp = text(channel, 4);
    return headers;
}

// Get the path.
// Time O(bytes), space O(bytes).
std::string path(int channel) {
    return text(channel, 5);
}

} // namespace flix::net::web

#else // !__EMSCRIPTEN__

namespace flix::net::web {

// Natively there is no JavaScript runtime and transport.cpp uses real sockets;
// these exist so the API links on both builds and a caller can use it without
// an #ifdef of its own. Every one of them fails.
// Open a network channel.
// Time O(1), space O(1) (native stub).
int connect(const std::string&, std::uint16_t, const std::string&, bool) {
    return kInvalid;
}
// Listen for incoming connections.
// Time O(1), space O(1) (native stub).
int listen(std::uint16_t, const std::string&, const std::string&, const std::string&,
           const std::string&) {
    return kInvalid;
}
// Accept the next incoming connection.
// Time O(1), space O(1) (native stub).
int accept(int) {
    return kInvalid;
}
void setClusterHosts(int, const std::string&) {}
// Read the channel's connection state.
// Time O(1), space O(1) (native stub).
State state(int) {
    return State::Closed;
}
bool needsService(int) {
    return true;
}
// Read the next network message.
// Time O(1), space O(1) (native stub).
int recv(int, void*, int, double&) {
    return -1;
}
// Send the message.
// Time O(1), space O(1) (native stub).
bool send(int, const void*, int) {
    return false;
}
// Count bytes waiting to be sent.
// Time O(1), space O(1) (native stub).
std::size_t buffered(int) {
    return 0;
}
// Close the network channel.
// Time O(1), space O(1) (native stub).
void close(int) {
}
// Get the remote peer address.
// Time O(1), space O(1) (native stub).
std::string peer(int) {
    return {};
}
// Read the last channel error.
// Time O(1), space O(1) (native stub).
std::string error(int) {
    return {};
}
// Read the forwarded address information.
// Time O(1), space O(1) (native stub).
ForwardedHeaders forwarded(int) {
    return {};
}
// Get the requested channel path.
// Time O(1), space O(1) (native stub).
std::string path(int) {
    return {};
}

} // namespace flix::net::web

#endif
