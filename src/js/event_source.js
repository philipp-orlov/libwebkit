// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// EventSource (WEBKIT_WITH_EVENT_STREAMS): server-sent events, in place of the one of the prelude that never connects.
(function (global) {
'use strict';
const load = global.__load, abort = global.__abort;
const documentBase = () => (global.document ? global.document.baseURI : location.href);
class EventSource extends EventTarget {
    #url; #credentials; #state = 0; #id = 0; #timer = 0; #retry = 3000; #lastId = ''; #handlers = {};
    #decoder; #text; #data; #type; #nextId; #origin;
    constructor(url, options = {}) {
        super();
        let u;
        try {
            u = new URL(String(url), documentBase());
        } catch {
            throw new DOMException(`Failed to construct 'EventSource': Cannot open an EventSource to '${url}'. The URL is invalid.`, 'SyntaxError');
        }
        this.#url = u.href;
        this.#credentials = !!(options && options.withCredentials);
        this.#connect();
    }
    get url() { return this.#url; }
    get withCredentials() { return this.#credentials; }
    get readyState() { return this.#state; }
    close() {
        this.#state = 2;
        clearTimeout(this.#timer);
        if (this.#id) abort(this.#id);
        this.#id = 0;
    }
    #connect() {
        this.#decoder = new TextDecoder();
        this.#text = this.#data = this.#type = '';
        this.#nextId = this.#lastId;
        const headers = ['Accept', 'text/event-stream', 'Cache-Control', 'no-cache'];
        if (this.#lastId) headers.push('Last-Event-ID', this.#lastId);
        const credentials = this.#credentials || new URL(this.#url).origin === location.origin;
        this.#id = load('GET', this.#url, headers, null, credentials,
            (status, statusText, list, bytes, url, redirected, error, streamed) => {
                if (this.#state === 2) return;
                // A server that is away can come back; another status or another type ends it.
                if (error && !error.startsWith('blocked')) { this.#again(); return; }
                if (error || status !== 200 || !streamed) { this.#fail(); return; }
                this.#origin = new URL(url).origin;
                this.#state = 1;
                this.dispatchEvent(new Event('open'));
            }, 'cors',
            (bytes, end) => {
                if (this.#state !== 1) return;
                if (end) this.#again(); else this.#take(this.#decoder.decode(bytes, { stream: true }));
            }, true);
    }
    #fail() {
        this.close();
        this.dispatchEvent(new Event('error'));
    }
    #again() {
        this.#id = 0;
        this.#state = 0;
        this.dispatchEvent(new Event('error'));
        if (this.#state === 0) this.#timer = setTimeout(() => this.#connect(), this.#retry);
    }
    #take(text) {
        text = this.#text + text;
        let at = 0;
        for (const ends = /\r\n|\r|\n/g; ;) {
            ends.lastIndex = at;
            const m = ends.exec(text);
            // (A CR at the end can be the first half of a CRLF.)
            if (!m || (m[0] === '\r' && ends.lastIndex === text.length)) break;
            const line = text.slice(at, m.index);
            at = ends.lastIndex;
            this.#line(line);
            if (this.#state !== 1) return;
        }
        this.#text = text.slice(at);
    }
    #line(line) {
        if (!line) {
            this.#lastId = this.#nextId;
            const data = this.#data, type = this.#type || 'message';
            this.#data = this.#type = '';
            if (!data) return;
            const event = new MessageEvent(type, { data: data.slice(0, -1) });
            for (const [name, value] of [['origin', this.#origin], ['lastEventId', this.#lastId]])
                Object.defineProperty(event, name, { value, enumerable: true });
            this.dispatchEvent(event);
            return;
        }
        const colon = line.indexOf(':');
        if (colon === 0) return;
        const name = colon < 0 ? line : line.slice(0, colon);
        let value = colon < 0 ? '' : line.slice(colon + 1);
        if (value[0] === ' ') value = value.slice(1);
        if (name === 'data') this.#data += value + '\n';
        else if (name === 'event') this.#type = value;
        else if (name === 'id') { if (!value.includes('\0')) this.#nextId = value; }
        else if (name === 'retry' && /^[0-9]+$/.test(value)) this.#retry = Number(value);
    }
    static {
        for (const type of ['open', 'message', 'error']) {
            Object.defineProperty(EventSource.prototype, 'on' + type, {
                get() { return this.#handlers[type]?.handler ?? null; },
                set(handler) {
                    const old = this.#handlers[type];
                    if (old) this.removeEventListener(type, old.listener);
                    delete this.#handlers[type];
                    if (typeof handler !== 'function') return;
                    const listener = (event) => handler.call(this, event);
                    this.#handlers[type] = { handler, listener };
                    this.addEventListener(type, listener);
                },
                configurable: true, enumerable: true,
            });
        }
        for (const [name, value] of Object.entries({ CONNECTING: 0, OPEN: 1, CLOSED: 2 })) {
            Object.defineProperty(EventSource, name, { value, enumerable: true });
            Object.defineProperty(EventSource.prototype, name, { value, enumerable: true });
        }
    }
    get [Symbol.toStringTag]() { return 'EventSource'; }
}
Object.defineProperty(global, 'EventSource', { value: EventSource, writable: true, configurable: true, enumerable: false });
})(globalThis);
