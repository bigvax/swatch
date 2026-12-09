const api = globalThis.browser ?? chrome;
const openPath = "/__swatch/open";
const pending = new Map();
let requests = Promise.resolve();

async function openProject(launcher, source) {
    const current = await api.tabs.get(launcher.id);
    if (current.url !== source.href)
        return;

    const scope = JSON.stringify([source.origin, launcher.incognito, launcher.cookieStoreId]);
    const tabs = (await api.tabs.query({ url: [`http://${source.hostname}/*`] }))
        .filter((tab) => tab.id !== launcher.id && tab.url &&
            tab.incognito === launcher.incognito && tab.cookieStoreId === launcher.cookieStoreId &&
            new URL(tab.url).origin === source.origin);
    const existing = tabs
        .filter((tab) => !new URL(tab.url).pathname.startsWith("/__swatch/"))
        .sort((a, b) => Number(b.windowId === launcher.windowId) - Number(a.windowId === launcher.windowId) ||
            (b.lastAccessed ?? 0) - (a.lastAccessed ?? 0))[0];
    // A second click may arrive before the first launcher has finished navigating.
    const opening = pending.get(scope);
    const target = existing ?? tabs.find((tab) => tab.id === opening?.id && tab.url === source.href);
    if (!target) {
        await api.tabs.update(launcher.id, { url: new URL("/", source).href });
        const navigation = { id: launcher.id };
        pending.set(scope, navigation);
        setTimeout(() => {
            if (pending.get(scope) === navigation)
                pending.delete(scope);
        }, 5000);
        return;
    }

    await api.tabs.update(target.id, { active: true });
    // A slow request must not close a tab the user has already navigated elsewhere.
    const handoff = await api.tabs.get(launcher.id);
    if (handoff.url === source.href && (!handoff.pendingUrl || handoff.pendingUrl === source.href))
        await api.tabs.remove(launcher.id);
    // A window manager can deny focus even after the tab has been selected.
    await api.windows.update(target.windowId, { focused: true }).catch(() => {});
}

api.runtime.onMessage.addListener((message, sender, reply) => {
    if (message !== "swatch-open" || sender.frameId !== 0 || !sender.tab || !sender.url)
        return false;

    const source = new URL(sender.url);
    if (source.protocol !== "http:" || !["localhost", "127.0.0.1"].includes(source.hostname) ||
        source.pathname !== openPath || source.search || source.hash)
        return false;

    const request = requests.then(() => openProject(sender.tab, source));
    requests = request.catch(() => {});
    request.then(() => reply(true), () => reply(false));
    return true;
});
