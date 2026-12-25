// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Service workers and the Cache API (WEBKIT_WITH_SERVICE_WORKERS): the interfaces, for pages, dedicated workers (the
// caches only) and service workers. The natives are in bindings_service_worker.cpp, the workers in page/service_worker.cpp.
(function (global) {
'use strict';
const native = global.__serviceWorkers;
delete global.__serviceWorkers;
const { hidden, define, fireAt, encodeMessage, toPort, messageFrom, decodeMessage } = native.tools;
const key = {};
const guard = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
const fail = (name, message) => new DOMException(message, name);
const failure = (text) => {
    const at = text.indexOf(': '), name = text.slice(0, at), message = text.slice(at + 2);
    return name === 'TypeError' ? new TypeError(message) : fail(name, message);
};
const flat = (headers) => {
    const out = [];
    for (const [k, v] of headers) out.push(k, v);
    return out;
};
const base = () => (global.document ? document.baseURI : location.href);

// ------------------------------------------------------------------------------------------------- caches ---
const requestOf = (input) => (input instanceof Request ? input : new Request(input));
const noFragment = (url) => { const at = url.indexOf('#'); return at < 0 ? url : url.slice(0, at); };
const noSearch = (url) => { const u = new URL(url); u.search = u.hash = ''; return u.href; };
const responseOf = (record, meta) => {
    const opaque = meta.y === 'opaque';
    const r = new Response(null, { status: meta.s, statusText: meta.t, headers: meta.H });
    const body = native.body(record, meta.U);
    if (opaque) hidden(r, '__opaque', body); else r.__bytes = body;
    r.__url = opaque ? '' : meta.U; r.__type = meta.y; r.__redirected = meta.r;
    return r;
};
class Cache {
    #name;
    constructor(k, name) { guard(k); this.#name = name; }
    // The responses of a request, as [record, metadata].
    #find(request, options = {}) {
        const all = native.entries(this.#name), out = [];
        let url = null;
        if (request !== undefined) {
            request = requestOf(request);
            if (request.method !== 'GET' && !options?.ignoreMethod) return out;
            url = options?.ignoreSearch ? noSearch(request.url) : noFragment(request.url);
        }
        for (let i = 0; i < all.length; i += 2) {
            const meta = JSON.parse(all[i + 1]);
            if (url !== null) {
                if ((options?.ignoreSearch ? noSearch(meta.u) : meta.u) !== url) continue;
                const vary = !options?.ignoreVary && meta.H.find(([k]) => k === 'vary');
                if (vary) {
                    const had = new Headers(meta.h);
                    if (vary[1].split(',').some((n) => (n = n.trim()) === '*' || had.get(n) !== request.headers.get(n))) continue;
                }
            }
            out.push([all[i], meta]);
        }
        return out;
    }
    async match(request, options) {
        const found = this.#find(request, options)[0];
        return found && responseOf(...found);
    }
    async matchAll(request, options) { return this.#find(request, options).map((e) => responseOf(...e)); }
    async keys(request, options) { return this.#find(request, options).map(([, meta]) => new Request(meta.u, { headers: meta.h })); }
    async delete(request, options) {
        const found = this.#find(request, options);
        for (const [record] of found) native.drop(record);
        return found.length > 0;
    }
    async put(request, response) {
        request = requestOf(request);
        if (!/^https?:/.test(request.url)) throw new TypeError(`Failed to execute 'put' on 'Cache': Request scheme '${new URL(request.url).protocol.slice(0, -1)}' is unsupported`);
        if (request.method !== 'GET') throw new TypeError(`Failed to execute 'put' on 'Cache': Request method '${request.method}' is unsupported`);
        if (!(response instanceof Response)) throw new TypeError("Failed to execute 'put' on 'Cache': parameter 2 is not of type 'Response'.");
        if (response.status === 206) throw new TypeError("Failed to execute 'put' on 'Cache': Partial response (status code 206) is unsupported");
        if (response.type === 'error') throw new TypeError("Failed to execute 'put' on 'Cache': The response is an error.");
        if ((response.headers.get('vary') ?? '').split(',').some((n) => n.trim() === '*')) throw new TypeError("Failed to execute 'put' on 'Cache': Vary header contains *");
        const meta = { u: noFragment(request.url), h: [...request.headers], s: response.status, t: response.statusText, H: [...response.headers],
            U: response.url, y: response.type, r: response.redirected };
        const body = response.__opaque ?? await response.__take();
        for (const [record] of this.#find(request)) native.drop(record);
        if (!native.put(this.#name, JSON.stringify(meta), body)) throw fail('QuotaExceededError', 'Quota exceeded.');
    }
    async add(request) { return this.addAll([request]); }
    async addAll(requests) {
        const list = Array.from(requests, requestOf);
        for (const r of list)
            if (r.method !== 'GET' || !/^https?:/.test(r.url)) throw new TypeError("Failed to execute 'addAll' on 'Cache': the request is not a GET request with http or https.");
        const responses = await Promise.all(list.map((r) => fetch(r)));
        for (const r of responses)
            if (!r.ok || r.status === 206) throw new TypeError("Failed to execute 'addAll' on 'Cache': Request failed");
        for (let i = 0; i < list.length; ++i) await this.put(list[i], responses[i]);
    }
}
class CacheStorage {
    constructor(k) { guard(k); }
    async open(name) { name = String(name); native.openCache(name); return new Cache(key, name); }
    async has(name) { return native.cacheNames().includes(String(name)); }
    async delete(name) { return native.deleteCache(String(name)); }
    async keys() { return native.cacheNames(); }
    async match(request, options) {
        for (const name of options?.cacheName !== undefined ? [String(options.cacheName)] : native.cacheNames()) {
            const r = await new Cache(key, name).match(request, options);
            if (r) return r;
        }
        return undefined;
    }
}
define('Cache', Cache);
define('CacheStorage', CacheStorage);
define('caches', new CacheStorage(key));
if (!native.setHook) return;  // (a dedicated worker)

// ------------------------------------------------------------------------------------------ registrations ---
const views = new Map();  // id → ServiceWorkerRegistration
const workers = new Map();  // id → ServiceWorker
class ServiceWorker extends EventTarget {
    #id; #url;
    constructor(k, [id, url, state]) {
        guard(k);
        super();
        this.#id = id;
        this.#url = url;
        hidden(this, '__state', state);
        this.onstatechange = this.onerror = null;
    }
    get scriptURL() { return this.#url; }
    get state() { return this.__state; }
    postMessage(message, transfer) {
        const via = (j, b, m) => native.post(this.#id, j, b, m);
        via(...encodeMessage(message, transfer, via));
    }
}
const workerOf = (view) => {
    if (!view) return null;
    let w = workers.get(view[0]);
    if (!w) workers.set(view[0], (w = new ServiceWorker(key, view)));
    return w;
};
class NavigationPreloadManager {
    constructor(k) { guard(k); }
    async enable() {}
    async disable() {}
    async setHeaderValue() {}
    async getState() { return { enabled: false, headerValue: 'true' }; }
}
class ServiceWorkerRegistration extends EventTarget {
    #id; #scope; #preload = new NavigationPreloadManager(key);
    constructor(k, id, scope) {
        guard(k);
        super();
        this.#id = id;
        this.#scope = scope;
        for (const name of ['__installing', '__waiting', '__active']) hidden(this, name, null);
        this.onupdatefound = null;
    }
    get installing() { return this.__installing; }
    get waiting() { return this.__waiting; }
    get active() { return this.__active; }
    get scope() { return this.#scope; }
    get updateViaCache() { return 'imports'; }
    get navigationPreload() { return this.#preload; }
    update() { return new Promise((resolve, reject) => native.update(this.#id, (error, view) => (error ? reject(failure(error)) : resolve(sync(view))))); }
    async unregister() { return native.unregister(this.#id); }
    static __id(r) { return r.#id; }
}
const idOf = ServiceWorkerRegistration.__id;
delete ServiceWorkerRegistration.__id;
// Notifications of a registration (WEBKIT_WITH_NOTIFICATIONS): they stay after the page and the worker are gone.
const noticeOf = (id, title, options) => new Notification(title, { ...decodeMessage(options, []), __saved: () => native.closeNotice(id) });
if (native.showNotice) {
    const saved = ['body', 'tag', 'lang', 'dir', 'icon', 'badge', 'image', 'silent', 'requireInteraction', 'renotify', 'timestamp', 'data', 'actions'];
    Object.assign(ServiceWorkerRegistration.prototype, {
        async showNotification(title, options = {}) {
            if (arguments.length < 1) throw new TypeError("Failed to execute 'showNotification' on 'ServiceWorkerRegistration': 1 argument required, but only 0 present.");
            const what = "Failed to execute 'showNotification' on 'ServiceWorkerRegistration': ";
            if (!this.active) throw new TypeError(what + 'No active registration available on the ServiceWorkerRegistration.');
            if (Notification.permission !== 'granted') throw new TypeError(what + 'No notification permission has been granted for this origin.');
            const n = new Notification(title, { ...options, __saved: () => {} });
            const [json] = encodeMessage(Object.fromEntries(saved.map((k) => [k, n[k]])), undefined, null);
            return new Promise((resolve, reject) => native.showNotice(idOf(this), n.title, n.body, n.tag, json, (ok) => (ok ? resolve() : reject(new TypeError(what + 'The notification does not show.')))));
        },
        async getNotifications(filter) {
            const v = native.notices(idOf(this)), out = [];
            for (let i = 0; i < v.length; i += 3) out.push(noticeOf(v[i], v[i + 1], v[i + 2]));
            return filter?.tag ? out.filter((n) => n.tag === String(filter.tag)) : out;
        },
    });
}
// The registration of a view [id, scope, installing, waiting, active], brought up to it. The events of the changes come
// when `events` is true.
const sync = (view, events = false, found = false) => {
    if (!view) return undefined;
    const [id, scope, ...slots] = view;
    let r = views.get(id);
    if (!r) views.set(id, (r = new ServiceWorkerRegistration(key, id, scope)));
    const before = [r.__installing, r.__waiting, r.__active];
    [r.__installing, r.__waiting, r.__active] = slots.map(workerOf);
    if (!events) return r;  // (the states of the workers change with their events)
    const now = new Map(slots.filter(Boolean).map((v) => [workerOf(v), v[2]]));
    for (const w of before) if (w && !now.has(w)) now.set(w, 'redundant');
    if (found) fireAt(r, new Event('updatefound'));
    for (const [w, state] of now) {
        if (w.__state === state) continue;
        w.__state = state;
        fireAt(w, new Event('statechange'));
    }
    return r;
};
for (const C of [ServiceWorker, ServiceWorkerRegistration, NavigationPreloadManager]) define(C.name, C);

if (native.register) {
    // ------------------------------------------------------------------------------------------ a page ---
    class ServiceWorkerContainer extends EventTarget {
        #ready; #resolve; #started = false; #waiting = []; #onmessage = null;
        constructor(k) {
            guard(k);
            super();
            this.oncontrollerchange = this.onmessageerror = null;
            native.setHook((kind, ...args) => {
                if (kind === 'state') {
                    sync(args[0], true, args[1]);
                    this.#check();
                } else if (kind === 'controller') {
                    fireAt(this, new Event('controllerchange'));
                } else if (kind === 'message') {
                    if (this.#started || document.readyState !== 'loading') this.#deliver(args);
                    else if (this.#waiting.push(args) === 1) document.addEventListener('DOMContentLoaded', () => this.startMessages(), { once: true });
                }
            });
        }
        #deliver([json, buffers, from]) {
            const worker = workerOf(from), back = (j, b, m) => native.post(from[0], j, b, m);
            if (json[0] === 'P') toPort(json, buffers, back);
            else fireAt(this, messageFrom(json, buffers, back, { source: worker, origin: location.origin }));
        }
        #check() {
            if (!this.#resolve) return;
            const view = native.match(location.href);
            if (view?.[4]) { this.#resolve(sync(view)); this.#resolve = null; }
        }
        get controller() { return workerOf(native.controller()); }
        get ready() {
            if (!this.#ready) {
                this.#ready = new Promise((resolve) => { this.#resolve = resolve; });
                this.#check();
            }
            return this.#ready;
        }
        get onmessage() { return this.#onmessage; }
        set onmessage(f) { this.#onmessage = f; this.startMessages(); }
        startMessages() {
            this.#started = true;
            for (const args of this.#waiting.splice(0)) this.#deliver(args);
        }
        register(url, options = {}) {
            return new Promise((resolve, reject) => {
                if (arguments.length < 1) throw new TypeError("Failed to execute 'register' on 'ServiceWorkerContainer': 1 argument required, but only 0 present.");
                native.register(new URL(String(url), base()).href, options?.scope === undefined ? null : String(options.scope), options?.type === 'module',
                    (error, view) => (error ? reject(failure(error)) : resolve(sync(view))));
            });
        }
        async getRegistration(url = '') { return sync(native.match(new URL(String(url), base()).href)); }
        async getRegistrations() { return native.list().map((v) => sync(v)); }
    }
    define('ServiceWorkerContainer', ServiceWorkerContainer);
    Object.defineProperty(Object.getPrototypeOf(navigator), 'serviceWorker', { value: new ServiceWorkerContainer(key), writable: true, configurable: true, enumerable: true });
    return;
}

// ------------------------------------------------------------------------------------------- a service worker ---
class ExtendableEvent extends Event {
    constructor(type, init) { super(type, init); hidden(this, '__promises', []); hidden(this, '__open', true); }
    waitUntil(promise) {
        if (!this.__open) throw fail('InvalidStateError', "Failed to execute 'waitUntil' on 'ExtendableEvent': The event handler is already finished and no extend lifetime promises are outstanding.");
        this.__promises.push(Promise.resolve(promise));
    }
}
class FetchEvent extends ExtendableEvent {
    constructor(type, init = {}) {
        super(type, init);
        hidden(this, '__init', init);
        hidden(this, '__answer', null);
        hidden(this, '__late', false);
        hidden(this, '__handled', new Promise((resolve) => hidden(this, '__settle', resolve)));
    }
    get request() { return this.__init.request; }
    get clientId() { return this.__init.clientId ?? ''; }
    get resultingClientId() { return this.__init.resultingClientId ?? ''; }
    get replacesClientId() { return ''; }
    get preloadResponse() { return Promise.resolve(undefined); }
    get handled() { return this.__handled; }
    get isReload() { return false; }
    respondWith(response) {
        if (this.__late || this.__answer) throw fail('InvalidStateError', "Failed to execute 'respondWith' on 'FetchEvent': The event has already been responded to.");
        this.__answer = Promise.resolve(response);
        this.stopImmediatePropagation();
        this.waitUntil(this.__answer);
    }
}
class ExtendableMessageEvent extends ExtendableEvent {
    constructor(type, init = {}) { super(type, init); hidden(this, '__init', init); }
    get data() { return this.__init.data ?? null; }
    get origin() { return this.__init.origin ?? ''; }
    get lastEventId() { return ''; }
    get source() { return this.__init.source ?? null; }
    get ports() { return this.__init.ports ?? []; }
}
class NotificationEvent extends ExtendableEvent {
    constructor(type, init = {}) { super(type, init); hidden(this, '__init', init); }
    get notification() { return this.__init.notification; }
    get action() { return this.__init.action ?? ''; }
    get reply() { return null; }
}
class Client {
    #v;
    constructor(k, view) { guard(k); this.#v = view; }
    get id() { return this.#v[0]; }
    get url() { return this.#v[1]; }
    get frameType() { return this.#v[2] ? 'top-level' : 'nested'; }
    get type() { return 'window'; }
    postMessage(message, transfer) {
        const via = (j, b, m) => native.toClient(this.id, j, b, m);
        via(...encodeMessage(message, transfer, via));
    }
}
class WindowClient extends Client {
    #v;
    constructor(k, view) { super(k, view); this.#v = view; }
    get visibilityState() { return this.#v[3] ? 'visible' : 'hidden'; }
    get focused() { return this.#v[4]; }
    async focus() { return this; }
    async navigate(url) {
        if (!native.navigate(this.id, new URL(String(url), location.href).href)) throw new TypeError('This service worker is not the client\'s active service worker.');
        return null;
    }
}
class Clients {
    constructor(k) { guard(k); }
    async matchAll(options) {
        if (options?.type && options.type !== 'window' && options.type !== 'all') return [];
        return native.clients(!!options?.includeUncontrolled).map((v) => new WindowClient(key, v));
    }
    async get(id) { const v = native.clients(true).find((c) => c[0] === String(id)); return v && new WindowClient(key, v); }
    async claim() {
        if (!native.claim()) throw fail('InvalidStateError', 'Only the active worker can claim clients.');
    }
    async openWindow(url) {
        if (!native.openWindow?.(new URL(String(url), location.href).href)) throw fail('InvalidAccessError', 'Not allowed to open a window.');
        return null;
    }
}
let registration;
const setUp = () => {
    registration = sync(native.self());
    const all = [registration.installing, registration.waiting, registration.active].filter(Boolean);
    for (const [name, value] of [['registration', registration], ['clients', new Clients(key)],
        ['serviceWorker', workers.get(native.selfId()) ?? all[0]]])
        Object.defineProperty(global, name, { value, configurable: true, enumerable: true });
    define('skipWaiting', async function skipWaiting() { native.skipWaiting(); });
    for (const name of ['postMessage', 'close', 'name', 'Worker', 'XMLHttpRequest', 'XMLHttpRequestEventTarget', 'XMLHttpRequestUpload'])
        Reflect.deleteProperty(global, name);
    for (const C of [ExtendableEvent, FetchEvent, ExtendableMessageEvent, Client, WindowClient, Clients]) define(C.name, C);
    if (native.showNotice) define('NotificationEvent', NotificationEvent);
    for (const type of ['install', 'activate', 'fetch', 'message', 'messageerror', ...(native.showNotice ? ['notificationclick', 'notificationclose'] : [])]) {
        let handler = null;
        Object.defineProperty(global, 'on' + type, { get: () => handler, set: (f) => { handler = typeof f === 'function' ? f : null; }, configurable: true, enumerable: true });
        global.addEventListener(type, (event) => handler?.call(global, event));
    }
};
// The event, then what it waits for. True: all went well.
const run = async (event) => {
    global.dispatchEvent(event);
    let ok = true;
    for (let i = 0; i < event.__promises.length; ++i)
        try { await event.__promises[i]; } catch (e) { ok = false; if (!(event instanceof FetchEvent)) console.error('Uncaught (in promise)', e); }
    event.__open = false;
    return ok;
};
const answer = async (id, event) => {
    let response;
    try {
        response = await event.__answer;
        if (!(response instanceof Response)) throw new TypeError("Failed to convert value to 'Response'.");
        if (response.bodyUsed || response.__stream?.locked) throw new TypeError('The response has a body that was already used.');
        if (response.type === 'opaqueredirect') { native.decline(id); return; }  // (the network goes the same way again)
        if (response.type === 'error') throw new TypeError('The response is an error.');
        if (response.__opaque) { native.respondOpaque(id, response.__opaque); return; }
    } catch (e) {
        console.error(`The FetchEvent for "${event.request.url}" resulted in a network error response: ${e}`);
        native.respond(id, 0, '', [], '', false, null, false);
        return;
    }
    const head = [response.status, response.statusText, flat(response.headers), response.url, response.redirected];
    if (response.__bytes || !response.__stream || !native.takesPieces(id)) {
        try {
            native.respond(id, ...head, await response.__take(), false);
        } catch {
            native.respond(id, 0, '', [], '', false, null, false);
        }
        return;
    }
    native.respond(id, ...head, null, true);
    response.__used = true;
    const reader = response.__stream.getReader();
    try {
        for (;;) {
            const { value, done } = await reader.read();
            if (done) break;
            native.piece(id, value, false, null);
        }
        native.piece(id, null, true, null);
    } catch (e) {
        native.piece(id, null, true, String(e));
    }
};
native.setHook((kind, ...args) => {
    if (kind === 'setup') return setUp();
    if (kind === 'state') return void sync(args[0], true, args[1]);
    const id = args[0], end = (ok) => native.done(id, ok);
    if (kind === 'install' || kind === 'activate') {
        run(new ExtendableEvent(kind)).then(end);
    } else if (kind === 'notice') {
        const [, type, notice, title, options] = args;
        run(new NotificationEvent(type, { notification: noticeOf(notice, title, options) })).then(end);
    } else if (kind === 'message') {
        const [, json, buffers, from] = args, back = (j, b, m) => native.toClient(from[0], j, b, m);
        if (json[0] === 'P') { toPort(json, buffers, back); end(true); return; }
        const plain = messageFrom(json, buffers, back);
        run(new ExtendableMessageEvent(plain.type, { data: plain.data, ports: plain.ports, origin: location.origin, source: from[0] ? new WindowClient(key, from) : null })).then(end);
    } else if (kind === 'fetch') {
        const [, method, url, headers, body, mode, destination, credentials, referrer, clientId, resultingClientId] = args;
        const pairs = [];
        for (let i = 0; i < headers.length; i += 2) pairs.push([headers[i], headers[i + 1]]);
        const request = new Request(url, { method, headers: pairs, credentials: credentials ? 'include' : 'omit', redirect: mode === 'navigate' ? 'manual' : 'follow' });
        if (body) request.__bytes = body;
        request.__mode = mode;
        hidden(request, '__destination', destination);
        hidden(request, '__referrer', referrer);
        const event = new FetchEvent('fetch', { cancelable: true, request, clientId, resultingClientId });
        const all = run(event);
        event.__late = true;
        if (event.__answer) answer(id, event).then(event.__settle);
        else if (event.defaultPrevented) native.respond(id, 0, '', [], '', false, null, false);
        else { native.decline(id); event.__settle(); }
        // (The event lasts until its answer went out, and until all that it waits for ended.)
        Promise.all([all, event.__answer ? event.__handled : null]).then(() => end(true));
    }
});
})(globalThis);
