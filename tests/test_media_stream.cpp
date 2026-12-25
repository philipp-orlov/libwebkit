// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// getUserMedia, MediaStream, srcObject and the stream nodes of Web Audio, with a camera and a microphone of the test.

#include "http/server.hpp"

#include "check.hpp"
#include "media_devices.hpp"

using namespace test;

int main()
{
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    server.onGet("/", [](http::HttpContext& c) { c.text("<title>t</title><video id=v></video><script>onmessage = (e) => { if (e.data === 'go') navigator.mediaDevices.getUserMedia({ audio: true })"
               ".then(() => 'b ok', (x) => 'a ' + x.name).then((t) => parent.postMessage(t, '*')); }</script>", "text/html"); });
    server.onGet("/frame", [](http::HttpContext& c) {
        c.text("<iframe id=a src='http://localhost:" + std::string(c.query("port")) + "/'></iframe><iframe id=b allow='microphone; camera' src='http://localhost:" +
                   std::string(c.query("port")) + "/'></iframe>", "text/html");
    });
    std::thread thread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string port = std::to_string(server.boundPort()), base = "http://127.0.0.1:" + port;
    Devices devices;
    {
        std::string asked;
        bool yes = false;
        WebViewConfiguration c;
        c.platform = &devices;
        c.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        c.askPermission = [&](const PermissionRequest& r, std::function<void(bool)> reply) {
            asked += r.origin == base ? r.camera ? r.microphone ? "both " : "camera " : "microphone " : r.origin + " ";
            reply(yes);
        };
        Tab tab(c);
        CHECK(tab.open(base + "/"));
        // Before the permission: only the kinds.
        CHECK_EQ(tab.eval("navigator.mediaDevices.enumerateDevices().then((l) => l.map((d) => d.kind + d.deviceId + d.label).join())"), "audioinput,videoinput");
        CHECK_EQ(tab.eval("navigator.mediaDevices.getUserMedia({ audio: true, video: true })"), "error: NotAllowedError: Permission denied");
        CHECK_EQ(tab.eval("navigator.mediaDevices.getUserMedia({})").substr(0, 16), "error: TypeError");
        CHECK_EQ(asked, "both ");
        CHECK(devices.cameras + devices.microphones == 0);
        yes = true;
        CHECK_EQ(tab.eval("(async () => { globalThis.s = await navigator.mediaDevices.getUserMedia({ audio: true, video: { width: 320, height: { ideal: 240 } } });"
                          " return [s.active, s.getTracks().map((t) => [t.kind, t.label, t.readyState, t.enabled, t.muted]).join('/'), s instanceof MediaStream, String(s)].join(); })()"),
                 "true,audio,Test microphone,live,true,false/video,Test camera,live,true,false,true,[object MediaStream]");
        CHECK(devices.cameras * 10 + devices.microphones == 11);
        CHECK_EQ(tab.eval("navigator.mediaDevices.enumerateDevices().then((l) => l.map((d) => d.kind + d.deviceId.length + d.label).join())"),
                 "audioinput64Test microphone,videoinput64Test camera,videoinput64Second camera");
        // The video element shows the camera; a canvas can read it.
        CHECK_EQ(tab.eval("(async () => { v.muted = true; v.srcObject = s; const got = []; for (const t of ['loadedmetadata', 'canplay', 'playing']) v.addEventListener(t, () => got.push(t));"
                          " await v.play(); return [got.join('/'), v.videoWidth, v.videoHeight, v.duration, v.srcObject === s, v.paused].join(); })()"),
                 "loadedmetadata/canplay/playing,320,240,Infinity,true,false");
        const std::string pixels = "(() => { const c = document.createElement('canvas'); c.width = 320; c.height = 240; const g = c.getContext('2d'); g.drawImage(v, 0, 0, 320, 240);"
                                   " const p = (x) => [...g.getImageData(x, 100, 1, 1).data].map((n) => Math.round(n / 64)).join(''); return p(40) + ' ' + p(280); })()";
        CHECK(runUntil([&] { return tab.run(pixels) == "0004 4004"; }));
        CHECK_EQ(tab.run(pixels), "0004 4004");
        CHECK_EQ(tab.eval("new Promise((f) => { const t = v.currentTime; setTimeout(() => f(v.currentTime > t), 100); })"), "true");
        // A disabled track is black.
        tab.run("s.getVideoTracks()[0].enabled = false");
        CHECK(runUntil([&] { return tab.run(pixels) == "0004 0004"; }));
        tab.run("s.getVideoTracks()[0].enabled = true");
        // The other camera, by its id.
        CHECK_EQ(tab.eval("(async () => { const [, , d] = await navigator.mediaDevices.enumerateDevices(); globalThis.other = await navigator.mediaDevices.getUserMedia({ video: { deviceId: { exact: d.deviceId } } });"
                          " v.srcObject = other; await v.play(); const t = other.getTracks()[0]; return [t.label, t.getSettings().width, t.getSettings().deviceId === d.deviceId].join(); })()"),
                 "Second camera,640,true");
        CHECK(runUntil([&] { return tab.run(pixels) == "0004 0044"; }));
        CHECK_EQ(tab.eval("navigator.mediaDevices.getUserMedia({ video: { deviceId: { exact: 'none' } } }).catch((e) => e.name + e.constraint)"), "OverconstrainedErrordeviceId");
        CHECK(devices.cameras == 2);
        // The camera stops when the last clone of its track stops.
        tab.run("other.getTracks()[0].clone().stop(); globalThis.copy = other.clone(); other.getTracks()[0].stop()");
        CHECK_EQ(tab.eval("new Promise((f) => setTimeout(() => f([other.active, copy.active].join()), 100))"), "false,true");
        CHECK(devices.cameras == 2);
        tab.run("copy.getTracks()[0].stop()");
        CHECK(runUntil([&] { return devices.cameras == 1; }));
        tab.view.mouseDown(5, 5);
        tab.view.mouseUp(5, 5);
        // The microphone in Web Audio, and out of it as a stream again.
        CHECK_EQ(tab.eval("(async () => { globalThis.a = new AudioContext({ sampleRate: 44100 }); const from = a.createMediaStreamSource(s), to = a.createMediaStreamDestination(); from.connect(to);"
                          " const an = a.createAnalyser(); a.createMediaStreamSource(to.stream).connect(an); const d = new Uint8Array(an.frequencyBinCount);"
                          " for (let i = 0; i < 100; ++i) { await new Promise((f) => setTimeout(f, 30)); an.getByteFrequencyData(d); const m = Math.max(...d);"
                          " if (m > 180 && a.currentTime > 0.6) return Math.round(d.indexOf(m) * 44100 / 2048 / 50) * 50; } return 'none ' + a.state + Math.max(...d); })()", 8000), "1000");
        // The device goes: the track ends.
        tab.run("globalThis.ended = 0; s.getVideoTracks()[0].onended = () => ++ended");
        devices.unplug = true;
        CHECK(runUntil([&] { return tab.run("ended + s.getVideoTracks()[0].readyState + s.getAudioTracks()[0].readyState") == "1endedlive"; }));
        // A frame of another origin needs `allow`.
        devices.unplug = false;
        asked.clear();
        CHECK(tab.open(base + "/frame?port=" + port));
        CHECK(runUntil([&] { return devices.cameras + devices.microphones == 0; }));  // (the page before is gone, and its devices)
        CHECK_EQ(tab.eval("new Promise((f) => { const got = []; onmessage = (e) => { got.push(e.data); if (got.length === 2) f(got.sort().join()); };"
                          " for (const w of [a, b]) w.contentWindow.postMessage('go', '*'); })"), "a NotAllowedError,b ok");
        CHECK(asked == "http://localhost:" + port + " ");
        asked.clear();
        devices.present = false;
        CHECK_EQ(tab.eval("navigator.mediaDevices.getUserMedia({ audio: true })"), "error: NotFoundError: Requested device not found");
        CHECK_EQ(asked, "");
        if (!tab.console.empty())
            std::printf("console: %s", tab.console.c_str());
        CHECK(tab.console.empty());
    }
    // (The devices stop on threads of their own.)
    CHECK(runUntil([&] { return devices.cameras + devices.microphones == 0; }));
    server.stop();
    thread.join();
    return check::finish("media_stream");
}
