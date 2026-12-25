// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// navigator.geolocation (WEBKIT_WITH_GEOLOCATION). The natives are in bindings_services.cpp.
(function (global) {
'use strict';
const native = global.__geolocation;
delete global.__geolocation;
const key = {};
const guard = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
const publish = (C) => {
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: C.name, configurable: true });
    Object.defineProperty(global, C.name, { value: C, writable: true, configurable: true });
};
// A class with these read-only properties of a plain object.
const record = (name, names) => {
    const C = { [name]: class { #v; constructor(k, v) { guard(k); this.#v = v; } static read(o, n) { return o.#v[n]; } toJSON() { return { ...this.#v }; } } }[name];
    const read = C.read;
    delete C.read;
    for (const n of names)
        Object.defineProperty(C.prototype, n, { get() { return read(this, n); }, enumerable: true, configurable: true });
    publish(C);
    return C;
};
const Coordinates = record('GeolocationCoordinates', ['latitude', 'longitude', 'accuracy', 'altitude', 'altitudeAccuracy', 'heading', 'speed']);
const Position = record('GeolocationPosition', ['coords', 'timestamp']);
class GeolocationPositionError {
    #code; #message;
    constructor(k, code, message) { guard(k); this.#code = code; this.#message = message; }
    get code() { return this.#code; }
    get message() { return this.#message; }
}
for (const [name, value] of [['PERMISSION_DENIED', 1], ['POSITION_UNAVAILABLE', 2], ['TIMEOUT', 3]])
    for (const o of [GeolocationPositionError, GeolocationPositionError.prototype]) Object.defineProperty(o, name, { value, enumerable: true });
publish(GeolocationPositionError);
const messages = { 1: 'User denied Geolocation', 2: 'The position is not available.', 3: 'Timeout expired' };

let last = null;  // the last position, for maximumAge
const watches = new Map();
let count = 0;
// Tells `success` each position (`once`: the first one) and `failure` each error, until end().
const follow = (success, failure, options, once, id) => {
    const limit = options?.timeout === undefined ? Infinity : Math.max(0, Number(options.timeout) || 0);
    const age = Math.max(0, Number(options?.maximumAge ?? 0) || 0);
    let timer = 0, over = false, call = 0;
    const end = () => {
        over = true;
        clearTimeout(timer);
        if (call) native.stop(call);
        if (id) watches.delete(id);
    };
    const fail = (code, message = messages[code]) => {
        if (once || code === 1) end();
        failure?.(new GeolocationPositionError(key, code, message));
    };
    const give = (position) => {
        clearTimeout(timer);
        if (once) end();
        success(position);
    };
    if (!isSecureContext || !native.allowed()) {
        const why = isSecureContext ? 'Geolocation has been disabled in this document by permissions policy.' : 'Only secure origins are allowed.';
        setTimeout(() => { if (!over) fail(1, why); }, 0);
        return end;
    }
    if (last && Date.now() - last.timestamp <= age) {
        setTimeout(() => { if (!over) give(last); }, 0);
        if (once) return end;
    }
    call = native.watch(!!options?.enableHighAccuracy, (kind, ...v) => {
        if (over) return;
        // (The time for a position starts when the user said yes.)
        if (kind === 'allowed') { if (limit !== Infinity) timer = setTimeout(() => fail(3), limit); return; }
        if (kind) { clearTimeout(timer); fail(kind === 'denied' ? 1 : 2); return; }
        const [latitude, longitude, accuracy, altitude, altitudeAccuracy, heading, speed, timestamp] = v.map((n) => (Number.isNaN(n) ? null : n));
        last = new Position(key, { coords: new Coordinates(key, { latitude, longitude, accuracy, altitude, altitudeAccuracy, heading, speed }), timestamp });
        give(last);
    });
    return end;
};
const functionsOf = (what, success, failure) => {
    if (typeof success !== 'function') throw new TypeError(`Failed to execute '${what}' on 'Geolocation': parameter 1 is not of type 'Function'.`);
    if (failure !== undefined && failure !== null && typeof failure !== 'function') throw new TypeError(`Failed to execute '${what}' on 'Geolocation': parameter 2 is not of type 'Function'.`);
};
class Geolocation {
    constructor(k) { guard(k); }
    getCurrentPosition(success, failure, options) {
        functionsOf('getCurrentPosition', success, failure);
        follow(success, failure, options, true, 0);
    }
    watchPosition(success, failure, options) {
        functionsOf('watchPosition', success, failure);
        const id = ++count;
        watches.set(id, follow(success, failure, options, false, id));
        return id;
    }
    clearWatch(id) { watches.get(id)?.(); }
}
publish(Geolocation);
Object.defineProperty(Object.getPrototypeOf(navigator), 'geolocation', { value: new Geolocation(key), configurable: true, enumerable: true });
})(globalThis);
