// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebRTC (WEBKIT_WITH_WEBRTC): RTCPeerConnection, with the session descriptions (RFC 8829) and the states. The transport and
// the media are in rtc/peer.cpp. All sections go over one transport (BUNDLE), and RTCP goes with RTP.
(function (global) {
'use strict';
const native = global.__webrtc;
delete global.__webrtc;
const streams = native.streams;  // of media_stream.js
const key = {};
const define = (name, value) => Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
const fail = (name, message) => new DOMException(message, name);
const illegal = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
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
/// What this script knows of an object.
const inner = new WeakMap();
const of = (object) => {
    const data = inner.get(object);
    if (!data) throw new TypeError('Illegal invocation');
    return data;
};
const eventClass = (name, fields) => {
    const Class = { [name]: class extends Event {
        constructor(type, init = {}) {
            super(type, init);
            const data = {};
            for (const [field, value] of Object.entries(fields)) data[field] = init[field] ?? (Array.isArray(value) ? [] : value);
            inner.set(this, data);
        }
    } }[name];
    for (const field of Object.keys(fields)) Object.defineProperty(Class.prototype, field, { get() { return of(this)[field]; }, configurable: true, enumerable: true });
    return Class;
};
const RTCPeerConnectionIceEvent = eventClass('RTCPeerConnectionIceEvent', { candidate: null, url: null });
const RTCTrackEvent = eventClass('RTCTrackEvent', { receiver: null, track: null, streams: [], transceiver: null });
const RTCDataChannelEvent = eventClass('RTCDataChannelEvent', { channel: null });
class RTCError extends DOMException {
    #detail;
    constructor(init, message = '') { super(message, 'OperationError'); this.#detail = init?.errorDetail ?? 'data-channel-failure'; }
    get errorDetail() { return this.#detail; }
}
const RTCErrorEvent = eventClass('RTCErrorEvent', { error: null });

// ------------------------------------------------------------------------------------------ descriptions ---
class RTCSessionDescription {
    constructor(init = {}) {
        if (!['offer', 'pranswer', 'answer', 'rollback'].includes(init?.type)) throw new TypeError("Failed to construct 'RTCSessionDescription': the type is not valid.");
        this.type = init.type;
        this.sdp = String(init.sdp ?? '');
    }
    toJSON() { return { type: this.type, sdp: this.sdp }; }
}
class RTCIceCandidate {
    constructor(init = {}) {
        if ((init.sdpMid ?? null) === null && (init.sdpMLineIndex ?? null) === null) throw new TypeError("Failed to construct 'RTCIceCandidate': sdpMid and sdpMLineIndex are both null.");
        const parsed = parseCandidate(String(init.candidate ?? ''));
        const data = { candidate: String(init.candidate ?? ''), sdpMid: init.sdpMid ?? null, sdpMLineIndex: init.sdpMLineIndex ?? null,
            usernameFragment: init.usernameFragment ?? parsed?.ufrag ?? null, foundation: parsed?.foundation ?? null, component: parsed ? (parsed.component === 1 ? 'rtp' : 'rtcp') : null,
            priority: parsed?.priority ?? null, address: parsed?.address ?? null, protocol: parsed?.protocol ?? null, port: parsed?.port ?? null, type: parsed?.type ?? null,
            tcpType: parsed?.tcptype ?? null, relatedAddress: parsed?.raddr ?? null, relatedPort: parsed?.rport ? Number(parsed.rport) : null };
        inner.set(this, data);
    }
    toJSON() {
        const { candidate, sdpMid, sdpMLineIndex, usernameFragment } = of(this);
        return { candidate, sdpMid, sdpMLineIndex, usernameFragment };
    }
}
for (const field of ['candidate', 'sdpMid', 'sdpMLineIndex', 'usernameFragment', 'foundation', 'component', 'priority', 'address', 'protocol', 'port', 'type', 'tcpType',
    'relatedAddress', 'relatedPort'])
    Object.defineProperty(RTCIceCandidate.prototype, field, { get() { return of(this)[field]; }, configurable: true, enumerable: true });

const parseCandidate = (text) => {
    const parts = text.replace(/^a=/, '').replace(/^candidate:/, '').trim().split(/\s+/);
    if (parts.length < 8 || parts[6] !== 'typ') return null;
    const out = { foundation: parts[0], component: Number(parts[1]), protocol: parts[2].toLowerCase(), priority: Number(parts[3]) >>> 0, address: parts[4], port: Number(parts[5]), type: parts[7] };
    for (let i = 8; i + 1 < parts.length; i += 2) out[parts[i]] = parts[i + 1];
    return out;
};

/// { attributes: [[name, value]], media: [{ kind, port, protocol, formats, attributes }] }
const parse = (sdp) => {
    const out = { attributes: [], media: [] };
    const lines = sdp.split(/\r\n|\n/).filter(Boolean);
    if (lines[0] !== 'v=0') throw fail('OperationError', 'Failed to parse SessionDescription. Expect line: v=');
    for (const line of lines) {
        const value = line.slice(2);
        if (line.startsWith('m=')) {
            const [kind, port, protocol, ...formats] = value.split(' ');
            out.media.push({ kind, port: parseInt(port, 10), protocol, formats, attributes: [] });
        } else if (line.startsWith('a=')) {
            const at = value.indexOf(':');
            (out.media.at(-1) ?? out).attributes.push(at < 0 ? [value, ''] : [value.slice(0, at), value.slice(at + 1)]);
        }
    }
    const first = (list, name) => list.find((a) => a[0] === name)?.[1];
    for (const m of out.media) {
        m.get = (name) => first(m.attributes, name) ?? first(out.attributes, name);
        m.all = (name) => m.attributes.filter((a) => a[0] === name).map((a) => a[1]);
        m.mid = first(m.attributes, 'mid') ?? null;
        m.rejected = m.port === 0 && first(m.attributes, 'bundle-only') === undefined;
        m.direction = ['sendrecv', 'sendonly', 'recvonly', 'inactive'].find((d) => first(m.attributes, d) !== undefined) ??
            ['sendrecv', 'sendonly', 'recvonly', 'inactive'].find((d) => first(out.attributes, d) !== undefined) ?? 'sendrecv';
        m.codecs = [];
        for (const map of m.all('rtpmap')) {
            const [, payload, name, rate] = /^(\d+) ([^/ ]+)\/(\d+)/.exec(map) ?? [];
            if (name) m.codecs.push({ payload: Number(payload), name: name.toUpperCase(), rate: Number(rate), format: '' });
        }
        if (m.kind === 'audio' && m.formats.includes('0') && !m.codecs.some((c) => c.payload === 0)) m.codecs.push({ payload: 0, name: 'PCMU', rate: 8000, format: '' });
        for (const f of m.all('fmtp')) {
            const at = f.indexOf(' '), codec = m.codecs.find((c) => c.payload === Number(f.slice(0, at)));
            if (codec) codec.format = f.slice(at + 1);
        }
        // (The order of the m= line is the order of the preference.)
        m.codecs = m.formats.map((f) => m.codecs.find((c) => c.payload === Number(f))).filter(Boolean);
    }
    return out;
};

const H264 = 'level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f';
const own = {
    // (Made at the first use: it loads the decoder of the system.)
    get audio() {
        const value = [...(native.opus() ? [{ payload: 111, name: 'OPUS', rate: 48000, format: 'minptime=10;useinbandfec=1' }] : []), { payload: 0, name: 'PCMU', rate: 8000, format: '' }];
        Object.defineProperty(own, 'audio', { value });
        return value;
    },
    video: [{ payload: 102, name: 'H264', rate: 90000, format: H264 }],
};
const numbers = { H264: 1, OPUS: 2, PCMU: 3 };  // (rtc::Codec)
/// The codecs of a section of the peer that this side can play, with the peer's numbers.
const shared = (m) => {
    const all = m.codecs.filter((c) => (m.kind === 'audio' ? own.audio.some((o) => o.name === c.name && o.rate === c.rate) : c.name === 'H264' && /packetization-mode=1/.test(c.format)));
    if (m.kind === 'audio') return all;
    const base = all.filter((c) => /profile-level-id=42/i.test(c.format));
    return (base.length ? base : all).slice(0, 1);
};
/// This side has an encoder for it.
const sendable = (codecs) => codecs.find((c) => c.name === 'H264' || c.name === 'PCMU');
const midUri = 'urn:ietf:params:rtp-hdrext:sdes:mid';
const sends = (d) => d === 'sendrecv' || d === 'sendonly', receives = (d) => d === 'sendrecv' || d === 'recvonly';
const directionOf = (send, receive) => (send ? (receive ? 'sendrecv' : 'sendonly') : receive ? 'recvonly' : 'inactive');
const reversed = (d) => directionOf(receives(d), sends(d));

// ------------------------------------------------------------------------------------------ transceivers ---
class RTCDtlsTransport extends EventTarget {
    constructor(k, pc) { illegal(k); super(); inner.set(this, { pc, ice: new RTCIceTransport(key, pc) }); }
    get state() { return of(of(this).pc).dtls; }
    get iceTransport() { return of(this).ice; }
    getRemoteCertificates() { return []; }
}
handlers(RTCDtlsTransport, ['statechange', 'error']);
class RTCIceTransport extends EventTarget {
    constructor(k, pc) { illegal(k); super(); inner.set(this, { pc }); }
    get state() { return of(of(this).pc).ice; }
    get gatheringState() { return of(of(this).pc).gathering; }
    get role() { return of(of(this).pc).controlling ? 'controlling' : 'controlled'; }
    get component() { return 'rtp'; }
    getSelectedCandidatePair() { return null; }
}
handlers(RTCIceTransport, ['statechange', 'gatheringstatechange', 'selectedcandidatepairchange']);
class RTCSctpTransport extends EventTarget {
    constructor(k, pc) { illegal(k); super(); inner.set(this, { pc }); }
    get transport() { return of(of(this).pc).transport; }
    get state() { const p = of(of(this).pc); return p.signaling === 'closed' ? 'closed' : p.dataReady ? 'connected' : 'connecting'; }
    get maxMessageSize() { return of(of(this).pc).maxMessage; }
    get maxChannels() { return 65535; }
}
handlers(RTCSctpTransport, ['statechange']);

const capabilities = (kind) => {
    if (kind !== 'audio' && kind !== 'video') return null;
    const names = { OPUS: 'opus', PCMU: 'PCMU', H264: 'H264' };
    return { codecs: own[kind].map((c) => ({ mimeType: `${kind}/${names[c.name]}`, clockRate: c.rate, ...(kind === 'audio' ? { channels: c.name === 'OPUS' ? 2 : 1 } : {}),
        ...(c.format ? { sdpFmtpLine: c.format } : {}) })), headerExtensions: [{ uri: midUri }] };
};
class RTCRtpSender {
    constructor(k, pc, kind, track, list) {
        illegal(k);
        const random = crypto.getRandomValues(new Uint32Array(1))[0];
        inner.set(this, { pc, kind, track, streams: list, ssrc: random || 1, id: crypto.randomUUID(), parameters: { encodings: [{ active: true }], transactionId: '', codecs: [], headerExtensions: [], rtcp: {} } });
    }
    get track() { return of(this).track; }
    get transport() { return of(of(this).pc).transport; }
    get dtmf() { return null; }
    async replaceTrack(track) {
        const s = of(this);
        if (track !== null && (!(track instanceof MediaStreamTrack) || track.kind !== s.kind)) throw new TypeError('The kind of the track is not the same.');
        if (of(s.pc).signaling === 'closed') throw fail('InvalidStateError', 'The peer connection is closed.');
        s.track = track;
        apply(s.pc);
    }
    setStreams(...list) { of(this).streams = list; needNegotiation(of(this).pc); }
    getParameters() {
        const s = of(this);
        s.parameters.transactionId = crypto.randomUUID();
        return structuredClone(s.parameters);
    }
    async setParameters(parameters) {
        const s = of(this);
        if (!s.parameters.transactionId || parameters?.transactionId !== s.parameters.transactionId) throw fail('InvalidStateError', 'getParameters() was not called before.');
        s.parameters = structuredClone(parameters);
        apply(s.pc);
    }
    getStats() { return of(this).pc.getStats(this.track); }
    static getCapabilities(kind) { return capabilities(kind); }
}
class RTCRtpReceiver {
    constructor(k, pc, kind) {
        illegal(k);
        const handle = native.track(kind === 'video');
        inner.set(this, { pc, kind, handle, streams: [], track: streams.track(handle, kind, { muted: true, label: 'remote ' + kind }) });
    }
    get track() { return of(this).track; }
    get transport() { return of(of(this).pc).transport; }
    getParameters() { return { codecs: [], headerExtensions: [], rtcp: {} }; }
    getContributingSources() { return []; }
    getSynchronizationSources() { return []; }
    getStats() { return of(this).pc.getStats(this.track); }
    static getCapabilities(kind) { return capabilities(kind); }
}
class RTCRtpTransceiver {
    constructor(k, pc, kind, track, list, direction) {
        illegal(k);
        // mid: null until a description has it. agreed: the direction of now. byTrack: addTrack made it.
        inner.set(this, { pc, kind, mid: null, direction, agreed: null, stopped: false, byTrack: false, codecs: [], extension: 0, announced: null,
            sender: new RTCRtpSender(key, pc, kind, track, list), receiver: new RTCRtpReceiver(key, pc, kind) });
    }
    get mid() { return of(this).mid; }
    get sender() { return of(this).sender; }
    get receiver() { return of(this).receiver; }
    get currentDirection() { return of(this).stopped ? 'stopped' : of(this).agreed; }
    get stopped() { return of(this).stopped; }
    get direction() { return of(this).stopped ? 'stopped' : of(this).direction; }
    set direction(value) {
        const t = of(this);
        if (!['sendrecv', 'sendonly', 'recvonly', 'inactive'].includes(value)) return;
        if (t.stopped) throw fail('InvalidStateError', 'The transceiver is stopped.');
        t.direction = value;
        needNegotiation(t.pc);
    }
    // (The order of the codecs is the one of this engine.)
    setCodecPreferences(codecs) { if (codecs === undefined) throw new TypeError('1 argument required.'); }
    stop() {
        const t = of(this);
        if (t.stopped) return;
        t.stopped = true;
        t.direction = 'inactive';
        t.receiver.track.stop();
        apply(t.pc);
        needNegotiation(t.pc);
    }
}

// ----------------------------------------------------------------------------------------- data channels ---
class RTCDataChannel extends EventTarget {
    #type = 'arraybuffer';
    bufferedAmountLowThreshold = 0;
    constructor(k, pc, label, options) {
        illegal(k);
        super();
        inner.set(this, { pc, label, state: 'connecting', buffered: 0, id: null, ordered: true, protocol: '', negotiated: false, lifetime: null, retransmits: null, ...options });
    }
    get label() { return of(this).label; }
    get ordered() { return of(this).ordered; }
    get maxPacketLifeTime() { return of(this).lifetime; }
    get maxRetransmits() { return of(this).retransmits; }
    get protocol() { return of(this).protocol; }
    get negotiated() { return of(this).negotiated; }
    get id() { return of(this).id; }
    get readyState() { return of(this).state; }
    get bufferedAmount() { return of(this).buffered; }
    get binaryType() { return this.#type; }
    set binaryType(value) { if (value === 'blob' || value === 'arraybuffer') this.#type = value; }
    send(data) {
        const c = of(this);
        if (c.state !== 'open') throw fail('InvalidStateError', "RTCDataChannel.readyState is not 'open'");
        const p = of(c.pc);
        const go = (value, text, size) => {
            if (size > p.maxMessage) throw new TypeError(`The message is larger than ${p.maxMessage} bytes.`);
            c.buffered += size;
            native.write(p.handle, c.id, text, value);
        };
        if (data instanceof Blob) {
            // (The messages keep their order.)
            c.reading = (c.reading ?? Promise.resolve()).then(() => data.arrayBuffer()).then((b) => { if (c.state === 'open') go(b, false, b.byteLength); });
        } else if (data instanceof ArrayBuffer || ArrayBuffer.isView(data)) {
            const bytes = data instanceof ArrayBuffer ? data : data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
            go(bytes, false, bytes.byteLength);
        } else {
            const bytes = new TextEncoder().encode(String(data));
            go(bytes.buffer, true, bytes.length);
        }
    }
    close() {
        const c = of(this), p = of(c.pc);
        if (c.state === 'closing' || c.state === 'closed') return;
        c.state = 'closing';
        if (c.id !== null && p.dataReady) native.closeChannel(p.handle, c.id);
        else setTimeout(() => ended(this), 0);
    }
}
handlers(RTCDataChannel, ['open', 'message', 'bufferedamountlow', 'error', 'closing', 'close']);
const ended = (channel) => {
    const c = of(channel);
    if (c.state === 'closed') return;
    c.state = 'closed';
    of(c.pc).channels.delete(channel);
    channel.dispatchEvent(new Event('close'));
};
const opened = (channel) => {
    const c = of(channel);
    if (c.state !== 'connecting') return;
    c.state = 'open';
    channel.dispatchEvent(new Event('open'));
};
/// Gives numbers to the channels that wait, and opens them: the side that begins DTLS has the even numbers.
const openChannels = (pc) => {
    const p = of(pc);
    if (!p.dataReady) return;
    for (const channel of [...p.channels]) {
        const c = of(channel);
        if (c.state !== 'connecting' || c.begun) continue;
        if (c.id === null) {
            const used = new Set([...p.channels].map((other) => of(other).id));
            for (c.id = p.client ? 0 : 1; used.has(c.id); c.id += 2);
        }
        c.begun = true;
        native.openChannel(p.handle, c.id, c.label, c.protocol, c.ordered, c.lifetime ?? -1, c.retransmits ?? -1, !c.negotiated);
        opened(channel);
    }
};

// -------------------------------------------------------------------------------------------- connection ---
class RTCStatsReport extends Map {}
const serversOf = (configuration) => {
    const out = [];
    for (const server of configuration.iceServers ?? []) {
        for (const url of [server.urls ?? server.url ?? []].flat()) {
            const [, scheme, host, port, query] = /^(stuns?|turns?):(\[[^\]]+\]|[^:?]+)(?::(\d+))?(?:\?(.*))?$/i.exec(url) ?? [];
            if (!scheme) throw fail('SyntaxError', `'${url}' is not a valid ICE server URL.`);
            const turn = /^turn/i.test(scheme);
            if (turn && (server.username === undefined || server.credential === undefined)) throw fail('InvalidAccessError', 'A TURN server needs a username and a credential.');
            // (UDP only.)
            if (/s$/i.test(scheme) || /transport=tcp/i.test(query ?? '')) continue;
            out.push({ host: host.replace(/^\[|\]$/g, ''), port: Number(port ?? 3478), turn, username: String(server.username ?? ''), credential: String(server.credential ?? '') });
        }
    }
    return out;
};
const change = (pc, field, value, event) => {
    const p = of(pc);
    if (p[field] === value) return;
    p[field] = value;
    pc.dispatchEvent(new Event(event));
};
const connectionState = (p) => {
    if (p.signaling === 'closed') return 'closed';
    if (p.ice === 'failed' || p.dtls === 'failed') return 'failed';
    if (p.ice === 'disconnected') return 'disconnected';
    if ((p.ice === 'connected' || p.ice === 'completed') && p.dtls === 'connected') return 'connected';
    return p.ice === 'new' && p.dtls === 'new' ? 'new' : 'connecting';
};
const lookConnection = (pc) => {
    change(pc, 'connection', connectionState(of(pc)), 'connectionstatechange');
};

/// Work that must not run at the same time (the operations chain).
const chain = (pc, work) => {
    const p = of(pc);
    if (p.signaling === 'closed') return Promise.reject(fail('InvalidStateError', "The RTCPeerConnection's signalingState is 'closed'."));
    const result = p.chain.then(() => (p.signaling === 'closed' ? new Promise(() => {}) : work(p)));
    p.waiting += 1;
    p.chain = result.catch(() => {}).then(() => { p.waiting -= 1; if (p.waiting === 0 && p.needs) needNegotiation(pc); });
    return result;
};
const isNeeded = (pc) => {
    const p = of(pc), local = p.currentLocal;
    if (p.restart) return true;
    if (p.channels.size && !p.sections.some((s) => s.data)) return true;
    return p.transceivers.some((t) => {
        const d = of(t);
        if (d.stopped) return d.mid !== null && d.announced !== 'stopped';
        return d.mid === null || !local || d.announced !== `${d.direction} ${of(d.sender).streams.map((s) => s.id).join()}`;
    });
};
const needNegotiation = (pc) => {
    const p = of(pc);
    p.needs = true;
    if (p.asked) return;
    p.asked = true;
    setTimeout(() => {
        p.asked = false;
        if (p.signaling !== 'stable' || p.waiting > 0) return;  // (later)
        p.needs = false;
        if (isNeeded(pc)) pc.dispatchEvent(new Event('negotiationneeded'));
    }, 0);
};
const note = (p) => {
    for (const t of p.transceivers) {
        const d = of(t);
        if (d.mid !== null) d.announced = d.stopped ? 'stopped' : `${d.direction} ${of(d.sender).streams.map((s) => s.id).join()}`;
    }
};

/// The lines that every section has.
const transportLines = (p, setup) => [`a=ice-ufrag:${p.credentials[0]}`, `a=ice-pwd:${p.credentials[1]}`, 'a=ice-options:trickle', `a=fingerprint:sha-256 ${native.fingerprint(p.handle)}`, `a=setup:${setup}`];
const mediaLines = (p, t, codecs, direction, setup, extension) => {
    const names = { OPUS: 'opus/48000/2', PCMU: 'PCMU/8000', H264: 'H264/90000' };
    const s = of(t.sender);
    const lines = [`m=${t.kind} 9 UDP/TLS/RTP/SAVPF ${codecs.map((c) => c.payload).join(' ')}`, 'c=IN IP4 0.0.0.0', 'a=rtcp:9 IN IP4 0.0.0.0', ...transportLines(p, setup), `a=mid:${t.mid}`,
        ...(extension ? [`a=extmap:${extension} ${midUri}`] : []), `a=${direction}`];
    if (sends(direction)) for (const id of s.streams.length ? s.streams.map((x) => x.id) : ['-']) lines.push(`a=msid:${id} ${s.id}`);
    lines.push('a=rtcp-mux');
    for (const c of codecs) {
        lines.push(`a=rtpmap:${c.payload} ${names[c.name]}`);
        if (c.name === 'H264') for (const f of ['goog-remb', 'ccm fir', 'nack', 'nack pli']) lines.push(`a=rtcp-fb:${c.payload} ${f}`);
        if (c.format) lines.push(`a=fmtp:${c.payload} ${c.format}`);
    }
    if (sends(direction)) lines.push(`a=ssrc:${s.ssrc} cname:${p.name}`, `a=ssrc:${s.ssrc} msid:${s.streams[0]?.id ?? '-'} ${s.id}`);
    return lines;
};
const dataLines = (p, mid, setup) => ['m=application 9 UDP/DTLS/SCTP webrtc-datachannel', 'c=IN IP4 0.0.0.0', ...transportLines(p, setup), `a=mid:${mid}`, 'a=sctp-port:5000', 'a=max-message-size:262144'];
const rejectedLines = (kind, mid) => [kind === 'application' ? 'm=application 0 UDP/DTLS/SCTP webrtc-datachannel' : `m=${kind} 0 UDP/TLS/RTP/SAVPF 0`, 'c=IN IP4 0.0.0.0', ...(mid === null ? [] : [`a=mid:${mid}`]), 'a=inactive'];
const whole = (p, sections) => ['v=0', `o=- ${p.session} ${++p.version} IN IP4 127.0.0.1`, 's=-', 't=0 0',
    `a=group:BUNDLE ${sections.filter((s) => !s.rejected).map((s) => s.mid).join(' ')}`.trimEnd(), 'a=msid-semantic: WMS *', ...sections.flatMap((s) => s.lines)].join('\r\n') + '\r\n';

const makeOffer = (p) => {
    const sections = [];
    const used = new Set(p.sections.map((s) => s.mid));
    let next = 0;
    const newMid = () => { while (used.has(String(next))) ++next; used.add(String(next)); return String(next); };
    const media = (transceiver, mid) => {
        const t = { ...of(transceiver), mid };
        return { mid, transceiver, lines: mediaLines(p, t, own[t.kind], t.direction, 'actpass', 4) };
    };
    for (const s of p.sections) {
        if (s.data) sections.push({ mid: s.mid, data: true, lines: dataLines(p, s.mid, 'actpass') });
        else if (!s.transceiver || of(s.transceiver).stopped) sections.push({ mid: s.mid, rejected: true, transceiver: s.transceiver, lines: rejectedLines(s.kind, s.mid) });
        else sections.push(media(s.transceiver, s.mid));
    }
    for (const t of p.transceivers) if (of(t).mid === null && !of(t).stopped) sections.push(media(t, newMid()));
    if (p.channels.size && !p.sections.some((s) => s.data)) {
        const mid = newMid();
        sections.push({ mid, data: true, lines: dataLines(p, mid, 'actpass') });
    }
    for (const s of sections) s.kind = s.data ? 'application' : s.transceiver ? of(s.transceiver).kind : 'audio';
    return { sections, sdp: whole(p, sections) };
};
const makeAnswer = (p) => {
    const remote = p.pendingRemote.parsed;
    // (The side that answers begins DTLS, when it can.)
    const setup = p.client === null ? (remote.media.find((m) => !m.rejected)?.get('setup') === 'active' ? 'passive' : 'active') : p.client ? 'active' : 'passive';
    const sections = remote.media.map((m, i) => {
        const { transceiver, data } = p.sections[i];
        if (data && !m.rejected) return { mid: m.mid, data, kind: m.kind, lines: dataLines(p, m.mid, setup) };
        const codecs = m.rejected || !transceiver ? [] : shared(m);
        if (!codecs.length || of(transceiver).stopped) return { mid: m.mid, rejected: true, transceiver, kind: m.kind, lines: rejectedLines(m.kind, m.mid) };
        const t = of(transceiver);
        const direction = directionOf(sends(t.direction) && receives(m.direction) && Boolean(sendable(codecs)), receives(t.direction) && sends(m.direction));
        const extension = extensionOf(m);
        return { mid: m.mid, transceiver, kind: m.kind, lines: mediaLines(p, { ...t, mid: m.mid }, codecs, direction, setup, extension) };
    });
    return { sections, sdp: whole(p, sections) };
};
const extensionOf = (m) => Number(m.all('extmap').map((e) => /^(\d+)(?:\/\w+)? (\S+)/.exec(e)).find((e) => e?.[2] === midUri)?.[1] ?? 0);

/// What both descriptions say goes to the transport.
const apply = (pc) => {
    const p = of(pc);
    if (!p.handle || !p.agreed) return;
    const lines = [];
    for (const transceiver of p.transceivers) {
        const t = of(transceiver), s = of(t.sender);
        if (t.mid === null || t.stopped || !t.agreed) continue;
        const codec = sendable(t.codecs), encoding = s.parameters.encodings?.[0] ?? {};
        const track = sends(t.agreed) && codec && encoding.active !== false && s.track ? streams.handleOf(s.track) : null;
        lines.push({ mid: t.mid, video: t.kind === 'video', track, codec: codec ? numbers[codec.name] : 0, payload: codec?.payload ?? 0, ssrc: s.ssrc, extension: t.extension,
            bitrate: Number(encoding.maxBitrate ?? 0), feed: receives(t.agreed) ? of(t.receiver).handle : null, payloads: t.receiving.flatMap((c) => [c.payload, numbers[c.name]]), ssrcs: t.remoteSsrcs });
    }
    native.setLines(p.handle, lines);
};

/// The state after an answer: both sides agree.
const agree = (pc, local, remote) => {
    const p = of(pc);
    p.agreed = true;
    remote.media.forEach((m, i) => {
        const { transceiver } = p.sections[i] ?? {}, mine = local.media[i];
        if (!transceiver) return;
        const t = of(transceiver);
        if (m.rejected || !mine || mine.rejected) {
            t.agreed = null;
            t.stopped = true;
            t.direction = 'inactive';
            t.receiver.track.stop();
            return;
        }
        t.codecs = shared(m);
        t.receiving = mine.codecs.filter((c) => numbers[c.name]);
        t.extension = extensionOf(m);
        t.remoteSsrcs = m.all('ssrc').map((s) => parseInt(s, 10));
        t.agreed = directionOf(sends(mine.direction) && receives(m.direction), receives(mine.direction) && sends(m.direction));
    });
    p.transceivers = p.transceivers.filter((t) => !(of(t).stopped && of(t).mid !== null && !p.sections.some((s) => s.transceiver === t)));
    const m = remote.media.find((x) => !x.rejected), l = local.media.find((x) => !x.rejected);
    if (!m) return;
    const setups = [l.get('setup'), m.get('setup')];
    if (p.client === null) p.client = setups[0] === 'active' || (setups[0] === 'actpass' && setups[1] !== 'active');
    if (remote.attributes.some((a) => a[0] === 'ice-lite')) p.controlling = true;
    const fingerprint = /^sha-256 ([0-9a-f:]+)$/i.exec(m.get('fingerprint') ?? '')?.[1];
    if (!fingerprint) throw fail('OperationError', 'The description has no fingerprint with SHA-256.');
    const data = remote.media.find((x) => x.kind === 'application' && !x.rejected);
    if (data) p.maxMessage = Math.min(Number(data.get('max-message-size') ?? 65536) || 262144, 262144);
    if (data) p.sctp ??= new RTCSctpTransport(key, pc);
    native.setRemote(p.handle, m.get('ice-ufrag') ?? '', m.get('ice-pwd') ?? '', fingerprint.replace(/:/g, ''), p.client, p.controlling, Boolean(data));
    for (const f of p.early.splice(0)) f();
    apply(pc);
};
const addCandidate = (p, text, ufrag) => {
    const c = parseCandidate(text);
    if (!c) return false;
    if (c.component !== 1 || c.protocol !== 'udp' || !['host', 'srflx', 'prflx', 'relay'].includes(c.type)) return true;
    // (Of the ICE session before a restart.)
    const now = (p.pendingRemote ?? p.currentRemote)?.parsed.media.find((m) => !m.rejected)?.get('ice-ufrag');
    if ((ufrag ?? c.ufrag ?? now) !== now) return true;
    const add = () => native.addCandidate(p.handle, c.type, c.address, c.port, c.priority);
    if (p.agreed && p.signaling === 'stable') add(); else p.early.push(add);
    return true;
};

const gather = (pc) => {
    const p = of(pc);
    if (p.gathering !== 'new' || !p.sections.length) return;
    change(pc, 'gathering', 'gathering', 'icegatheringstatechange');
    native.gather(p.handle, p.servers, p.configuration.iceTransportPolicy === 'relay');
};
/// The local description with the candidates that are known by now, in the first section.
const withCandidates = (p, d) => {
    if (!d) return null;
    if (!p.candidates.length) return new RTCSessionDescription(d);
    const [head, ...sections] = d.sdp.split(/(?=^m=)/m);
    const at = sections.findIndex((s) => !/^m=\S+ 0 /.test(s));
    if (at >= 0) sections[at] += p.candidates.map((c) => `a=${c}\r\n`).join('') + (p.gathering === 'complete' ? 'a=end-of-candidates\r\n' : '');
    return new RTCSessionDescription({ type: d.type, sdp: head + sections.join('') });
};

/// An offer of the peer: its sections and the transceivers of this side.
const matchSections = (pc, parsed) => {
    const p = of(pc);
    const sections = [];
    parsed.media.forEach((m, i) => {
        if (m.mid === null) m.mid = String(i);
        if (m.kind === 'application') { sections.push({ mid: m.mid, kind: m.kind, data: true }); return; }
        if (m.kind !== 'audio' && m.kind !== 'video') { sections.push({ mid: m.mid, kind: 'audio' }); return; }
        let transceiver = p.transceivers.find((t) => of(t).mid === m.mid);
        if (!transceiver && !m.rejected) {
            transceiver = receives(m.direction) ? p.transceivers.find((t) => { const d = of(t); return d.mid === null && d.kind === m.kind && d.byTrack && !d.stopped; }) : undefined;
            if (!transceiver) {
                transceiver = new RTCRtpTransceiver(key, pc, m.kind, null, [], 'recvonly');
                of(transceiver).remote = true;
                p.transceivers.push(transceiver);
            }
            of(transceiver).mid = m.mid;
            of(transceiver).fresh = true;
        }
        sections.push({ mid: m.mid, kind: m.kind, transceiver });
    });
    return sections;
};
/// The tracks that the peer sends or stopped.
const remoteTracks = (pc, parsed) => {
    const p = of(pc), events = [];
    parsed.media.forEach((m, i) => {
        const { transceiver } = p.sections[i] ?? {};
        if (!transceiver) return;
        const t = of(transceiver), r = of(t.receiver);
        const comes = !m.rejected && sends(m.direction) && receives(t.direction);
        const ids = comes ? m.all('msid').map((x) => x.split(' ')[0]).filter((x) => x && x !== '-') : [];
        const list = ids.map((id) => {
            let stream = p.streams.get(id);
            if (!stream) p.streams.set(id, stream = streams.streamWith(id, []));
            return stream;
        });
        for (const stream of r.streams) if (!list.includes(stream) && stream.getTracks().includes(r.track)) {
            stream.removeTrack(r.track);
            stream.dispatchEvent(new MediaStreamTrackEvent('removetrack', { track: r.track }));
        }
        for (const stream of list) if (!stream.getTracks().includes(r.track)) stream.addTrack(r.track);
        const began = comes && !t.comes;
        if (!comes && t.comes) streams.mute(r.track, true);
        t.comes = comes;
        r.streams = list;
        if (began) events.push(new RTCTrackEvent('track', { receiver: t.receiver, track: r.track, streams: list, transceiver }));
    });
    return events;
};
const rollback = (pc) => {
    const p = of(pc);
    for (const t of p.transceivers) {
        const d = of(t);
        if (d.fresh) { d.mid = null; d.fresh = false; }
    }
    p.transceivers = p.transceivers.filter((t) => !(of(t).remote && of(t).mid === null && !of(t).sender.track));
    p.sections = p.stable;
    p.pendingLocal = p.pendingRemote = null;
    p.early.length = 0;
    change(pc, 'signaling', 'stable', 'signalingstatechange');
};
const settle = (p) => {
    for (const t of p.transceivers) of(t).fresh = false;
    p.stable = p.sections;
};
const setLocal = (pc, init) => {
    const p = of(pc);
    let type = init?.type ?? (p.signaling === 'have-remote-offer' ? 'answer' : 'offer');
    if (type === 'rollback') {
        if (p.signaling === 'stable') throw fail('InvalidStateError', 'There is nothing to roll back.');
        return rollback(pc);
    }
    const wrong = type === 'offer' ? !['stable', 'have-local-offer'].includes(p.signaling) : !['have-remote-offer', 'have-local-pranswer'].includes(p.signaling);
    if (wrong) throw fail('InvalidStateError', `Failed to set local ${type} sdp: Called in wrong state: ${p.signaling}`);
    let made = p.made;
    if (!init?.sdp || !made || made.type !== type) made = { type, ...(type === 'offer' ? makeOffer(p) : makeAnswer(p)) };
    const sdp = init?.sdp || made.sdp, parsed = parse(sdp);
    if (parsed.media.length !== made.sections.length) throw fail('InvalidModificationError', 'The SDP does not match the previously generated SDP for this type');
    p.made = null;
    const description = { type, sdp, parsed };
    if (type === 'offer') {
        p.sections = made.sections.map(({ mid, kind, data, transceiver }) => ({ mid, kind, data, transceiver }));
        for (const { mid, transceiver } of p.sections) if (transceiver && of(transceiver).mid === null) { of(transceiver).mid = mid; of(transceiver).fresh = true; }
        p.pendingLocal = description;
        p.restart = false;
        note(p);
        change(pc, 'signaling', 'have-local-offer', 'signalingstatechange');
    } else if (type === 'pranswer') {
        p.pendingLocal = description;
        change(pc, 'signaling', 'have-local-pranswer', 'signalingstatechange');
    } else {
        p.controlling ??= false;
        const remote = p.pendingRemote;
        p.currentLocal = description, p.currentRemote = remote;
        p.pendingLocal = p.pendingRemote = null;
        note(p);
        settle(p);
        p.signaling = 'stable';
        agree(pc, parsed, remote.parsed);
        pc.dispatchEvent(new Event('signalingstatechange'));
    }
    gather(pc);
    // (After a restart: the candidates again, with the new credentials.)
    if (p.again) {
        p.again = false;
        setTimeout(() => { if (p.signaling !== 'closed') for (const c of [...p.candidates]) announce(pc, c); }, 0);
    }
};
const setRemote = (pc, init) => {
    const p = of(pc), { type } = init;
    if (type === 'rollback') {
        if (p.signaling === 'stable') throw fail('InvalidStateError', 'There is nothing to roll back.');
        return rollback(pc);
    }
    const wrong = type === 'offer' ? !['stable', 'have-remote-offer', 'have-local-offer'].includes(p.signaling) : !['have-local-offer', 'have-remote-pranswer'].includes(p.signaling);
    if (wrong) throw fail('InvalidStateError', `Failed to set remote ${type} sdp: Called in wrong state: ${p.signaling}`);
    const parsed = parse(String(init.sdp ?? ''));
    const live = parsed.media.filter((m) => !m.rejected);
    for (const m of live) if (!m.get('ice-ufrag') || !m.get('ice-pwd') || !m.get('fingerprint')) throw fail('OperationError', 'The description has no ICE credentials or no fingerprint.');
    const description = { type, sdp: String(init.sdp), parsed };
    if (type === 'offer') {
        // (An offer of both sides at one time: this one goes back.)
        if (p.signaling === 'have-local-offer') rollback(pc);
        const before = p.currentRemote?.parsed.media.find((m) => !m.rejected)?.get('ice-ufrag');
        if (before && live.length && live[0].get('ice-ufrag') !== before) restartCredentials(pc);
        p.sections = matchSections(pc, parsed);
        p.pendingRemote = description;
        change(pc, 'signaling', 'have-remote-offer', 'signalingstatechange');
    } else {
        if (parsed.media.length !== p.sections.length) throw fail('InvalidAccessError', "The order of m-lines in answer doesn't match order in offer. Rejecting answer.");
        if (type === 'pranswer') {
            p.pendingRemote = description;
            change(pc, 'signaling', 'have-remote-pranswer', 'signalingstatechange');
            return;
        }
        p.controlling ??= true;
        const local = p.pendingLocal;
        p.currentLocal = local, p.currentRemote = description;
        p.pendingLocal = p.pendingRemote = null;
        settle(p);
        p.signaling = 'stable';
        agree(pc, local.parsed, parsed);
        pc.dispatchEvent(new Event('signalingstatechange'));
    }
    for (const m of parsed.media) for (const c of m.all('candidate')) addCandidate(p, c, null);
    for (const event of remoteTracks(pc, parsed)) pc.dispatchEvent(event);
};
const restartCredentials = (pc) => {
    const p = of(pc);
    p.credentials = native.restartIce(p.handle);
    p.again = true;
};

class RTCPeerConnection extends EventTarget {
    constructor(configuration = {}) {
        super();
        configuration ??= {};
        const p = {
            configuration: { iceServers: [], iceTransportPolicy: 'all', bundlePolicy: 'balanced', rtcpMuxPolicy: 'require', iceCandidatePoolSize: 0, ...configuration }, servers: serversOf(configuration),
            signaling: 'stable', gathering: 'new', ice: 'new', dtls: 'new', connection: 'new', transceivers: [], channels: new Set(), sections: [], stable: [], streams: new Map(), candidates: [], early: [],
            currentLocal: null, pendingLocal: null, currentRemote: null, pendingRemote: null, made: null, chain: Promise.resolve(), waiting: 0, needs: false, asked: false, restart: false, agreed: false,
            client: null, controlling: null, dataReady: false, maxMessage: 262144, sctp: null, session: String(crypto.getRandomValues(new BigUint64Array(1))[0] >> 2n), version: 1,
            name: crypto.randomUUID().slice(0, 16), handle: null,
        };
        inner.set(this, p);
        p.transport = new RTCDtlsTransport(key, this);
        p.handle = native.create((...message) => heard(this, ...message));
        p.credentials = native.credentials(p.handle);
        connections.add(this);
    }
    get signalingState() { return of(this).signaling; }
    get iceGatheringState() { return of(this).gathering; }
    get iceConnectionState() { return of(this).ice; }
    get connectionState() { return of(this).connection; }
    get canTrickleIceCandidates() { return of(this).currentRemote || of(this).pendingRemote ? true : null; }
    get sctp() { return of(this).sctp; }
    get currentLocalDescription() { return withCandidates(of(this), of(this).currentLocal); }
    get pendingLocalDescription() { return withCandidates(of(this), of(this).pendingLocal); }
    get localDescription() { return this.pendingLocalDescription ?? this.currentLocalDescription; }
    get currentRemoteDescription() { const d = of(this).currentRemote; return d && new RTCSessionDescription(d); }
    get pendingRemoteDescription() { const d = of(this).pendingRemote; return d && new RTCSessionDescription(d); }
    get remoteDescription() { return this.pendingRemoteDescription ?? this.currentRemoteDescription; }
    getConfiguration() { return structuredClone(of(this).configuration); }
    setConfiguration(configuration = {}) {
        const p = of(this);
        p.servers = serversOf(configuration);
        p.configuration = { ...p.configuration, ...configuration };
    }
    createOffer(...args) {
        const options = typeof args[0] === 'function' ? args[2] : args[0];
        return old(args, typeof args[0] === 'function', chain(this, (p) => {
            if (options?.iceRestart && p.currentLocal) restartCredentials(this);
            // (The options from before the transceivers.)
            for (const [kind, wish] of [['audio', options?.offerToReceiveAudio], ['video', options?.offerToReceiveVideo]])
                if (wish && !p.transceivers.some((t) => of(t).kind === kind)) this.addTransceiver(kind, { direction: 'recvonly' });
            p.made = { type: 'offer', ...makeOffer(p) };
            return new RTCSessionDescription({ type: 'offer', sdp: p.made.sdp });
        }));
    }
    createAnswer(...args) {
        return old(args, typeof args[0] === 'function', chain(this, (p) => {
            if (p.signaling !== 'have-remote-offer' && p.signaling !== 'have-local-pranswer')
                throw fail('InvalidStateError', 'PeerConnection cannot create an answer in a state other than have-remote-offer or have-local-pranswer.');
            p.made = { type: 'answer', ...makeAnswer(p) };
            return new RTCSessionDescription({ type: 'answer', sdp: p.made.sdp });
        }));
    }
    setLocalDescription(description, ...callbacks) { return old([...callbacks], callbacks.length > 0, chain(this, () => setLocal(this, description))); }
    setRemoteDescription(description, ...callbacks) {
        if (!description || !['offer', 'pranswer', 'answer', 'rollback'].includes(description.type)) return Promise.reject(new TypeError('The description has no valid type.'));
        return old([...callbacks], callbacks.length > 0, chain(this, () => setRemote(this, description)));
    }
    addIceCandidate(candidate, ...callbacks) {
        return old([...callbacks], callbacks.length > 0, chain(this, (p) => {
            if (!candidate || candidate.candidate === '' || candidate.candidate === undefined) return;
            if (!p.currentRemote && !p.pendingRemote) throw fail('InvalidStateError', 'The remote description was null');
            if ((candidate.sdpMid ?? null) === null && (candidate.sdpMLineIndex ?? null) === null) throw new TypeError('sdpMid and sdpMLineIndex are both null.');
            if (!addCandidate(p, candidate.candidate, candidate.usernameFragment)) throw fail('OperationError', 'Error processing ICE candidate');
        }));
    }
    restartIce() {
        const p = of(this);
        if (p.signaling === 'closed') return;
        if (p.currentLocal) restartCredentials(this);
        p.restart = true;
        needNegotiation(this);
    }
    getTransceivers() { return [...of(this).transceivers]; }
    getSenders() { return of(this).transceivers.filter((t) => !of(t).stopped).map((t) => t.sender); }
    getReceivers() { return of(this).transceivers.filter((t) => !of(t).stopped).map((t) => t.receiver); }
    addTransceiver(what, init = {}) {
        const p = of(this);
        const kind = what instanceof MediaStreamTrack ? what.kind : String(what);
        if (kind !== 'audio' && kind !== 'video') throw new TypeError(`'${kind}' is not a valid kind of a track.`);
        if (p.signaling === 'closed') throw fail('InvalidStateError', "The RTCPeerConnection's signalingState is 'closed'.");
        const t = new RTCRtpTransceiver(key, this, kind, what instanceof MediaStreamTrack ? what : null, init.streams ?? [], init.direction ?? 'sendrecv');
        if (init.sendEncodings?.length) of(t.sender).parameters.encodings = structuredClone(init.sendEncodings.slice(0, 1));
        p.transceivers.push(t);
        needNegotiation(this);
        return t;
    }
    addTrack(track, ...list) {
        const p = of(this);
        if (!(track instanceof MediaStreamTrack)) throw new TypeError("parameter 1 is not of type 'MediaStreamTrack'.");
        if (p.signaling === 'closed') throw fail('InvalidStateError', "The RTCPeerConnection's signalingState is 'closed'.");
        if (this.getSenders().some((s) => s.track === track)) throw fail('InvalidAccessError', 'A sender already exists for the track.');
        let t = p.transceivers.find((x) => { const d = of(x); return !d.stopped && d.kind === track.kind && !d.sender.track && !d.sent; });
        if (t) {
            const d = of(t);
            of(d.sender).track = track;
            of(d.sender).streams = list;
            d.direction = directionOf(true, receives(d.direction));
        } else {
            t = new RTCRtpTransceiver(key, this, track.kind, track, list, 'sendrecv');
            p.transceivers.push(t);
        }
        of(t).byTrack = of(t).sent = true;
        apply(this);
        needNegotiation(this);
        return t.sender;
    }
    removeTrack(sender) {
        const p = of(this), t = p.transceivers.find((x) => x.sender === sender);
        if (!t) throw fail('InvalidAccessError', 'The sender was not created by this peer connection.');
        if (!sender.track) return;
        of(sender).track = null;
        of(t).direction = directionOf(false, receives(of(t).direction));
        apply(this);
        needNegotiation(this);
    }
    createDataChannel(label, options = {}) {
        const p = of(this);
        if (p.signaling === 'closed') throw fail('InvalidStateError', "The RTCPeerConnection's signalingState is 'closed'.");
        const { ordered = true, maxPacketLifeTime = null, maxRetransmits = null, protocol = '', negotiated = false, id = null } = options ?? {};
        if (maxPacketLifeTime !== null && maxRetransmits !== null) throw new TypeError('maxPacketLifeTime and maxRetransmits cannot both be set.');
        if (negotiated && id === null) throw new TypeError('A negotiated channel needs an id.');
        const channel = new RTCDataChannel(key, this, String(label), { ordered: Boolean(ordered), lifetime: maxPacketLifeTime, retransmits: maxRetransmits, protocol: String(protocol), negotiated: Boolean(negotiated),
            id: negotiated ? id >>> 0 : null });
        p.channels.add(channel);
        if (p.dataReady) setTimeout(() => { if (p.signaling !== 'closed') openChannels(this); }, 0);
        else needNegotiation(this);
        return channel;
    }
    getLocalStreams() { return [...new Set(this.getSenders().flatMap((s) => of(s).streams))]; }
    getRemoteStreams() { return [...of(this).streams.values()].filter((s) => s.getTracks().length); }
    addStream(stream) { for (const track of stream.getTracks()) this.addTrack(track, stream); }
    async getStats() {
        const p = of(this), out = new RTCStatsReport(), timestamp = performance.timeOrigin + performance.now();
        const add = (id, type, values) => out.set(id, { id, type, timestamp, ...values });
        add('P', 'peer-connection', { dataChannelsOpened: p.channels.size, dataChannelsClosed: 0 });
        if (p.signaling === 'closed') return out;
        const [lines, path] = native.stats(p.handle);
        let sent = 0, received = 0;
        for (const [mid, video, packetsSent, bytesSent, packetsReceived, bytesReceived, packetsLost, framesSent, framesReceived] of lines) {
            const kind = video ? 'video' : 'audio';
            sent += bytesSent, received += bytesReceived;
            if (packetsSent) add('O' + mid, 'outbound-rtp', { kind, mid, packetsSent, bytesSent, ...(video ? { framesEncoded: framesSent, framesSent } : {}) });
            if (packetsReceived) add('I' + mid, 'inbound-rtp', { kind, mid, packetsReceived, bytesReceived, packetsLost, ...(video ? { framesDecoded: framesReceived, framesReceived } : {}) });
        }
        if (path) {
            add('T', 'transport', { bytesSent: sent, bytesReceived: received, dtlsState: p.dtls, selectedCandidatePairId: 'C' });
            add('C', 'candidate-pair', { state: 'succeeded', nominated: true, transportId: 'T', localCandidateId: 'L', remoteCandidateId: 'R', currentRoundTripTime: path[1] / 1000, bytesSent: sent, bytesReceived: received });
            add('L', 'local-candidate', { transportId: 'T', candidateType: path[0] ? 'relay' : 'host', protocol: 'udp' });
            add('R', 'remote-candidate', { transportId: 'T', candidateType: 'host', protocol: 'udp' });
        }
        return out;
    }
    close() {
        const p = of(this);
        if (p.signaling === 'closed') return;
        p.signaling = p.ice = p.dtls = p.connection = 'closed';
        for (const t of p.transceivers) {
            of(t).stopped = true;
            t.receiver.track.stop();
        }
        for (const channel of p.channels) of(channel).state = 'closed';
        native.close(p.handle);
        connections.delete(this);
    }
}
/// The functions of the interface from before the promises: (success, failure).
const old = (args, callbacks, promise) => {
    if (!callbacks) return promise;
    promise.then((v) => { if (typeof args[0] === 'function') args[0](v); }, (e) => { if (typeof args[1] === 'function') args[1](e); });
    return Promise.resolve();
};
handlers(RTCPeerConnection, ['negotiationneeded', 'icecandidate', 'icecandidateerror', 'signalingstatechange', 'iceconnectionstatechange', 'icegatheringstatechange', 'connectionstatechange', 'track',
    'datachannel']);
const connections = new Set();  // (they live until close())

/// What the transport says.
const heard = (pc, kind, ...a) => {
    const p = of(pc);
    if (p.signaling === 'closed') return;
    const channelOf = (id) => [...p.channels].find((c) => of(c).id === id);
    if (kind === 'candidate') {
        const [type, ip, port, priority, foundation, relatedIp, relatedPort, name] = a;
        // (A page that has the camera or the microphone gets the address of this computer; another one a name for it.)
        const address = type === 'host' && !streams.captured() ? name : ip;
        const related = type === 'host' ? '' : ` raddr ${streams.captured() ? relatedIp || '0.0.0.0' : relatedIp.includes(':') ? '::' : '0.0.0.0'} rport ${streams.captured() ? relatedPort : 0}`;
        p.candidates.push(`candidate:${foundation} 1 udp ${priority} ${address} ${port} typ ${type}${related} generation 0`);
        announce(pc, p.candidates.at(-1));
    } else if (kind === 'gathered') {
        change(pc, 'gathering', 'complete', 'icegatheringstatechange');
        pc.dispatchEvent(new RTCPeerConnectionIceEvent('icecandidate', { candidate: null }));
    } else if (kind === 'ice') {
        change(pc, 'ice', ['new', 'checking', 'connected', 'disconnected', 'failed'][a[0]], 'iceconnectionstatechange');
        lookConnection(pc);
    } else if (kind === 'dtls') {
        p.dtls = ['connecting', 'connected', 'closed', 'failed'][a[0]];
        lookConnection(pc);
        if (a[0] > 1) for (const channel of [...p.channels]) {
            if (a[0] === 3) channel.dispatchEvent(new RTCErrorEvent('error', { error: new RTCError({ errorDetail: 'dtls-failure' }) }));
            ended(channel);
        }
    } else if (kind === 'data') {
        p.dataReady = true;
        openChannels(pc);
    } else if (kind === 'opened') {
        const [id, label, protocol, ordered, lifetime, retransmits] = a;
        const channel = new RTCDataChannel(key, pc, label, { id, protocol, ordered, lifetime: lifetime < 0 ? null : lifetime, retransmits: retransmits < 0 ? null : retransmits, begun: true });
        p.channels.add(channel);
        pc.dispatchEvent(new RTCDataChannelEvent('datachannel', { channel }));
        opened(channel);
    } else if (kind === 'message') {
        const [id, text, data] = a, channel = channelOf(id);
        if (channel && of(channel).state !== 'closed')
            channel.dispatchEvent(new MessageEvent('message', { data: text ? new TextDecoder().decode(data) : channel.binaryType === 'blob' ? new Blob([data]) : data, origin: '' }));
    } else if (kind === 'sent') {
        const channel = channelOf(a[0]);
        if (!channel) return;
        const c = of(channel), before = c.buffered;
        c.buffered = Math.max(0, c.buffered - a[1]);
        if (before > channel.bufferedAmountLowThreshold && c.buffered <= channel.bufferedAmountLowThreshold) channel.dispatchEvent(new Event('bufferedamountlow'));
    } else if (kind === 'closed') {
        const channel = channelOf(a[0]);
        if (!channel) return;
        if (of(channel).state === 'open') { of(channel).state = 'closing'; channel.dispatchEvent(new Event('closing')); }
        ended(channel);
    } else if (kind === 'unmuted') {
        const t = p.transceivers.find((x) => of(x).mid === a[0]);
        if (t) streams.mute(t.receiver.track, false);
    }
};
const announce = (pc, text) => {
    const p = of(pc), first = p.sections.findIndex((s) => s.data || s.transceiver);
    pc.dispatchEvent(new RTCPeerConnectionIceEvent('icecandidate', { candidate: new RTCIceCandidate({ candidate: `${text} ufrag ${p.credentials[0]}`, sdpMid: p.sections[first]?.mid ?? '0', sdpMLineIndex: Math.max(first, 0),
        usernameFragment: p.credentials[0] }) }));
};

for (const Class of [RTCPeerConnection, RTCSessionDescription, RTCIceCandidate, RTCPeerConnectionIceEvent, RTCTrackEvent, RTCDataChannelEvent, RTCError, RTCErrorEvent, RTCRtpSender, RTCRtpReceiver,
    RTCRtpTransceiver, RTCDtlsTransport, RTCIceTransport, RTCSctpTransport, RTCDataChannel, RTCStatsReport]) {
    Object.defineProperty(Class.prototype, Symbol.toStringTag, { value: Class.name, configurable: true });
    define(Class.name, Class);
}
define('webkitRTCPeerConnection', RTCPeerConnection);
})(globalThis);
