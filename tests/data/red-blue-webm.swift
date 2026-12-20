// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Makes red-blue.webm: Safari's VP9 encoder (WebCodecs in a WKWebView) and a small WebM muxer. Run: swift red-blue-webm.swift red-blue.webm
// 160 x 120, 2 s at 10 frames a second: red for 1 s, then blue. Keyframes at 0 and 1 s.
import AppKit
import WebKit

let args = CommandLine.arguments
let out = args[1]
let codec = args.count > 2 ? args[2] : "vp09.00.10.08"
let app = NSApplication.shared
app.setActivationPolicy(.prohibited)
let window = NSWindow(contentRect: NSRect(x: -5000, y: 0, width: 300, height: 200), styleMask: [.borderless], backing: .buffered, defer: false)
let view = WKWebView(frame: NSRect(x: 0, y: 0, width: 300, height: 200), configuration: WKWebViewConfiguration())
window.contentView = view
window.orderBack(nil)
view.loadHTMLString("<p>enc</p>", baseURL: URL(string: "https://localhost/"))
let js = """
const W = 160, H = 120;
const chunks = [];
const enc = new VideoEncoder({output: (c) => { const b = new Uint8Array(c.byteLength); c.copyTo(b); chunks.push({t: c.timestamp, key: c.type === 'key', b}); },
                              error: (e) => { throw e; }});
const cfg = {codec, width: W, height: H, bitrate: 100000, framerate: 10};
const ok = await VideoEncoder.isConfigSupported(cfg);
if (!ok.supported) return 'unsupported';
enc.configure(cfg);
const cv = new OffscreenCanvas(W, H), g = cv.getContext('2d');
for (let i = 0; i < 20; ++i) {
    g.fillStyle = i < 10 ? '#f00' : '#00f'; g.fillRect(0, 0, W, H);
    const f = new VideoFrame(cv, {timestamp: i * 100000, duration: 100000});
    enc.encode(f, {keyFrame: i % 10 === 0}); f.close();
}
await enc.flush();
// The muxer: EBML elements with sizes of 8 bytes where they hold others.
const u = (n, len) => { const a = []; for (let i = len - 1; i >= 0; --i) a.push(Math.floor(n / 2 ** (8 * i)) & 255); return a; };
const id = (x) => x > 0xFFFFFF ? u(x, 4) : x > 0xFFFF ? u(x, 3) : x > 0xFF ? u(x, 2) : [x];
const size = (n) => [0x01, ...u(n, 7)];
const el = (x, body) => [...id(x), ...size(body.length), ...body];
const uint = (x, n) => el(x, u(n, n > 0xFFFFFF ? 8 : 4));
const str = (x, s) => el(x, [...s].map(ch => ch.charCodeAt(0)));
const f64 = (x, v) => { const d = new DataView(new ArrayBuffer(8)); d.setFloat64(0, v); return el(x, [...new Uint8Array(d.buffer)]); };
const header = el(0x1A45DFA3, [...uint(0x4286, 1), ...uint(0x42F7, 1), ...uint(0x42F2, 4), ...uint(0x42F3, 8), ...str(0x4282, 'webm'),
                                ...uint(0x4287, 4), ...uint(0x4285, 2)]);
const info = el(0x1549A966, [...uint(0x2AD7B1, 1000000), ...f64(0x4489, 2000), ...str(0x4D80, 'motor-test'), ...str(0x5741, 'motor-test')]);
const tracks = el(0x1654AE6B, el(0xAE, [...uint(0xD7, 1), ...uint(0x73C5, 1), ...uint(0x83, 1), ...str(0x86, 'V_VP9'),
                                        ...el(0xE0, [...uint(0xB0, W), ...uint(0xBA, H)])]));
let clusters = [];
for (let i = 0; i < chunks.length; i += 10) {
    const base = chunks[i].t / 1000;
    let body = uint(0xE7, base);
    for (const c of chunks.slice(i, i + 10)) {
        const rel = c.t / 1000 - base;
        body = body.concat(el(0xA3, [0x81, (rel >> 8) & 255, rel & 255, c.key ? 0x80 : 0, ...c.b]));
    }
    clusters = clusters.concat(el(0x1F43B675, body));
}
const file = [...header, ...el(0x18538067, [...info, ...tracks, ...clusters])];
let s = ''; for (const b of file) s += String.fromCharCode(b);
return btoa(s);
"""
DispatchQueue.main.asyncAfter(deadline: .now() + 60) { print("enc: timeout"); exit(3) }
DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
    view.callAsyncJavaScript(js, arguments: ["codec": codec], in: nil, in: .page) { result in
        switch result {
        case .success(let v):
            let s = v as? String ?? ""
            if s == "unsupported" { print("enc: unsupported"); exit(2) }
            try! Data(base64Encoded: s)!.write(to: URL(fileURLWithPath: out))
            print("enc: \(s.count * 3 / 4) bytes")
            exit(0)
        case .failure(let e):
            print("enc: \(e)")
            exit(1)
        }
    }
}
app.run()
