// Online client only (--pre-js). A PushSubscription is already a persistent,
// per-browser setting. Never infer opt-in from notification permission alone.
(() => {
    if (Module.arguments?.includes('--session-scope')) return; // Playing on another server.
    const state = Module.webPush = { enabled: false, busy: false, hint: '', muted: 0 };
    if (!window.isSecureContext || !('serviceWorker' in navigator) ||
        !window.PushManager || !window.Notification || window.top !== window) {
        state.hint = !window.isSecureContext ? 'Open the game over HTTPS to enable alerts.'
            : 'Unavailable here. On iOS, open from the Home Screen.';
        return;
    }

    const worker = '/push-worker.js';
    const allKinds = 0x7f; // One bit per net::NotificationKind.
    const info = () => !state.enabled ? 'Get new feed alerts even when the game is closed.'
        : state.muted === allKinds ? 'All alert types are off. Select one below.'
        : 'Choose which feed alerts reach this browser.';
    const blocked = 'Notifications are blocked in your browser settings.';
    const request = (url, options) => fetch(url, {
        mode: 'same-origin', redirect: 'error', signal: AbortSignal.timeout(15000), ...options,
    });
    const save = (subscription, method) => request('/push/subscription', {
        method, headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(subscription),
    });

    // Only the mask is stored here. Cache Storage lets the worker carry it
    // to a renewed subscription even when there is no game tab open.
    const validMask = muted => Number.isInteger(muted) && muted >= 0 && muted <= allKinds;
    async function loadMuted() {
        try {
            const cache = await caches.open('flowrix-push');
            const saved = await cache.match('/push/subscription');
            const muted = await saved?.json();
            if (validMask(muted)) state.muted = muted;
        } catch {
            // The server still has the choices for the current endpoint.
        }
    }

    async function remember(muted) {
        state.muted = muted;
        try {
            const cache = await caches.open('flowrix-push');
            await cache.put('/push/subscription', new Response(String(muted)));
            return true;
        } catch {
            return false;
        }
    }

    async function reconcile(subscription) {
        await loadMuted();
        const result = await save({ ...subscription.toJSON(), muted: state.muted, sync: true }, 'POST');
        if (result.status === 200) {
            const muted = Number(await result.text());
            if (validMask(muted) && muted !== state.muted) await remember(muted);
        }
        return result;
    }

    async function current(sync = false) {
        const registration = await navigator.serviceWorker.getRegistration('/');
        if (registration?.active?.scriptURL !== location.origin + worker) return null;
        if (sync) registration.update().catch(() => {});
        return registration.pushManager.getSubscription();
    }

    // Re-read after switching tabs or changing permissions outside the game.
    async function refresh(sync = false) {
        if (state.busy) return;
        state.busy = true;
        try {
            const subscription = Notification.permission === 'granted' ? await current(sync) : null;
            state.enabled = !!subscription;
            if (!state.enabled) state.notice = null;
            // The browser can rotate the endpoint while the game is closed.
            // Reconcile once at startup without ever prompting or subscribing.
            if (subscription && sync && !(await reconcile(subscription)).ok) {
                state.hint = 'Could not sync. Turn alerts off and on to retry.';
                return;
            }
            if (subscription && !sync) await loadMuted();
            state.hint = Notification.permission === 'denied' ? blocked : info();
        } catch {
            state.hint = 'Could not check notifications. Try again.';
        } finally {
            state.busy = false;
        }
    }

    async function enable() {
        // Ask immediately on the settings click, before any network awaits.
        state.hint = 'Waiting for notification permission...';
        if (Notification.permission !== 'granted' &&
            await Notification.requestPermission() !== 'granted') {
            state.hint = Notification.permission === 'denied' ? blocked : 'Permission not granted. Try again.';
            return;
        }
        state.hint = 'Contacting the push server...';
        const response = await request('/push/key');
        if (!response.ok) {
            state.hint = 'Push server unavailable (HTTP ' + response.status + ').';
            return;
        }
        const key = (await response.text()).trim();
        state.hint = 'Starting the notification worker...';
        let pushManager;
        try {
            await navigator.serviceWorker.register(worker);
            pushManager = (await navigator.serviceWorker.ready).pushManager;
        } catch {
            // Clicking through a TLS warning cannot authorize a worker.
            const local = ['localhost', '127.0.0.1', '[::1]'].includes(location.hostname);
            state.hint = local && location.protocol === 'https:'
                ? 'For local alerts, open http://' + location.host
                : 'Worker failed. Check the site certificate and worker URL.';
            return;
        }
        state.hint = 'Connecting to the browser push service...';
        const subscription = await pushManager.subscribe({ userVisibleOnly: true, applicationServerKey: key });
        state.hint = 'Saving notification settings...';
        const result = await reconcile(subscription).catch(() => null);
        if (!result?.ok) {
            // A rejected subscription must not look enabled after a reload.
            await subscription.unsubscribe();
            state.hint = result ? 'Server rejected notifications (HTTP ' + result.status + ').'
                                : 'Could not save notifications. Check your connection.';
            return;
        }
        state.enabled = true;
        state.hint = info();
    }

    async function disable() {
        const subscription = await current();
        if (subscription) {
            // Stop locally even when the server is down. Expired endpoints
            // are also removed on the next delivery.
            const saved = subscription.toJSON();
            const removed = await subscription.unsubscribe();
            if (!removed && await current()) throw new Error('Still subscribed');
            await save(saved, 'DELETE').catch(() => {});
        }
        state.enabled = false;
        state.notice = null;
        state.hint = info();
    }

    state.toggleKind = async kind => {
        if (!state.enabled || state.busy) return;
        state.busy = true;
        state.hint = 'Saving notification settings...';
        try {
            const subscription = await current();
            const muted = state.muted ^ (1 << kind);
            if (!subscription || !(await save({ ...subscription.toJSON(), muted }, 'POST')).ok) {
                throw new Error('Not saved');
            }
            state.hint = await remember(muted) ? info() : 'Saved on server. Browser storage unavailable.';
        } catch {
            state.hint = 'Could not save alert types. Try again.';
        } finally {
            state.busy = false;
        }
    };

    state.toggle = async () => {
        if (state.busy || Notification.permission === 'denied') return;
        state.busy = true;
        state.hint = state.enabled ? 'Turning off notifications...' : 'Turning on notifications...';
        try {
            if (state.enabled) await disable();
            else await enable();
        } catch (error) {
            if (Notification.permission === 'denied') state.hint = blocked;
            else if (state.enabled) state.hint = 'Could not unsubscribe. Check browser settings.';
            else if (error.name === 'AbortError') state.hint = 'Browser push service unavailable. Try again.';
            else if (error.name === 'NotAllowedError') state.hint = 'Allow notifications in your browser settings.';
            else state.hint = 'Could not reach the push server. Check your connection.';
        } finally {
            state.busy = false;
        }
    };

    // A display test is local to this browser. It never creates a feed entry
    // or sends a push to other players.
    let testTimer;
    state.test = async () => {
        if (!state.enabled || state.busy) return;
        state.busy = true;
        state.hint = 'Testing notification display...';
        const failed = () => {
            testTimer = null;
            state.busy = false;
            state.hint = 'No worker response. Reload the game and retry.';
        };
        try {
            const registration = await navigator.serviceWorker.getRegistration('/');
            if (registration?.active?.scriptURL !== location.origin + worker) return failed();
            registration.active.postMessage({ type: 'flowrix-test' });
            testTimer = setTimeout(failed, 5000);
        } catch {
            failed();
        }
    };

    navigator.serviceWorker.addEventListener('message', ({ source, data }) => {
        if (source?.scriptURL !== location.origin + worker || !state.enabled) return;
        if (data?.type === 'flowrix-display-error') {
            state.hint = 'Browser alert failed. Check notification settings.';
        } else if (data?.type === 'flowrix-notice') {
            if (data.test && testTimer) {
                clearTimeout(testTimer);
                testTimer = null;
                state.busy = false;
                state.hint = 'No desktop alert? Check system notification settings.';
            }
            // Keep only the latest notice while this tab is in the background.
            // Start its six seconds when the game can actually draw it.
            state.notice = { body: data.body, until: 0 };
        }
    });
    window.addEventListener('focus', () => refresh());
    refresh(true);
})();
