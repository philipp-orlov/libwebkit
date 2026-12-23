// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Media Source Extensions (WEBKIT_WITH_MEDIA_SOURCE): MediaSource, SourceBuffer and SourceBufferList. The platform has
// the source and its buffers from the time that a media element opens the blob: URL of the MediaSource until the element
// loads another source; this script asks for them by that URL, and sends the events when their state changes.
(function (global) {
'use strict';
const native = global.__mediaSource;
delete global.__mediaSource;
const key = {};
const define = (name, value) => Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
const fail = (name, message) => new DOMException(message, name);
const send = (target, type) => queueMicrotask(() => {
    const event = new Event(type);
    target.dispatchEvent(event);
});
/// on<type> properties.
const handlers = (Class, types) => {
    for (const type of types) {
        const values = new WeakMap();
        Object.defineProperty(Class.prototype, 'on' + type, {
            get() { return values.get(this)?.handler ?? null; },
            set(handler) {
                const old = values.get(this);
                if (old) this.removeEventListener(type, old.listener);
                values.delete(this);
                if (typeof handler !== 'function') return;
                const listener = (event) => handler.call(this, event);
                values.set(this, { handler, listener });
                this.addEventListener(type, listener);
            },
            configurable: true, enumerable: true,
        });
    }
};

/// The ranges [start, end, start, end...] as a TimeRanges.
const rangesOf = (list) => Object.create(TimeRanges.prototype, {
    length: { value: list.length / 2, enumerable: true },
    start: { value: (i) => at(list, i, 0) },
    end: { value: (i) => at(list, i, 1) },
});
const at = (list, i, side) => {
    if (!(i >= 0 && i < list.length / 2)) throw fail('IndexSizeError', `The index ${i} is not in the ranges.`);
    return list[2 * i + side];
};

const sources = new Map();  // URL → MediaSource
const urls = new WeakMap();  // MediaSource → its URLs

class SourceBufferList extends EventTarget {
    #items = [];
    constructor(k) { if (k !== key) throw new TypeError('Illegal constructor'); super(); }
    get length() { return this.#items.length; }
    [Symbol.iterator]() { return this.#items[Symbol.iterator](); }
    get [Symbol.toStringTag]() { return 'SourceBufferList'; }
    static change(list, items, type) {
        for (let i = 0; i < Math.max(items.length, list.#items.length); ++i)
            if (i < items.length) Object.defineProperty(list, i, { value: items[i], configurable: true, enumerable: true }); else delete list[i];
        list.#items = items;
        send(list, type);
    }
    static items(list) { return list.#items; }
}
const { change, items } = SourceBufferList;
delete SourceBufferList.change;
delete SourceBufferList.items;
handlers(SourceBufferList, ['addsourcebuffer', 'removesourcebuffer']);

class SourceBuffer extends EventTarget {
    #parent; #id; #updating = false; #mode = 'segments'; #offset = 0; #start = 0; #end = Infinity;
    constructor(k, parent, id) {
        if (k !== key) throw new TypeError('Illegal constructor');
        super();
        this.#parent = parent;
        this.#id = id;
    }
    #url() {
        const url = this.#parent && urlOf(this.#parent);
        if (!url) throw fail('InvalidStateError', 'This SourceBuffer has been removed from the parent media source.');
        return url;
    }
    #idle() {
        const url = this.#url();
        if (this.#updating) throw fail('InvalidStateError', "This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
        return url;
    }
    get updating() { return this.#updating; }
    get buffered() { return rangesOf(native.buffer(this.#url(), this.#id).slice(2)); }
    get mode() { return this.#mode; }
    set mode(value) {
        if (value !== 'segments' && value !== 'sequence') return;
        this.#place(this.#idle(), { mode: value });
    }
    get timestampOffset() { return this.#offset; }
    set timestampOffset(value) { this.#place(this.#idle(), { offset: finite(value) }); }
    get appendWindowStart() { return this.#start; }
    set appendWindowStart(value) {
        value = finite(value);
        const url = this.#idle();
        if (value < 0 || value >= this.#end) throw new TypeError('The start of the append window is not valid.');
        this.#place(url, { start: value });
    }
    get appendWindowEnd() { return this.#end; }
    set appendWindowEnd(value) {
        value = Number(value);
        const url = this.#idle();
        if (!(value > this.#start)) throw new TypeError('The end of the append window is not valid.');
        this.#place(url, { end: value });
    }
    #place(url, { mode = this.#mode, offset = this.#offset, start = this.#start, end = this.#end }) {
        this.#mode = mode, this.#offset = offset, this.#start = start, this.#end = end;
        native.place(url, this.#id, offset, start, end, mode === 'sequence');
    }
    appendBuffer(data) {
        const bytes = data instanceof ArrayBuffer ? new Uint8Array(data)
            : ArrayBuffer.isView(data) ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength) : null;
        if (!bytes) throw new TypeError("Failed to execute 'appendBuffer' on 'SourceBuffer': the parameter is not an ArrayBuffer or a view of one.");
        const url = this.#idle();
        if (native.state(url)?.[0] === 0) throw fail('InvalidStateError', 'The media source is closed.');
        if (!native.append(url, this.#id, bytes)) throw fail('QuotaExceededError', 'The SourceBuffer is full, and cannot free space to append additional buffers.');
        this.#updating = true;
        send(this, 'updatestart');
    }
    abort() {
        const url = this.#url();
        if (this.#parent.readyState !== 'open') throw fail('InvalidStateError', "The media source is not 'open'.");
        native.abort(url, this.#id);
        this.#start = 0;
        this.#end = Infinity;
        if (this.#updating) {
            this.#updating = false;
            send(this, 'abort');
            send(this, 'updateend');
        }
    }
    remove(start, end) {
        start = finite(start), end = Number(end);
        const url = this.#idle();
        if (start < 0 || !(end > start)) throw new TypeError('The range to remove is not valid.');
        if (!native.remove(url, this.#id, start, end)) throw fail('InvalidStateError', 'The range cannot be removed now.');
        this.#updating = true;
        send(this, 'updatestart');
    }
    get [Symbol.toStringTag]() { return 'SourceBuffer'; }
    /// The state of the platform changed.
    static poll(buffer, url) {
        if (!buffer.#updating || !buffer.#parent) return;
        const [updating, failed] = native.buffer(url, buffer.#id);
        if (updating) return;
        buffer.#updating = false;
        send(buffer, failed ? 'error' : 'update');
        send(buffer, 'updateend');
    }
    static detach(buffer) {
        const { id, updating } = { id: buffer.#id, updating: buffer.#updating };
        buffer.#updating = false;
        buffer.#parent = null;
        if (updating) { send(buffer, 'abort'); send(buffer, 'updateend'); }
        return id;
    }
}
const { poll, detach } = SourceBuffer;
delete SourceBuffer.poll;
delete SourceBuffer.detach;
handlers(SourceBuffer, ['updatestart', 'update', 'updateend', 'error', 'abort']);
const finite = (value) => {
    value = Number(value);
    if (!Number.isFinite(value)) throw new TypeError('The provided value is not a finite number.');
    return value;
};
/// The URL at which a media element has the source open.
const urlOf = (source) => (urls.get(source) || []).find((url) => native.state(url)) || null;

const states = ['closed', 'open', 'ended'];
class MediaSource extends EventTarget {
    #state = 'closed';
    #buffers = new SourceBufferList(key);
    #active = new SourceBufferList(key);
    static get canConstructInDedicatedWorker() { return false; }
    static isTypeSupported(type) { return !!String(type) && native.supports(String(type)); }
    get sourceBuffers() { return this.#buffers; }
    get activeSourceBuffers() { return this.#active; }
    get readyState() { return this.#state; }
    get duration() {
        const url = urlOf(this);
        return this.#state === 'closed' || !url ? NaN : native.state(url)[1];
    }
    set duration(value) {
        value = Number(value);
        if (!(value >= 0)) throw new TypeError('The duration is not valid.');
        const url = this.#open();
        if (items(this.#buffers).some((b) => b.updating)) throw fail('InvalidStateError', 'A SourceBuffer is updating.');
        native.setDuration(url, value);
    }
    #open() {
        const url = urlOf(this);
        if (this.#state !== 'open' || !url) throw fail('InvalidStateError', "The MediaSource's readyState is not 'open'.");
        return url;
    }
    addSourceBuffer(type) {
        type = String(type);
        if (!type) throw new TypeError('The type provided is empty.');
        if (!MediaSource.isTypeSupported(type)) throw fail('NotSupportedError', `The type provided ('${type}') is unsupported.`);
        const id = native.add(this.#open(), type);
        if (id < 0) throw fail('QuotaExceededError', 'This MediaSource has reached the limit of SourceBuffer objects it can handle.');
        const buffer = new SourceBuffer(key, this, id);
        change(this.#buffers, [...items(this.#buffers), buffer], 'addsourcebuffer');
        change(this.#active, [...items(this.#active), buffer], 'addsourcebuffer');
        return buffer;
    }
    removeSourceBuffer(buffer) {
        if (!items(this.#buffers).includes(buffer)) throw fail('NotFoundError', 'The SourceBuffer provided is not contained in this MediaSource.');
        const url = urlOf(this), id = detach(buffer);
        if (url) native.drop(url, id);
        for (const list of [this.#buffers, this.#active]) change(list, items(list).filter((b) => b !== buffer), 'removesourcebuffer');
    }
    endOfStream(error) {
        if (error !== undefined && error !== 'network' && error !== 'decode') throw new TypeError(`The provided value '${error}' is not a valid enum value of type EndOfStreamError.`);
        const url = this.#open();
        if (items(this.#buffers).some((b) => b.updating)) throw fail('InvalidStateError', 'A SourceBuffer is updating.');
        native.end(url, error === undefined ? 0 : error === 'network' ? 1 : 2);
        MediaSource.#poll(this);
    }
    setLiveSeekableRange(start, end) { this.#open(); live.set(this, [finite(start), finite(end)]); }
    clearLiveSeekableRange() { this.#open(); live.delete(this); }
    get [Symbol.toStringTag]() { return 'MediaSource'; }
    static #poll(source) {
        const url = urlOf(source);
        if (url) for (const b of items(source.#buffers)) poll(b, url);
        const state = states[url ? native.state(url)[0] : 0];
        if (state === source.#state) return;
        source.#state = state;
        if (state === 'closed') {
            for (const b of items(source.#buffers)) detach(b);
            for (const list of [source.#buffers, source.#active]) if (list.length) change(list, [], 'removesourcebuffer');
        }
        send(source, state === 'closed' ? 'sourceclose' : state === 'open' ? 'sourceopen' : 'sourceended');
    }
    static poll(source) { MediaSource.#poll(source); }
}
const pollSource = MediaSource.poll;
delete MediaSource.poll;
handlers(MediaSource, ['sourceopen', 'sourceended', 'sourceclose']);
const live = new WeakMap();
for (const Class of [MediaSource, SourceBuffer, SourceBufferList]) define(Class.name, Class);

native.setChanged((url) => {
    const source = sources.get(url);
    if (!source) return;
    pollSource(source);
    if (source.readyState === 'closed' && !native.known(url)) sources.delete(url);
});

const createObjectURL = URL.createObjectURL, revokeObjectURL = URL.revokeObjectURL;
URL.createObjectURL = (object) => {
    if (!(object instanceof MediaSource)) return createObjectURL(object);
    const url = 'blob:' + location.origin + '/' + crypto.randomUUID();
    native.register(url);
    sources.set(url, object);
    urls.set(object, [...(urls.get(object) || []), url]);
    return url;
};
URL.revokeObjectURL = (url) => {
    url = String(url);
    if (!sources.has(url)) return revokeObjectURL(url);
    native.revoke(url);
    // (An element that has the source open keeps it.)
    if (!native.state(url)) sources.delete(url);
};

// The ranges of an element that plays a MediaSource.
const media = HTMLMediaElement.prototype;
for (const name of ['buffered', 'seekable']) {
    const old = Object.getOwnPropertyDescriptor(media, name).get;
    Object.defineProperty(media, name, {
        get() {
            const source = sources.get(this.currentSrc);
            if (!source) return old.call(this);
            const ranges = native.ranges(this);
            if (name === 'buffered') return rangesOf(ranges);
            const duration = this.duration;
            if (!(duration > 0)) return rangesOf([]);
            if (Number.isFinite(duration)) return rangesOf([0, duration]);
            const range = live.get(source), end = ranges[ranges.length - 1];
            if (range) return rangesOf([Math.min(range[0], ranges[0] ?? range[0]), Math.max(range[1], end ?? range[1])]);
            return rangesOf(ranges.length ? [0, end] : []);
        },
        configurable: true, enumerable: true,
    });
}
})(globalThis);
