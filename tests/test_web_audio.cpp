// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Web Audio: the checks of data/web_audio.html, a context that plays (so quietly that nobody hears it), and the reader
// of the system for files. A computer without an output for sound passes too: the time of the context goes on.

#include <chrono>
#include <cstdio>
#include <functional>

#include "audio/graph.hpp"
#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct Console final : WebViewHost
{
    void consoleMessage(WebView&, int, const std::string& text) override { std::printf("%s\n", text.c_str()), std::fflush(stdout); }
};
struct Sound final : UIDelegate
{
    std::string log;
    void playingAudioChanged(WebView&, bool playing) override { log += playing ? "on " : "off "; }
};

}  // namespace

int main()
{
    platform::Platform& platform = platform::defaultPlatform();
    platform::RunLoop& loop = platform.runLoop();
    const auto runUntil = [&](const std::function<bool()>& done, int seconds) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (!done() && std::chrono::steady_clock::now() < end) {
            loop.addTimer(5, [&] { loop.stop(); });
            loop.run();
        }
    };
    WebView view;
    Console console;
    Sound sound;
    view.host = &console;
    view.uiDelegate = &sound;
    view.setFrame(200, 150);
    view.load(URLRequest("file:///" WEBKIT_TEST_DATA "/web_audio.html"));
    const auto eval = [&](const std::string& js) {
        std::string out;
        view.evaluateJavaScript(js, [&](const std::string& result, const Error* error) { out = error ? "error: " + error->description : result; });
        runUntil([&] { return !out.empty(); }, 5);
        return out;
    };
    runUntil([&] { return eval("typeof done !== 'undefined' && done") == "true"; }, 20);
    CHECK_EQ(eval("done"), "true");
    CHECK_EQ(eval("failures.join('\\n')"), "\"\"");

    // A context waits for a click or a key; then the time goes on, and the page plays sound.
    eval("window.log = []; const live = new AudioContext(), tone = new OscillatorNode(live), quiet = new GainNode(live, { gain: 0.0004 });"
         "live.onstatechange = () => log.push(live.state); live.resume().then(() => log.push('resumed')); tone.connect(quiet).connect(live.destination); tone.start(); 0");
    runUntil([] { return false; }, 1);
    CHECK_EQ(eval("[live.state, live.currentTime, log.length].join()"), "\"suspended,0,0\"");
    CHECK(!view.isPlayingAudio());
    view.mouseDown(50, 50);
    view.mouseUp(50, 50);
    runUntil([&] { return view.isPlayingAudio() && eval("live.currentTime > 0.2") == "true"; }, 5);
    CHECK_EQ(eval("[live.state, live.currentTime > 0.2, live.currentTime < 5, log.sort().join()].join()"), "\"running,true,true,resumed,running\"");
    CHECK(view.isPlayingAudio());
    // The nodes that ended and that the script lost go away; `ended` comes in time.
    eval("window.ends = 0; for (let i = 0; i < 50; ++i) { const s = live.createConstantSource(), g = live.createGain(); s.connect(g).connect(live.destination); g.gain.value = 0; s.onended = () => ++ends;"
         " s.start(); s.stop(live.currentTime + 0.05); } const sp = live.createScriptProcessor(256, 0, 1); window.blocks = 0; sp.onaudioprocess = () => ++blocks; sp.connect(live.destination); 0");
    runUntil([&] { return eval("ends === 50 && blocks > 5") == "true"; }, 5);
    CHECK_EQ(eval("[ends, blocks > 5].join()"), "\"50,true\"");
    eval("tone.stop(); live.suspend().then(() => window.stopped = live.currentTime); 0");
    runUntil([] { return false; }, 1);
    CHECK_EQ(eval("[live.state, live.currentTime === stopped].join()"), "\"suspended,true\"");
    CHECK(!view.isPlayingAudio());
    CHECK_EQ(sound.log, "on off ");
    // The next page has no sound of the last one.
    eval("live.resume(); 0");
    view.loadHTMLString("<p>next</p>", "about:blank");
    runUntil([&] { return eval("document.body?.textContent") == "\"next\""; }, 5);
    CHECK(!view.isPlayingAudio());

    // The reader of the system: a WAV file of a second (44100 Hz, stereo, 16 bits).
    std::string wav = "RIFF----WAVEfmt ";
    const auto number = [&](std::uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            wav += char(v >> (8 * i) & 255);
    };
    number(16, 4), number(1, 2), number(2, 2), number(44100, 4), number(44100 * 4, 4), number(4, 2), number(16, 2);
    wav += "data";
    number(44100 * 4, 4);
    for (int i = 0; i < 44100; ++i)
        number(std::uint32_t(16384), 2), number(std::uint32_t(-8192) & 0xFFFF, 2);
    const auto system = platform.decodeAudio(wav);
    CHECK(system && system->rate == 44100 && system->channels.size() == 2 && system->frames() == 44100);
    if (system && system->frames() == 44100)
        CHECK(std::abs(system->channels[0][500] - 0.5f) < 1e-3f && std::abs(system->channels[1][500] + 0.25f) < 1e-3f);
    CHECK(!platform.decodeAudio("not a sound"));
    const auto other = audio::resample(system, 48000);
    CHECK(other && other->rate == 48000 && other->frames() == 48000 && std::abs(other->channels[0][24000] - 0.5f) < 1e-3f);
    return check::finish("web_audio");
}
