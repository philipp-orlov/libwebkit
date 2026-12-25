// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Camera and microphone (WEBKIT_WITH_MEDIA_CAPTURE): navigator.mediaDevices, MediaStream, MediaStreamTrack and srcObject.
(function (global) {
'use strict';
const native = global.__mediaStream;
delete global.__mediaStream;
const key = {};
const define = (name, value) => Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
const fail = (name, message) => new DOMException(message, name);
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
const illegal = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
const handles = new WeakMap();  // MediaStreamTrack → its native handle
const handleOf = (track) => {
    const handle = handles.get(track);
    if (!handle) throw new TypeError("The value is not of type 'MediaStreamTrack'.");
    return handle;
};

// -------------------------------------------------------------------------------------------------- tracks ---
class OverconstrainedError extends DOMException {
    #constraint;
    constructor(constraint, message = '') { super(message, 'OverconstrainedError'); this.#constraint = String(constraint); }
    get constraint() { return this.#constraint; }
}
class MediaStreamTrack extends EventTarget {
    #kind; #id; #label; #enabled = true; #ended; #muted; #constraints; #settings;
    contentHint = '';
    constructor(k, handle, kind, { id = crypto.randomUUID(), label = '', muted = false, constraints = {}, settings = {} } = {}) {
        illegal(k);
        super();
        handles.set(this, handle);
        this.#kind = kind, this.#id = id, this.#label = label, this.#muted = muted, this.#constraints = constraints, this.#settings = settings;
        this.#ended = !native.live(handle);
        native.whenEnded(handle, () => {
            if (this.#ended) return;
            this.#ended = true;
            this.dispatchEvent(new Event('ended'));
        });
    }
    get kind() { return this.#kind; }
    get id() { return this.#id; }
    get label() { return this.#label; }
    get muted() { return this.#muted; }
    get readyState() { return this.#ended ? 'ended' : 'live'; }
    get enabled() { return this.#enabled; }
    set enabled(value) { native.enable(handleOf(this), this.#enabled = Boolean(value)); }
    stop() {
        this.#ended = true;
        native.stop(handleOf(this));
    }
    clone() {
        const track = new MediaStreamTrack(key, native.clone(handleOf(this)), this.#kind,
            { label: this.#label, muted: this.#muted, constraints: this.#constraints, settings: this.#settings });
        track.#enabled = this.#enabled;
        track.contentHint = this.contentHint;
        return track;
    }
    getConstraints() { return structuredClone(this.#constraints); }
    // (The device goes on as it is.)
    applyConstraints(constraints = {}) { this.#constraints = structuredClone(constraints); return Promise.resolve(); }
    getSettings() {
        if (this.#kind === 'audio') return { ...this.#settings };
        const [width, height] = native.size(handleOf(this));
        return width ? { ...this.#settings, width, height, aspectRatio: width / height } : { ...this.#settings };
    }
    getCapabilities() {
        const { deviceId = '' } = this.#settings;
        return this.#kind === 'audio' ? { deviceId, sampleRate: { min: 48000, max: 48000 }, channelCount: { min: 1, max: 2 } }
            : { deviceId, width: { min: 1, max: 4096 }, height: { min: 1, max: 4096 }, frameRate: { min: 1, max: 60 } };
    }
    static mute(track, on) {
        if (track.#muted === on || track.#ended) return;
        track.#muted = on;
        track.dispatchEvent(new Event(on ? 'mute' : 'unmute'));
    }
}
const mute = MediaStreamTrack.mute;
delete MediaStreamTrack.mute;
handlers(MediaStreamTrack, ['ended', 'mute', 'unmute']);
class MediaStreamTrackEvent extends Event {
    #track;
    constructor(type, init) {
        super(type, init);
        if (!(init?.track instanceof MediaStreamTrack)) throw new TypeError("Failed to construct 'MediaStreamTrackEvent': required member track is undefined.");
        this.#track = init.track;
    }
    get track() { return this.#track; }
}

// ------------------------------------------------------------------------------------------------- streams ---
const elements = new WeakMap();  // MediaStream → the elements that play it (WeakRef)
class MediaStream extends EventTarget {
    #id = crypto.randomUUID(); #tracks = [];
    constructor(from) {
        super();
        if (from instanceof MediaStream) this.#tracks = [...from.#tracks];
        else if (from !== undefined) for (const track of from) { handleOf(track); if (!this.#tracks.includes(track)) this.#tracks.push(track); }
    }
    get id() { return this.#id; }
    get active() { return this.#tracks.some((track) => track.readyState === 'live'); }
    getTracks() { return [...this.#tracks]; }
    getAudioTracks() { return this.#tracks.filter((track) => track.kind === 'audio'); }
    getVideoTracks() { return this.#tracks.filter((track) => track.kind === 'video'); }
    getTrackById(id) { return this.#tracks.find((track) => track.id === id) ?? null; }
    addTrack(track) {
        handleOf(track);
        if (this.#tracks.includes(track)) return;
        this.#tracks.push(track);
        update(this);
    }
    removeTrack(track) {
        handleOf(track);
        const at = this.#tracks.indexOf(track);
        if (at < 0) return;
        this.#tracks.splice(at, 1);
        update(this);
    }
    clone() { return new MediaStream(this.#tracks.map((track) => track.clone())); }
    static named(id, tracks) {
        const stream = new MediaStream(tracks);
        stream.#id = id;
        return stream;
    }
}
const named = MediaStream.named;
delete MediaStream.named;
handlers(MediaStream, ['addtrack', 'removetrack', 'active', 'inactive']);
const update = (stream) => {
    for (const ref of elements.get(stream) ?? []) {
        const element = ref.deref();
        if (!element || sources.get(element) !== stream) { elements.get(stream).delete(ref); continue; }
        const paused = element.paused;
        native.attach(element, stream.getTracks().map(handleOf));
        if (!paused) element.play().catch(() => {});
    }
};
const sources = new WeakMap();
Object.defineProperty(HTMLMediaElement.prototype, 'srcObject', {
    get() { return sources.get(this) ?? null; },
    set(stream) {
        if (stream !== null && stream !== undefined && !(stream instanceof MediaStream)) throw new TypeError("The value is not of type 'MediaStream'.");
        if (!stream && !sources.has(this)) return;
        if (stream) {
            sources.set(this, stream);
            if (!elements.has(stream)) elements.set(stream, new Set());
            elements.get(stream).add(new WeakRef(this));
        } else {
            sources.delete(this);
        }
        native.attach(this, stream ? stream.getTracks().map(handleOf) : null);
    },
    configurable: true, enumerable: true,
});

// ------------------------------------------------------------------------------------------------- devices ---
class MediaDeviceInfo {
    #data;
    constructor(k, data) { illegal(k); this.#data = data; }
    get kind() { return this.#data.kind; }
    get deviceId() { return this.#data.deviceId; }
    get label() { return this.#data.label; }
    get groupId() { return ''; }
    toJSON() { return { ...this.#data, groupId: '' }; }
}
class InputDeviceInfo extends MediaDeviceInfo {
    getCapabilities() { return { deviceId: this.deviceId }; }
}
const list = () => new Promise((resolve) => native.devices((flat) => {
    const out = [];
    for (let i = 0; i < flat.length; i += 3) out.push({ kind: flat[i] ? 'videoinput' : 'audioinput', deviceId: flat[i + 1], label: flat[i + 2] });
    resolve(out);
}));
/// { exact, wish } of a constraint: a value, a list, or { exact, ideal, min, max }.
const wishOf = (c) => {
    if (c === null || c === undefined) return {};
    if (typeof c !== 'object' || Array.isArray(c)) return { wish: c };
    const { exact, ideal, min, max } = c;
    return { exact, wish: exact ?? ideal ?? min ?? max, min, max };
};
const first = (value) => (Array.isArray(value) ? value[0] : value);
class MediaDevices extends EventTarget {
    constructor(k) { illegal(k); super(); }
    async enumerateDevices() { return (await list()).map((d) => new InputDeviceInfo(key, d)); }
    getSupportedConstraints() { return { deviceId: true, width: true, height: true, frameRate: true }; }
    async getUserMedia(constraints) {
        const asked = {};
        for (const kind of ['audio', 'video']) {
            const c = constraints?.[kind];
            if (c) asked[kind] = typeof c === 'object' ? c : {};
        }
        const { audio, video } = asked;
        if (!audio && !video) throw new TypeError("Failed to execute 'getUserMedia' on 'MediaDevices': At least one of audio and video must be requested");
        if (!native.allowed(Boolean(video), Boolean(audio))) throw fail('NotAllowedError', 'Permission denied');
        const devices = { audio: wishOf(audio?.deviceId), video: wishOf(video?.deviceId) };
        const width = wishOf(video?.width), height = wishOf(video?.height), rate = wishOf(video?.frameRate);
        const known = await list();
        for (const kind of ['audio', 'video']) {
            const { exact } = devices[kind], ids = known.filter((d) => d.kind === kind + 'input').map((d) => d.deviceId);
            // (The ids are empty until the user has said yes one time.)
            if (exact !== undefined && ids.length && ids[0] && ![exact].flat().some((id) => ids.includes(id))) throw new OverconstrainedError('deviceId');
        }
        // (A wish for one side only: the other side for a picture of 4:3.)
        const w = Number(width.wish ?? (height.wish ? height.wish * 4 / 3 : 640)), h = Number(height.wish ?? (width.wish ? width.wish * 3 / 4 : 480));
        const [error, ...parts] = await new Promise((resolve) => native.open(Boolean(audio), Boolean(video), String(first(devices.audio.wish) ?? ''),
            String(first(devices.video.wish) ?? ''), w, h, Number(rate.wish ?? 30), (...result) => resolve(result)));
        if (error) throw fail(error, { NotAllowedError: 'Permission denied', NotFoundError: 'Requested device not found' }[error] ?? 'Could not start the source');
        const tracks = [];
        for (const [i, kind] of [[0, 'audio'], [3, 'video']]) {
            if (!parts[i]) continue;
            const settings = kind === 'audio' ? { deviceId: parts[i + 1], sampleRate: 48000, channelCount: 1, echoCancellation: true }
                : { deviceId: parts[i + 1], frameRate: Number(rate.wish ?? 30) };
            tracks.push(new MediaStreamTrack(key, parts[i], kind, { label: parts[i + 2], constraints: asked[kind], settings }));
        }
        captured = true;
        return new MediaStream(tracks);
    }
}
let captured = false;
handlers(MediaDevices, ['devicechange']);
if (isSecureContext) Object.defineProperty(navigator, 'mediaDevices', { value: new MediaDevices(key), configurable: true, enumerable: true });

for (const Class of [MediaStream, MediaStreamTrack, MediaStreamTrackEvent, MediaDevices, MediaDeviceInfo, InputDeviceInfo, OverconstrainedError]) {
    Object.defineProperty(Class.prototype, Symbol.toStringTag, { value: Class.name, configurable: true });
    define(Class.name, Class);
}
native.setTools({
    handleOf, mute, streamWith: named, captured: () => captured,
    track: (handle, kind, options) => new MediaStreamTrack(key, handle, kind, options),
});
})(globalThis);
