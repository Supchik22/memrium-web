/* The sign-in forms of a page: tells the browser that there is one and what was signed in with, and fills in what the
 * browser hands back. Runs in the top frame only, in a world of its own: the page's scripts neither see it nor can
 * speak through it. */
(() => {
    "use strict";
    const post = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.login;
    if (!post || !/^https:$|^http:$/.test(location.protocol))
        return;
    /* (in the clear over the network: only this computer's own) */
    if (location.protocol === "http:" && !/^(localhost|127\.0\.0\.1|\[::1\])$/.test(location.hostname))
        return;

    const say = (kind, more) => post.postMessage(JSON.stringify(Object.assign({ kind, origin: location.origin }, more)));
    const seen = (e) => e.getClientRects().length > 0 && getComputedStyle(e).visibility !== "hidden";
    const inputs = (root) => [...root.querySelectorAll("input")];
    const passwordField = () => inputs(document).find((e) => e.type === "password" && seen(e) && e.autocomplete !== "new-password")
        || inputs(document).find((e) => e.type === "password" && seen(e));
    const named = (e) => ["text", "email", "tel"].includes(e.type) && seen(e);

    /* the name's field: the one marked as such, else the last text field before the password */
    function nameField(password) {
        const all = inputs(password ? password.form || document : document);
        const marked = all.find((e) => named(e) && /username|email/.test(e.autocomplete));
        if (marked || !password)
            return marked;
        return all.slice(0, all.indexOf(password)).reverse().find(named);
    }

    let told = false, last = "", filled = null;

    function look() {
        const password = passwordField();
        if (password && !told) {
            told = true;
            say("form");
        } else if (!password) {
            told = false;
            /* (a sign-in in two steps: the name is typed on the page before the password's) */
        }
    }

    function sent() {
        const password = [...inputs(document)].reverse().find((e) => e.type === "password" && e.value);
        const name = nameField(password);
        if (!password) {
            if (name && name.value)
                say("name", { user: name.value });
            return;
        }
        const user = name ? name.value : "";
        const now = JSON.stringify([user, password.value]);
        /* (what was filled in and left as it was is not news) */
        if (now === last || now === filled)
            return;
        last = now;
        say("login", { user, password: password.value });
    }

    addEventListener("submit", sent, true);
    addEventListener("keydown", (e) => {
        if (e.key === "Enter" && e.target instanceof HTMLInputElement)
            sent();
    }, true);
    addEventListener("click", (e) => {
        const at = e.target instanceof Element && e.target.closest("button, input[type=submit], input[type=image], [role=button]");
        if (at)
            sent();
    }, true);

    let due = 0;
    new MutationObserver(() => {
        if (!due)
            due = setTimeout(() => { due = 0; look(); }, 300);
    }).observe(document.documentElement, { childList: true, subtree: true, attributes: true, attributeFilter: ["type", "style", "class", "hidden"] });
    look();

    /* pages built by scripts listen for "input" rather than read the field */
    function put(field, value) {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value").set.call(field, value);
        field.dispatchEvent(new Event("input", { bubbles: true }));
        field.dispatchEvent(new Event("change", { bubbles: true }));
    }

    window.memriumFill = (what) => {
        /* (the page may have gone elsewhere since it was asked about) */
        if (what.origin !== location.origin)
            return;
        const password = passwordField();
        const name = nameField(password);
        if (!what.chosen && (password && password.value || name && name.value && name.value !== what.user))
            return;
        if (name && what.user)
            put(name, what.user);
        if (password)
            put(password, what.password);
        filled = JSON.stringify([what.user, what.password]);
    };
})();
