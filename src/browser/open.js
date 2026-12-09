const api = globalThis.browser ?? chrome;

if (document.documentElement.hasAttribute("data-swatch-open")) {
    document.documentElement.setAttribute("data-swatch-extension", "");
    api.runtime.sendMessage("swatch-open").then((handled) => {
        if (!handled)
            location.replace("/");
    }).catch(() => location.replace("/"));
}
