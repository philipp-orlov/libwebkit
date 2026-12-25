// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Notification interface (WEBKIT_WITH_NOTIFICATIONS). The program shows the notifications (webkit::Notifications);
// the natives are in bindings_services.cpp. showNotification() of a service worker is in service_worker.js.
(function (global) {
'use strict';
const native = global.__notifications;
delete global.__notifications;
const hidden = (o, name, value) => Object.defineProperty(o, name, { value, writable: true, configurable: true });
const wordOf = () => (isSecureContext ? native.permission() : 'denied');
const showing = new Map();  // id → Notification: it stays while the user sees it
const fire = (n, type) => {
    const event = new Event(type, { cancelable: type === 'click' });
    const handler = n['on' + type];
    if (typeof handler === 'function') n.addEventListener(type, handler, { once: true });
    n.dispatchEvent(event);
    if (typeof handler === 'function') n.removeEventListener(type, handler);
};
class Notification extends EventTarget {
    #id = 0; #title; #o;
    constructor(title, options = {}) {
        if (arguments.length < 1) throw new TypeError("Failed to construct 'Notification': 1 argument required, but only 0 present.");
        super();
        const saved = options?.__saved;
        if (!saved && !global.document && !global.postMessage) throw new TypeError("Failed to construct 'Notification': Illegal constructor. Use ServiceWorkerRegistration.showNotification() instead.");
        if (options?.actions?.length && !saved) throw new TypeError("Failed to construct 'Notification': Actions are only supported for persistent notifications shown using ServiceWorkerRegistration.showNotification().");
        this.#title = String(title);
        const o = options ?? {}, text = (v) => (v === undefined ? '' : String(v)), url = (v) => (v === undefined ? '' : new URL(String(v), global.document?.baseURI ?? location.href).href);
        this.#o = { body: text(o.body), tag: text(o.tag), lang: text(o.lang), dir: o.dir === undefined ? 'auto' : String(o.dir), icon: url(o.icon), badge: url(o.badge), image: url(o.image),
            silent: o.silent ?? null, requireInteraction: !!o.requireInteraction, renotify: !!o.renotify, timestamp: Number(o.timestamp ?? Date.now()),
            data: saved ? o.data : o.data === undefined ? null : structuredClone(o.data),
            actions: Object.freeze([...(o.actions ?? [])].map((a) => Object.freeze({ action: String(a.action), title: String(a.title), icon: url(a.icon) }))) };
        for (const type of ['click', 'show', 'close', 'error']) this['on' + type] = null;
        if (saved) { hidden(this, 'close', saved); return; }
        if (wordOf() !== 'granted') { setTimeout(() => fire(this, 'error'), 0); return; }
        this.#id = native.show(this.#title, this.#o.body, this.#o.tag, (what) => {
            if (what === 'close' || what === 'error') showing.delete(this.#id);
            fire(this, what);
        });
        showing.set(this.#id, this);
    }
    static get permission() { return wordOf(); }
    static get maxActions() { return 0; }
    static requestPermission(done) {
        return new Promise((resolve) => {
            const end = () => { const word = wordOf(); if (typeof done === 'function') done(word); resolve(word); };
            if (!isSecureContext) return end();
            native.request(end);
        });
    }
    get title() { return this.#title; }
    close() { if (showing.has(this.#id)) native.close(this.#id); }
    static __read(n, name) { return n.#o[name]; }
}
const read = Notification.__read;
delete Notification.__read;
for (const name of ['body', 'tag', 'lang', 'dir', 'icon', 'badge', 'image', 'silent', 'requireInteraction', 'renotify', 'timestamp', 'data', 'actions'])
    Object.defineProperty(Notification.prototype, name, { get() { return read(this, name); }, enumerable: true, configurable: true });
Object.defineProperty(Notification.prototype, Symbol.toStringTag, { value: 'Notification', configurable: true });
Object.defineProperty(global, 'Notification', { value: Notification, writable: true, configurable: true });
if (global.navigator?.permissions) {
    const query = navigator.permissions.query;
    navigator.permissions.query = (d) => (d?.name === 'notifications' || d?.name === 'push'
        ? Promise.resolve({ name: d.name, state: { default: 'prompt' }[wordOf()] ?? wordOf(), onchange: null }) : query.call(navigator.permissions, d));
}
})(globalThis);
