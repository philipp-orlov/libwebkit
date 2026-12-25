// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Shared workers (WEBKIT_WITH_SHARED_WORKERS), for the pages and for the worker. The natives are in bindings_worker.cpp.
(function (global) {
'use strict';
const native = global.__sharedWorkers;
delete global.__sharedWorkers;
const { define, fireAt, encodeMessage, toPort, messageFrom } = native.tools;
if (native.connect) {
    define('SharedWorker', class SharedWorker extends EventTarget {
        #port;
        constructor(url, options) {
            super();
            if (arguments.length < 1) throw new TypeError("Failed to construct 'SharedWorker': 1 argument required, but only 0 present.");
            const o = typeof options === 'object' && options ? options : { name: options };
            const href = new URL(String(url), document.baseURI);
            if (href.origin !== location.origin && href.protocol !== 'data:')
                throw new DOMException(`Failed to construct 'SharedWorker': Script at '${href}' cannot be accessed from origin '${location.origin}'.`, 'SecurityError');
            this.onerror = null;
            const { port1, port2 } = new MessageChannel();
            this.#port = port1;
            const via = (j, b, m) => native.post(worker, client, j, b, m);
            const [worker, client] = native.connect(href.href, o.type === 'module', String(o.name ?? ''),
                (json, buffers) => toPort(json, buffers, via), () => fireAt(this, new Event('error')));
            via(...encodeMessage('', [port2], via));
        }
        get port() { return this.#port; }
    });
    return;
}
native.setHook((client, json, buffers) => {
    const back = (j, b, m) => native.toClient(client, j, b, m);
    if (json[0] === 'P') { toPort(json, buffers, back); return; }
    const { ports } = messageFrom(json, buffers, back);
    const event = new MessageEvent('connect', { data: '' });
    for (const [name, value] of [['ports', ports], ['source', ports[0]]]) Object.defineProperty(event, name, { value, enumerable: true });
    global.dispatchEvent(event);
});
Reflect.deleteProperty(global, 'postMessage');
let handler = null;
Object.defineProperty(global, 'onconnect', { get: () => handler, set: (f) => { handler = typeof f === 'function' ? f : null; }, configurable: true, enumerable: true });
global.addEventListener('connect', (event) => handler?.call(global, event));
})(globalThis);
