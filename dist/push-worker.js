// No fetch handler or asset cache. Builds are revalidated by the game loader.
self.addEventListener('install', event => event.waitUntil(self.skipWaiting()));

async function display(body, testClient) {
    const windows = testClient ? Promise.resolve([testClient]) :
        self.clients.matchAll({ type: 'window', includeUncontrolled: true });
    const send = message => windows.then(windows => {
        for (const client of windows) client.postMessage(message);
    });
    const inGame = send({ type: 'flowrix-notice', body, test: !!testClient });
    try {
        await self.registration.showNotification('flowrix.sussybite.dev', { body, icon: '/icon-192.png' });
    } catch (error) {
        console.warn('Flowrix could not display the system notification', error);
        await send({ type: 'flowrix-display-error' });
    }
    await inGame;
}

self.addEventListener('push', (event) => {
    console.log('Push received', event.data?.text());
    event.waitUntil(display(event.data?.text() || 'New notification in the game feed.'));
});

self.addEventListener('message', event => {
    if (event.data?.type === 'flowrix-test' && event.source?.type === 'window') {
        event.waitUntil(display('This is a test notification from Flowrix.', event.source));
    }
});

self.addEventListener('pushsubscriptionchange', (event) => {
    const update = (subscription, method) => fetch('/push/subscription', {
        method, mode: 'same-origin', redirect: 'error',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(subscription),
    });
    event.waitUntil((async () => {
        if (event.oldSubscription) await update(event.oldSubscription, 'DELETE');
        if (event.newSubscription) {
            const cache = await caches.open('flowrix-push');
            const saved = await cache.match('/push/subscription');
            const muted = saved ? await saved.json() : undefined;
            await update({ ...event.newSubscription.toJSON(), muted }, 'POST');
        }
    })());
});

self.addEventListener('notificationclick', (event) => {
    event.notification.close();
    event.waitUntil((async () => {
        const windows = await self.clients.matchAll({ type: 'window', includeUncontrolled: true });
        for (const client of windows) {
            const url = new URL(client.url);
            if (['/', '/index.html', '/bundle.html'].includes(url.pathname) &&
                !url.searchParams.has('host') && !url.searchParams.has('port')) return client.focus();
        }
        return self.clients.openWindow('/');
    })());
});
