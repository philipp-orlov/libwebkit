// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Web Audio (WEBKIT_WITH_WEB_AUDIO): the interfaces. The sound itself is in audio/graph.cpp; this script has a handle for
// each context, node and buffer there. Not here: AudioWorklet (libraries use a ScriptProcessorNode without it).
(function (global) {
'use strict';
const native = global.__webAudio;
delete global.__webAudio;
const key = {};
const define = (name, value) => Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
const fail = (name, message) => new DOMException(message, name);
const finite = (value) => {
    value = Number(value);
    if (!Number.isFinite(value)) throw new TypeError('The provided value is non-finite.');
    return value;
};
const time = (value, name) => {
    value = finite(value);
    if (value < 0) throw new RangeError(`The ${name} (${value}) must not be negative.`);
    return value;
};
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
/// What this script knows of an object: { context, handle... }.
const inner = new WeakMap();
const of = (object) => {
    const data = inner.get(object);
    if (!data) throw new TypeError('Illegal invocation');
    return data;
};
const illegal = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
const contexts = new Map();  // number → the context; the ones that run or render
const kinds = ['Destination', 'Gain', 'Delay', 'Buffer', 'Oscillator', 'Constant', 'Biquad', 'Iir', 'StereoPanner', 'Panner',
    'Compressor', 'Analyser', 'Shaper', 'Convolver', 'Splitter', 'Merger', 'Script', 'Listener', 'Stream', 'Tap'];
const streams = native.streams;  // of media_stream.js (WEBKIT_WITH_MEDIA_CAPTURE)
const kindOf = (name) => kinds.indexOf(name);
const modes = ['max', 'clamped-max', 'explicit'];

// ------------------------------------------------------------------------------------------------- buffers ---
class AudioBuffer {
    constructor(options, handle) {
        if (handle === undefined) {
            if (options === null || typeof options !== 'object') throw new TypeError("Failed to construct 'AudioBuffer': the options are not an object.");
            const channels = options.numberOfChannels === undefined ? 1 : options.numberOfChannels >>> 0;
            handle = make(channels, options.length >>> 0, finite(options.sampleRate));
        }
        inner.set(this, { handle, channels: [], info: native.bufferInfo(handle) });
    }
    get numberOfChannels() { return of(this).info[0]; }
    get length() { return of(this).info[1]; }
    get sampleRate() { return of(this).info[2]; }
    get duration() { return this.length / this.sampleRate; }
    getChannelData(channel) {
        const b = of(this);
        channel >>>= 0;
        if (channel >= b.info[0]) throw fail('IndexSizeError', `The channel index (${channel}) is not in the buffer.`);
        return b.channels[channel] ??= new Float32Array(native.bufferRead(b.handle, channel));
    }
    copyFromChannel(to, channel, start = 0) {
        const from = this.getChannelData(channel).subarray(start >>> 0);
        to.set(from.length > to.length ? from.subarray(0, to.length) : from);
    }
    copyToChannel(from, channel, start = 0) {
        const to = this.getChannelData(channel).subarray(start >>> 0);
        to.set(from.length > to.length ? from.subarray(0, to.length) : from);
    }
}
const make = (channels, length, rate) => {
    if (channels < 1 || channels > 32 || length < 1 || !(rate >= 3000 && rate <= 768000))
        throw fail('NotSupportedError', `A buffer with ${channels} channels, ${length} frames and the rate ${rate} is not supported.`);
    return native.buffer(channels, length, rate);
};
/// The handle of a buffer, with what the script wrote into it.
const samples = (buffer) => {
    const b = of(buffer);
    if (b.channels.length) native.bufferWrite(b.handle, b.info.slice(0, 1).concat(Array.from({ length: b.info[0] }, (_, i) => b.channels[i] ?? null)));
    return b.handle;
};
const bufferOrNull = (value) => {
    if (value !== null && !(value instanceof AudioBuffer)) throw new TypeError("The provided value is not of type 'AudioBuffer'.");
    return value;
};

// -------------------------------------------------------------------------------------------------- params ---
class AudioParam {
    constructor(k, node, index, range) {
        illegal(k);
        inner.set(this, { node, index, range, rate: range[3] ? 'a-rate' : 'k-rate', fixed: range[4] });
    }
    get value() { const p = of(this); return native.param(p.node, p.index); }
    set value(value) { const p = of(this); native.setParam(p.node, p.index, finite(value)); }
    get defaultValue() { return of(this).range[0]; }
    get minValue() { return of(this).range[1]; }
    get maxValue() { return of(this).range[2]; }
    get automationRate() { return of(this).rate; }
    set automationRate(value) {
        const p = of(this);
        if (value !== 'a-rate' && value !== 'k-rate') return;
        if (p.fixed && value !== p.rate) throw fail('InvalidStateError', 'The automation rate of this AudioParam cannot change.');
        p.rate = value;
        native.paramRate(p.node, p.index, value === 'a-rate');
    }
    #event(kind, value, when, constant = 0, curve) {
        const p = of(this);
        native.paramEvent(p.node, p.index, kind, value, when, constant, curve);
        return this;
    }
    setValueAtTime(value, when) { return this.#event(0, finite(value), time(when, 'start time')); }
    linearRampToValueAtTime(value, when) { return this.#event(1, finite(value), time(when, 'end time')); }
    exponentialRampToValueAtTime(value, when) {
        value = finite(value);
        if (Math.fround(value) === 0) throw new RangeError('The float target value provided (0) should not be in the range (-1.40130e-45, 1.40130e-45).');
        return this.#event(2, value, time(when, 'end time'));
    }
    setTargetAtTime(value, when, constant) { return this.#event(3, finite(value), time(when, 'start time'), time(constant, 'time constant')); }
    setValueCurveAtTime(values, when, duration) {
        const curve = Float32Array.from(values, finite);
        if (curve.length < 2) throw fail('InvalidStateError', 'The curve needs at least 2 values.');
        when = time(when, 'start time');
        duration = finite(duration);
        if (duration <= 0) throw new RangeError('The duration must be positive.');
        return this.#event(4, 0, when, duration, curve);
    }
    cancelScheduledValues(when) { const p = of(this); native.paramCancel(p.node, p.index, time(when, 'cancel time'), false); return this; }
    cancelAndHoldAtTime(when) { const p = of(this); native.paramCancel(p.node, p.index, time(when, 'cancel time'), true); return this; }
}

// --------------------------------------------------------------------------------------------------- nodes ---
class AudioNode extends EventTarget {
    constructor(k, context, kind, inputs = 1, outputs = 1, count = 2, mode = 'max', interpretation = 'speakers') {
        illegal(k);
        super();
        if (!(context instanceof BaseAudioContext)) throw new TypeError("parameter 1 is not of type 'BaseAudioContext'.");
        const c = of(context), handle = kind === 'Destination' ? native.destination(c.handle) : native.node(c.handle, kindOf(kind), inputs, outputs);
        inner.set(this, { context, handle, inputs, outputs, count, mode, interpretation, kind });
        if (kind !== 'Destination') native.setChannels(handle, count, modes.indexOf(mode), interpretation === 'speakers');
    }
    get context() { return of(this).context; }
    get numberOfInputs() { return of(this).inputs; }
    get numberOfOutputs() { return of(this).outputs; }
    get channelCount() { return of(this).count; }
    set channelCount(value) { channels(this, { count: value >>> 0 }); }
    get channelCountMode() { return of(this).mode; }
    set channelCountMode(value) { if (modes.includes(value)) channels(this, { mode: value }); }
    get channelInterpretation() { return of(this).interpretation; }
    set channelInterpretation(value) { if (value === 'speakers' || value === 'discrete') channels(this, { interpretation: value }); }
    connect(to, output = 0, input = 0) {
        const from = of(this);
        output >>>= 0;
        input >>>= 0;
        if (output >= from.outputs) throw fail('IndexSizeError', `The output index (${output}) is not in the node.`);
        if (to instanceof AudioParam) {
            const p = of(to);
            if (!native.connectParam(from.handle, output, p.node, p.index)) throw fail('InvalidAccessError', 'The AudioParam belongs to another audio context.');
            return;
        }
        if (!(to instanceof AudioNode)) throw new TypeError("Failed to execute 'connect' on 'AudioNode': Overload resolution failed.");
        const target = of(to);
        if (target.context !== from.context) throw fail('InvalidAccessError', 'cannot connect to an AudioNode belonging to a different audio context.');
        if (input >= target.inputs) throw fail('IndexSizeError', `The input index (${input}) is not in the node.`);
        native.connect(from.handle, output, target.handle, input);
        return to;
    }
    disconnect(to, output, input) {
        const from = of(this);
        let found;
        if (to === undefined) {
            native.disconnect(from.handle, -1, null, -1, -1);
            return;
        }
        if (to instanceof AudioParam) found = native.disconnect(from.handle, output === undefined ? -1 : output >>> 0, of(to).node, -1, of(to).index);
        else if (to instanceof AudioNode) found = native.disconnect(from.handle, output === undefined ? -1 : output >>> 0, of(to).handle, input === undefined ? -1 : input >>> 0, -1);
        else {
            if (to >>> 0 >= from.outputs) throw fail('IndexSizeError', `The output index (${to}) is not in the node.`);
            native.disconnect(from.handle, to >>> 0, null, -1, -1);
            return;
        }
        if (!found) throw fail('InvalidAccessError', 'the given destination is not connected.');
    }
}
/// Kinds with a fixed or a limited count of channels.
const limits = {
    Compressor: { most: 2, modes: ['clamped-max', 'explicit'] }, Panner: { most: 2, modes: ['clamped-max', 'explicit'] },
    StereoPanner: { most: 2, modes: ['clamped-max', 'explicit'] }, Convolver: { most: 2, modes: ['clamped-max', 'explicit'] },
    Merger: { most: 1, least: 1, modes: ['explicit'], error: 'InvalidStateError' },
};
const channels = (node, change) => {
    const n = of(node), limit = limits[n.kind];
    if (change.count !== undefined) {
        const most = n.kind === 'Destination' ? n.most : limit?.most ?? 32;
        if (change.count < 1 || change.count > most || (n.kind === 'Splitter' && change.count !== n.outputs))
            throw fail(n.kind === 'Destination' && change.count > most ? 'IndexSizeError' : limit?.error ?? (n.kind === 'Splitter' ? 'InvalidStateError' : 'NotSupportedError'), `The channel count (${change.count}) is not supported.`);
    }
    if (change.mode && limit && !limit.modes.includes(change.mode)) throw fail(limit.error ?? 'NotSupportedError', `The channel count mode '${change.mode}' is not supported.`);
    if (n.kind === 'Splitter' && ((change.mode && change.mode !== 'explicit') || (change.interpretation && change.interpretation !== 'discrete')))
        throw fail('InvalidStateError', 'The channels of this node cannot change.');
    Object.assign(n, change);
    native.setChannels(n.handle, n.count, modes.indexOf(n.mode), n.interpretation === 'speakers');
};
const common = (node, options) => {
    if (options.channelCount !== undefined) node.channelCount = options.channelCount;
    if (options.channelCountMode !== undefined) node.channelCountMode = options.channelCountMode;
    if (options.channelInterpretation !== undefined) node.channelInterpretation = options.channelInterpretation;
};
/// The AudioParams of a node as attributes: names in the order of the graph. `ranges`: [default, low, high, a-rate, fixed].
const params = (Class, names) => {
    names.forEach((name, i) => Object.defineProperty(Class.prototype, name, {
        get() {
            const n = of(this);
            return (n.params ??= [])[i] ??= new AudioParam(key, n.handle, i, native.paramRange(n.handle, i));
        },
        configurable: true, enumerable: true,
    }));
};
const start = (node, options, names) => {
    if (options === null || typeof options !== 'object') throw new TypeError('The options are not an object.');
    for (const name of names) if (options[name] !== undefined) node[name].value = options[name];
};
/// Attributes that are a number of the node in the graph.
const numbers = (Class, names, check) => names.forEach((name, i) => Object.defineProperty(Class.prototype, name, {
    get() { return native.get(of(this).handle, i); },
    set(value) {
        value = finite(value);
        check?.(this, name, value);
        native.set(of(this).handle, i, value);
    },
    configurable: true, enumerable: true,
}));
/// An attribute with one of `values`, which is the number `at` of the node.
const choice = (Class, name, at, values, check) => Object.defineProperty(Class.prototype, name, {
    get() { return values[native.get(of(this).handle, at)]; },
    set(value) {
        check?.(value);
        const i = values.indexOf(String(value));
        if (i >= 0) native.set(of(this).handle, at, i);
    },
    configurable: true, enumerable: true,
});

class AudioDestinationNode extends AudioNode {
    constructor(k, context, count, most) {
        super(k, context, 'Destination', 1, 0, count, 'explicit');
        of(this).most = most;
    }
    get maxChannelCount() { return of(this).most; }
}
class AudioListener {
    constructor(k, handle) { illegal(k); inner.set(this, { handle }); }
    setPosition(x, y, z) { this.positionX.value = x; this.positionY.value = y; this.positionZ.value = z; }
    setOrientation(x, y, z, a, b, c) {
        this.forwardX.value = x; this.forwardY.value = y; this.forwardZ.value = z;
        this.upX.value = a; this.upY.value = b; this.upZ.value = c;
    }
}
params(AudioListener, ['positionX', 'positionY', 'positionZ', 'forwardX', 'forwardY', 'forwardZ', 'upX', 'upY', 'upZ']);

class GainNode extends AudioNode {
    constructor(context, options = {}) { super(key, context, 'Gain'); start(this, options, ['gain']); common(this, options); }
}
params(GainNode, ['gain']);
class DelayNode extends AudioNode {
    constructor(context, options = {}) {
        super(key, context, 'Delay');
        const longest = options.maxDelayTime === undefined ? 1 : finite(options.maxDelayTime);
        if (!(longest > 0 && longest < 180)) throw fail('NotSupportedError', `The max delay time (${longest}) must be between 0 and 180.`);
        native.set(of(this).handle, 0, longest);
        start(this, options, ['delayTime']);
        common(this, options);
    }
}
params(DelayNode, ['delayTime']);

class AudioScheduledSourceNode extends AudioNode {
    start(when = 0) { begin(this, time(when, 'start time')); }
    stop(when = 0) {
        when = time(when, 'stop time');
        if (!of(this).started) throw fail('InvalidStateError', 'cannot call stop without calling start first.');
        native.stop(of(this).handle, when);
    }
}
handlers(AudioScheduledSourceNode, ['ended']);
const begin = (node, when, offset = 0, duration = -1) => {
    const n = of(node);
    if (n.started) throw fail('InvalidStateError', 'cannot call start more than once.');
    n.started = true;
    // (It has no other owner until it ends.)
    of(n.context).playing.set(native.start(n.handle, when, offset, duration), node);
    contexts.set(of(n.context).id, n.context);
    n.context instanceof AudioContext && wake(n.context);
};
class OscillatorNode extends AudioScheduledSourceNode {
    #type = 'sine';
    constructor(context, options = {}) {
        super(key, context, 'Oscillator', 0);
        start(this, options, ['frequency', 'detune']);
        common(this, options);
        if (options.periodicWave) this.setPeriodicWave(options.periodicWave);
        else if (options.type === 'custom') throw fail('InvalidStateError', 'A PeriodicWave must be specified if the type is set to "custom".');
        else if (options.type !== undefined) this.type = options.type;
    }
    get type() { return this.#type; }
    set type(value) {
        const i = ['sine', 'square', 'sawtooth', 'triangle'].indexOf(String(value));
        if (value === 'custom') throw fail('InvalidStateError', "'type' cannot be set directly to 'custom'. Use setPeriodicWave() to create a custom Oscillator type.");
        if (i < 0) return;
        this.#type = value;
        native.wave(of(this).handle, i);
    }
    setPeriodicWave(wave) {
        const w = of(wave);
        native.wave(of(this).handle, w.real, w.imag, w.normalize);
        this.#type = 'custom';
    }
}
params(OscillatorNode, ['frequency', 'detune']);
class PeriodicWave {
    constructor(context, options = {}) {
        if (!(context instanceof BaseAudioContext)) throw new TypeError("parameter 1 is not of type 'BaseAudioContext'.");
        const count = options.real?.length ?? options.imag?.length ?? 2;
        const list = (values, standard) => values ? Float32Array.from(values, finite) : Float32Array.from({ length: count }, standard);
        const real = list(options.real, () => 0), imag = list(options.imag, (_, i) => !options.real && i === 1 ? 1 : 0);
        if (real.length !== imag.length || real.length < 2) throw fail('IndexSizeError', 'The lists need the same length, at least 2.');
        inner.set(this, { real, imag, normalize: !options.disableNormalization });
    }
}
class ConstantSourceNode extends AudioScheduledSourceNode {
    constructor(context, options = {}) { super(key, context, 'Constant', 0); start(this, options, ['offset']); common(this, options); }
}
params(ConstantSourceNode, ['offset']);
class AudioBufferSourceNode extends AudioScheduledSourceNode {
    #buffer = null;
    constructor(context, options = {}) {
        super(key, context, 'Buffer', 0);
        if (options.buffer) this.buffer = options.buffer;
        for (const name of ['loop', 'loopStart', 'loopEnd']) if (options[name] !== undefined) this[name] = options[name];
        start(this, options, ['playbackRate', 'detune']);
        common(this, options);
    }
    get buffer() { return this.#buffer; }
    set buffer(value) {
        bufferOrNull(value);
        if (value && this.#buffer) throw fail('InvalidStateError', 'Cannot set buffer to non-null after it has been already been set to a non-null buffer');
        this.#buffer = value;
        native.setBuffer(of(this).handle, value && samples(value), false);
    }
    get loop() { return native.get(of(this).handle, 0) !== 0; }
    set loop(value) { native.set(of(this).handle, 0, value ? 1 : 0); }
    start(when = 0, offset = 0, duration) {
        when = time(when, 'start time');
        offset = time(offset, 'offset');
        duration = duration === undefined ? -1 : time(duration, 'duration');
        // (What the script wrote after it set the buffer.)
        if (this.#buffer && of(this.#buffer).channels.length) native.setBuffer(of(this).handle, samples(this.#buffer), false);
        begin(this, when, offset, duration);
    }
}
params(AudioBufferSourceNode, ['playbackRate', 'detune']);
for (const [i, name] of ['loopStart', 'loopEnd'].entries())
    Object.defineProperty(AudioBufferSourceNode.prototype, name, {
        get() { return native.get(of(this).handle, i + 1); },
        set(value) { native.set(of(this).handle, i + 1, finite(value)); },
        configurable: true, enumerable: true,
    });

const floats = (value) => { if (!(value instanceof Float32Array)) throw new TypeError("The value is not of type 'Float32Array'."); return value; };
class BiquadFilterNode extends AudioNode {
    constructor(context, options = {}) {
        super(key, context, 'Biquad');
        if (options.type !== undefined) this.type = options.type;
        start(this, options, ['frequency', 'detune', 'Q', 'gain']);
        common(this, options);
    }
    getFrequencyResponse(hertz, magnitude, phase) {
        if (floats(hertz).length !== floats(magnitude).length || hertz.length !== floats(phase).length) throw fail('InvalidAccessError', 'The lists need the same length.');
        native.response(of(this).handle, hertz, magnitude, phase);
    }
}
params(BiquadFilterNode, ['frequency', 'detune', 'Q', 'gain']);
choice(BiquadFilterNode, 'type', 0, ['lowpass', 'highpass', 'bandpass', 'lowshelf', 'highshelf', 'peaking', 'notch', 'allpass']);
class IIRFilterNode extends AudioNode {
    #forward; #back;
    constructor(context, options) {
        super(key, context, 'Iir');
        const forward = Array.from(options.feedforward, finite), back = Array.from(options.feedback, finite);
        for (const list of [forward, back]) if (list.length < 1 || list.length > 20) throw fail('NotSupportedError', 'The filter needs 1 to 20 coefficients.');
        if (back[0] === 0 || forward.every((v) => v === 0)) throw fail('InvalidStateError', 'The coefficients are not valid.');
        this.#forward = forward.map((v) => v / back[0]);
        this.#back = back.map((v) => v / back[0]);
        native.iir(of(this).handle, new Float64Array(this.#forward), new Float64Array(this.#back));
        common(this, options);
    }
    getFrequencyResponse(hertz, magnitude, phase) {
        if (floats(hertz).length !== floats(magnitude).length || hertz.length !== floats(phase).length) throw fail('InvalidAccessError', 'The lists need the same length.');
        const rate = this.context.sampleRate, sum = (list, w) => list.reduce(([x, y], v, k) => [x + v * Math.cos(k * w), y - v * Math.sin(k * w)], [0, 0]);
        hertz.forEach((f, i) => {
            const w = 2 * Math.PI * f / rate, [a, b] = sum(this.#forward, w), [c, d] = sum(this.#back, w), n = c * c + d * d;
            const good = f >= 0 && f <= rate / 2;
            magnitude[i] = good ? Math.sqrt((a * a + b * b) / n) : NaN;
            phase[i] = good ? Math.atan2(b * c - a * d, a * c + b * d) : NaN;
        });
    }
}
class StereoPannerNode extends AudioNode {
    constructor(context, options = {}) { super(key, context, 'StereoPanner', 1, 1, 2, 'clamped-max'); start(this, options, ['pan']); common(this, options); }
}
params(StereoPannerNode, ['pan']);
class PannerNode extends AudioNode {
    #model = 'equalpower';
    constructor(context, options = {}) {
        super(key, context, 'Panner', 1, 1, 2, 'clamped-max');
        for (const name of ['panningModel', 'distanceModel', 'refDistance', 'maxDistance', 'rolloffFactor', 'coneInnerAngle', 'coneOuterAngle', 'coneOuterGain'])
            if (options[name] !== undefined) this[name] = options[name];
        start(this, options, ['positionX', 'positionY', 'positionZ', 'orientationX', 'orientationY', 'orientationZ']);
        common(this, options);
    }
    // (HRTF sounds as equalpower.)
    get panningModel() { return this.#model; }
    set panningModel(value) { if (value === 'equalpower' || value === 'HRTF') this.#model = value; }
    setPosition(x, y, z) { this.positionX.value = x; this.positionY.value = y; this.positionZ.value = z; }
    setOrientation(x, y, z) { this.orientationX.value = x; this.orientationY.value = y; this.orientationZ.value = z; }
}
params(PannerNode, ['positionX', 'positionY', 'positionZ', 'orientationX', 'orientationY', 'orientationZ']);
numbers(PannerNode, ['refDistance', 'maxDistance', 'rolloffFactor', 'coneInnerAngle', 'coneOuterAngle', 'coneOuterGain'], (node, name, value) => {
    if ((name === 'refDistance' || name === 'rolloffFactor') && value < 0) throw new RangeError(`The ${name} must not be negative.`);
    if (name === 'maxDistance' && value <= 0) throw new RangeError('The maxDistance must be positive.');
    if (name === 'coneOuterGain' && !(value >= 0 && value <= 1)) throw fail('InvalidStateError', 'The coneOuterGain must be from 0 to 1.');
});
choice(PannerNode, 'distanceModel', 6, ['linear', 'inverse', 'exponential']);
class DynamicsCompressorNode extends AudioNode {
    constructor(context, options = {}) {
        super(key, context, 'Compressor', 1, 1, 2, 'clamped-max');
        start(this, options, ['threshold', 'knee', 'ratio', 'attack', 'release']);
        common(this, options);
    }
    get reduction() { return native.get(of(this).handle, 0); }
}
params(DynamicsCompressorNode, ['threshold', 'knee', 'ratio', 'attack', 'release']);
class AnalyserNode extends AudioNode {
    constructor(context, options = {}) {
        super(key, context, 'Analyser');
        if (options.maxDecibels !== undefined || options.minDecibels !== undefined) {
            const low = finite(options.minDecibels ?? -100), high = finite(options.maxDecibels ?? -30);
            if (low >= high) throw fail('IndexSizeError', 'minDecibels must be less than maxDecibels.');
            native.set(of(this).handle, 1, low);
            native.set(of(this).handle, 2, high);
        }
        if (options.fftSize !== undefined) this.fftSize = options.fftSize;
        if (options.smoothingTimeConstant !== undefined) this.smoothingTimeConstant = options.smoothingTimeConstant;
        common(this, options);
    }
    get frequencyBinCount() { return this.fftSize / 2; }
    getFloatTimeDomainData(to) { native.analyse(of(this).handle, 0, floats(to)); }
    getByteTimeDomainData(to) { native.analyse(of(this).handle, 1, to); }
    getFloatFrequencyData(to) { native.analyse(of(this).handle, 2, floats(to)); }
    getByteFrequencyData(to) { native.analyse(of(this).handle, 3, to); }
}
numbers(AnalyserNode, ['fftSize', 'minDecibels', 'maxDecibels', 'smoothingTimeConstant'], (node, name, value) => {
    const bad = name === 'fftSize' ? !(value >= 32 && value <= 32768 && Number.isInteger(Math.log2(value)))
        : name === 'minDecibels' ? value >= node.maxDecibels : name === 'maxDecibels' ? value <= node.minDecibels : !(value >= 0 && value <= 1);
    if (bad) throw fail('IndexSizeError', `The value ${value} of ${name} is not valid.`);
});
class WaveShaperNode extends AudioNode {
    #curve = null; #oversample = 'none';
    constructor(context, options = {}) {
        super(key, context, 'Shaper');
        if (options.curve) this.curve = Float32Array.from(options.curve);
        if (options.oversample !== undefined) this.oversample = options.oversample;
        common(this, options);
    }
    get curve() { return this.#curve; }
    set curve(value) {
        if (value !== null && floats(value).length < 2) throw fail('InvalidStateError', 'The curve needs at least 2 values.');
        this.#curve = value && value.slice();
        native.curve(of(this).handle, this.#curve ?? new Float32Array(0));
    }
    // (The value stays, but the shape is without it.)
    get oversample() { return this.#oversample; }
    set oversample(value) { if (['none', '2x', '4x'].includes(value)) this.#oversample = value; }
}
class ConvolverNode extends AudioNode {
    #buffer = null; #normalize = true;
    constructor(context, options = {}) {
        super(key, context, 'Convolver', 1, 1, 2, 'clamped-max');
        this.#normalize = !options.disableNormalization;
        if (options.buffer) this.buffer = options.buffer;
        common(this, options);
    }
    get normalize() { return this.#normalize; }
    set normalize(value) { this.#normalize = !!value; }
    get buffer() { return this.#buffer; }
    set buffer(value) {
        if (bufferOrNull(value) && (![1, 2, 4].includes(value.numberOfChannels) || value.sampleRate !== this.context.sampleRate))
            throw fail('NotSupportedError', 'The buffer needs 1, 2 or 4 channels and the sample rate of the context.');
        this.#buffer = value;
        native.setBuffer(of(this).handle, value && samples(value), this.#normalize);
    }
}
const outputs = (value, name) => {
    value = value === undefined ? 6 : value >>> 0;
    if (value < 1 || value > 32) throw fail('IndexSizeError', `The number of ${name} (${value}) must be from 1 to 32.`);
    return value;
};
class ChannelSplitterNode extends AudioNode {
    constructor(context, options = {}) {
        const count = outputs(options.numberOfOutputs, 'outputs');
        super(key, context, 'Splitter', 1, count, count, 'explicit', 'discrete');
        common(this, options);
    }
}
class ChannelMergerNode extends AudioNode {
    constructor(context, options = {}) { super(key, context, 'Merger', outputs(options.numberOfInputs, 'inputs'), 1, 1, 'explicit'); common(this, options); }
}
class AudioProcessingEvent extends Event {
    #data;
    constructor(type, data) { super(type); this.#data = data; }
    get playbackTime() { return this.#data.playbackTime; }
    get inputBuffer() { return this.#data.inputBuffer; }
    get outputBuffer() { return this.#data.outputBuffer; }
}
class ScriptProcessorNode extends AudioNode {
    constructor(k, context, size, ins, outs) {
        super(k, context, 'Script', 1, 1, ins || 1, 'explicit');
        Object.assign(of(this), { size, ins, outs });
        of(context).scripts.set(native.script(of(this).handle, size, ins, outs), this);
    }
    get bufferSize() { return of(this).size; }
}
handlers(ScriptProcessorNode, ['audioprocess']);
const process = (node, playbackTime, input) => {
    const { size, ins, outs, context } = of(node), rate = context.sampleRate, all = new Float32Array(input);
    const inputBuffer = new AudioBuffer({ numberOfChannels: ins || 1, length: size, sampleRate: rate });
    const outputBuffer = new AudioBuffer({ numberOfChannels: outs || 1, length: size, sampleRate: rate });
    for (let i = 0; i < ins; ++i) inputBuffer.getChannelData(i).set(all.subarray(i * size, (i + 1) * size));
    node.dispatchEvent(new AudioProcessingEvent('audioprocess', { playbackTime, inputBuffer, outputBuffer }));
    const out = new Float32Array(size * outs);
    for (let i = 0; i < outs; ++i) out.set(outputBuffer.getChannelData(i), i * size);
    return out;
};
// The element plays its sound itself: the node is silent, so an AnalyserNode after it shows nothing.
class MediaElementAudioSourceNode extends AudioNode {
    #element;
    constructor(context, options) {
        super(key, context, 'Gain', 0);
        if (!(options?.mediaElement instanceof HTMLMediaElement)) throw new TypeError("The value is not of type 'HTMLMediaElement'.");
        if (elements.has(options.mediaElement)) throw fail('InvalidStateError', 'HTMLMediaElement already connected previously to a different MediaElementSourceNode.');
        elements.add(this.#element = options.mediaElement);
    }
    get mediaElement() { return this.#element; }
}
const elements = new WeakSet();
class MediaStreamAudioSourceNode extends AudioNode {
    #stream;
    constructor(context, options) {
        super(key, context, 'Stream', 0);
        if (!(options?.mediaStream instanceof MediaStream)) throw new TypeError("The value is not of type 'MediaStream'.");
        const [track] = options.mediaStream.getAudioTracks();
        if (!track) throw fail('InvalidStateError', 'MediaStream has no audio track');
        this.#stream = options.mediaStream;
        native.streamSource(of(this).handle, streams.handleOf(track));
    }
    get mediaStream() { return this.#stream; }
}
class MediaStreamAudioDestinationNode extends AudioNode {
    #stream;
    constructor(context, options = {}) {
        super(key, context, 'Tap', 1, 0, 2, 'explicit');
        common(this, options);
        this.#stream = new MediaStream([streams.track(native.streamTap(of(this).handle), 'audio', {})]);
    }
    get stream() { return this.#stream; }
}

// ------------------------------------------------------------------------------------------------ contexts ---
class BaseAudioContext extends EventTarget {
    #listener;
    constructor(k, rate, count) {
        illegal(k);
        super();
        const handle = native.open(rate, count);
        inner.set(this, { handle, id: native.id(handle), rate, state: 'suspended', playing: new Map(), scripts: new Map() });
        of(this).destination = new AudioDestinationNode(key, this, count, count);
    }
    get destination() { return of(this).destination; }
    get sampleRate() { return of(this).rate; }
    get currentTime() { return native.time(of(this).handle); }
    get state() { return of(this).state; }
    get listener() { return this.#listener ??= new AudioListener(key, native.listener(of(this).handle)); }
    createBuffer(channels, length, rate) { return new AudioBuffer(null, make(channels >>> 0, length >>> 0, finite(rate))); }
    createBufferSource() { return new AudioBufferSourceNode(this); }
    createGain() { return new GainNode(this); }
    createDelay(maxDelayTime = 1) { return new DelayNode(this, { maxDelayTime }); }
    createOscillator() { return new OscillatorNode(this); }
    createConstantSource() { return new ConstantSourceNode(this); }
    createPeriodicWave(real, imag, options = {}) { return new PeriodicWave(this, { real, imag, disableNormalization: options.disableNormalization }); }
    createBiquadFilter() { return new BiquadFilterNode(this); }
    createIIRFilter(feedforward, feedback) { return new IIRFilterNode(this, { feedforward, feedback }); }
    createStereoPanner() { return new StereoPannerNode(this); }
    createPanner() { return new PannerNode(this); }
    createDynamicsCompressor() { return new DynamicsCompressorNode(this); }
    createAnalyser() { return new AnalyserNode(this); }
    createWaveShaper() { return new WaveShaperNode(this); }
    createConvolver() { return new ConvolverNode(this); }
    createChannelSplitter(numberOfOutputs = 6) { return new ChannelSplitterNode(this, { numberOfOutputs }); }
    createChannelMerger(numberOfInputs = 6) { return new ChannelMergerNode(this, { numberOfInputs }); }
    createScriptProcessor(size = 0, ins = 2, outs = 2) {
        size = size || 2048;
        if (![256, 512, 1024, 2048, 4096, 8192, 16384].includes(size) || ins > 32 || outs > 32 || (!ins && !outs))
            throw fail('IndexSizeError', `The buffer size (${size}) or the number of channels is not valid.`);
        return new ScriptProcessorNode(key, this, size, ins >>> 0, outs >>> 0);
    }
    decodeAudioData(data, done, failed) {
        if (!(data instanceof ArrayBuffer)) return Promise.reject(new TypeError("parameter 1 is not of type 'ArrayBuffer'."));
        const result = new Promise((resolve, reject) => native.decode(of(this).handle, data, (handle) => {
            if (handle) resolve(new AudioBuffer(null, handle));
            else reject(fail('EncodingError', 'Unable to decode audio data'));
        }));
        if (typeof done === 'function' || typeof failed === 'function')
            result.then((b) => { if (typeof done === 'function') done(b); }, (e) => { if (typeof failed === 'function') failed(e); });
        return result;
    }
}
handlers(BaseAudioContext, ['statechange']);

const change = (context, state) => {
    const c = of(context);
    if (c.state === state) return;
    c.state = state;
    if (state === 'running' || c.playing.size) contexts.set(c.id, context);
    else contexts.delete(c.id);
    queueMicrotask(() => context.dispatchEvent(new Event('statechange')));
};
/// Runs a context that waits, when the user has used the page. A context that the script suspended stays so.
const wake = (context) => {
    const c = of(context);
    if (c.state !== 'suspended' || c.stopped) return;
    if (!native.active()) {
        waiting.add(context);
        return;
    }
    waiting.delete(context);
    if (!native.run(c.handle, true)) return;
    change(context, 'running');
    for (const resolve of c.resumes.splice(0)) resolve();
};
const waiting = new Set();  // the contexts that run after the first click or key
for (const type of ['pointerdown', 'mousedown', 'pointerup', 'click', 'keydown'])
    global.addEventListener(type, (event) => { if (event.isTrusted) for (const context of waiting) wake(context); }, { capture: true, passive: true });

class AudioContext extends BaseAudioContext {
    #latency;
    constructor(options = {}) {
        const rate = options?.sampleRate === undefined ? 48000 : finite(options.sampleRate);
        if (!(rate >= 3000 && rate <= 768000)) throw fail('NotSupportedError', `The sample rate (${rate}) is not supported.`);
        super(key, rate, 2);
        of(this).resumes = [];
        this.#latency = 0.01;
        // (It begins after this task, as in other browsers.)
        queueMicrotask(() => wake(this));
    }
    get baseLatency() { return this.#latency; }
    get outputLatency() { return native.latency(of(this).handle); }
    getOutputTimestamp() { return { contextTime: Math.max(0, this.currentTime - 0.03), performanceTime: performance.now() }; }
    resume() {
        const c = of(this);
        if (c.state === 'closed') return Promise.reject(fail('InvalidStateError', 'Cannot resume a closed AudioContext.'));
        c.stopped = false;
        if (c.state === 'running') return Promise.resolve();
        return new Promise((resolve) => { c.resumes.push(resolve); wake(this); });
    }
    suspend() {
        const c = of(this);
        if (c.state === 'closed') return Promise.reject(fail('InvalidStateError', 'Cannot suspend a closed AudioContext.'));
        c.stopped = true;
        waiting.delete(this);
        native.run(c.handle, false);
        change(this, 'suspended');
        return Promise.resolve();
    }
    close() {
        const c = of(this);
        if (c.state === 'closed') return Promise.reject(fail('InvalidStateError', 'Cannot close a context that is being closed or has already been closed.'));
        waiting.delete(this);
        native.run(c.handle, false);
        c.playing.clear();
        c.scripts.clear();
        change(this, 'closed');
        return Promise.resolve();
    }
    createMediaStreamSource(mediaStream) { return new MediaStreamAudioSourceNode(this, { mediaStream }); }
    createMediaStreamDestination() { return new MediaStreamAudioDestinationNode(this); }
    createMediaElementSource(mediaElement) { return new MediaElementAudioSourceNode(this, { mediaElement }); }
}
class OfflineAudioCompletionEvent extends Event {
    #buffer;
    constructor(type, init) { super(type, init); this.#buffer = init.renderedBuffer; }
    get renderedBuffer() { return this.#buffer; }
}
class OfflineAudioContext extends BaseAudioContext {
    #length; #started = false; #stops = new Map(); #go;
    constructor(channels, length, rate) {
        if (channels !== null && typeof channels === 'object') ({ numberOfChannels: channels = 1, length, sampleRate: rate } = channels);
        length >>>= 0;
        rate = finite(rate);
        if (channels < 1 || channels > 32 || !length || !(rate >= 3000 && rate <= 768000))
            throw fail('NotSupportedError', `A context with ${channels} channels, ${length} frames and the rate ${rate} is not supported.`);
        super(key, rate, channels >>> 0);
        this.#length = length;
    }
    get length() { return this.#length; }
    startRendering() {
        if (this.#started) return Promise.reject(fail('InvalidStateError', 'cannot call startRendering more than once'));
        this.#started = true;
        const c = of(this);
        contexts.set(c.id, this);
        change(this, 'running');
        return new Promise((resolve, reject) => {
            this.#go = () => {
                const stop = Math.min(...this.#stops.keys(), Infinity);
                const at = native.render(c.handle, this.#length, stop);
                if (at < 0) return reject(fail('NotSupportedError', 'There is not enough memory.'));
                if (at >= stop) {
                    change(this, 'suspended');
                    contexts.set(c.id, this);
                    const done = this.#stops.get(stop);
                    this.#stops.delete(stop);
                    done();
                } else if (at < this.#length) {
                    setTimeout(this.#go, 0);
                } else {
                    const renderedBuffer = new AudioBuffer(null, native.rendered(c.handle));
                    change(this, 'closed');
                    contexts.set(c.id, this);
                    // (The `ended` events of the last part are on their way.)
                    setTimeout(() => { contexts.delete(c.id); c.playing.clear(); c.scripts.clear(); }, 0);
                    resolve(renderedBuffer);
                    this.dispatchEvent(new OfflineAudioCompletionEvent('complete', { renderedBuffer }));
                }
            };
            setTimeout(this.#go, 0);
        });
    }
    suspend(when) {
        const frame = Math.ceil(time(when, 'suspend time') * this.sampleRate / 128) * 128;
        if (frame >= this.#length || frame < this.currentTime * this.sampleRate || this.#stops.has(frame) || this.state === 'closed')
            return Promise.reject(fail('InvalidStateError', 'cannot suspend at this time.'));
        return new Promise((resolve) => this.#stops.set(frame, resolve));
    }
    resume() {
        if (!this.#started || this.state === 'closed') return Promise.reject(fail('InvalidStateError', 'cannot resume an offline context that has not started or is closed.'));
        if (this.state === 'suspended') {
            change(this, 'running');
            setTimeout(this.#go, 0);
        }
        return Promise.resolve();
    }
}
handlers(OfflineAudioContext, ['complete']);

native.setHook((id, kind, node, when, input) => {
    const context = contexts.get(id);
    if (!context) return;
    const c = of(context);
    if (kind === 'ended') {
        const source = c.playing.get(node);
        c.playing.delete(node);
        source?.dispatchEvent(new Event('ended'));
    } else if (c.scripts.has(node)) {
        return process(c.scripts.get(node), when, input);
    }
});

for (const Class of [BaseAudioContext, AudioContext, OfflineAudioContext, OfflineAudioCompletionEvent, AudioBuffer, AudioParam, AudioNode, AudioDestinationNode,
    AudioListener, AudioScheduledSourceNode, AudioBufferSourceNode, OscillatorNode, ConstantSourceNode, PeriodicWave, GainNode, DelayNode, BiquadFilterNode,
    IIRFilterNode, StereoPannerNode, PannerNode, DynamicsCompressorNode, AnalyserNode, WaveShaperNode, ConvolverNode, ChannelSplitterNode, ChannelMergerNode,
    ScriptProcessorNode, AudioProcessingEvent, MediaElementAudioSourceNode]) {
    Object.defineProperty(Class.prototype, Symbol.toStringTag, { value: Class.name, configurable: true });
    define(Class.name, Class);
}
if (streams) {
    for (const Class of [MediaStreamAudioSourceNode, MediaStreamAudioDestinationNode]) {
        Object.defineProperty(Class.prototype, Symbol.toStringTag, { value: Class.name, configurable: true });
        define(Class.name, Class);
    }
} else {
    delete AudioContext.prototype.createMediaStreamSource;
    delete AudioContext.prototype.createMediaStreamDestination;
}
define('webkitAudioContext', AudioContext);
define('webkitOfflineAudioContext', OfflineAudioContext);
})(globalThis);
