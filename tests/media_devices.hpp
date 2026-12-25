// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The platform of the system with a camera, a microphone and a place that a test makes.
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <thread>

#include "webkit/webkit.hpp"

namespace test {

using namespace webkit;

struct Devices final : platform::Platform
{
    platform::Platform& base = platform::defaultPlatform();
#if WEBKIT_WITH_GEOLOCATION
    std::atomic<int> places{0};  ///< that run
    std::atomic<bool> lost{false}, silent{false};
    struct Place final : platform::Location
    {
        std::atomic<bool> stop{false};
        std::atomic<int>& count;
        std::thread thread;
        Place(Devices& d, platform::LocationSink sink) : count(d.places)
        {
            ++count;
            thread = std::thread([this, &d, sink = std::move(sink)] {
                for (double n = 0; !stop; ++n) {
                    GeoPosition p;
                    p.latitude = 52.5 + n, p.longitude = 13.25, p.accuracy = 10, p.heading = 90, p.time = 1000;
                    if (!d.silent)
                        sink(d.lost ? nullptr : &p);
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            });
        }
        ~Place() override
        {
            stop = true;
            thread.join();
            --count;
        }
    };
    std::unique_ptr<platform::Location> openLocation(bool, platform::LocationSink sink) override { return std::make_unique<Place>(*this, std::move(sink)); }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    std::atomic<int> cameras{0}, microphones{0};  ///< that run
    std::atomic<bool> unplug{false}, present{true};

    /// Runs `step` again and again on a thread, until the object goes.
    struct Running final : platform::Capture
    {
        std::atomic<bool> stop{false};
        std::atomic<int>& count;
        std::thread thread;
        Running(std::atomic<int>& c, int milliseconds, std::function<bool()> step) : count(c)
        {
            ++count;
            thread = std::thread([this, milliseconds, step = std::move(step)] {
                auto next = std::chrono::steady_clock::now();
                while (!stop && step())
                    std::this_thread::sleep_until(next += std::chrono::milliseconds(milliseconds));
            });
        }
        ~Running() override
        {
            stop = true;
            thread.join();
            --count;
        }
    };
#endif

    platform::RunLoop& runLoop() override { return base.runLoop(); }
    platform::FontBackend& fonts() override { return base.fonts(); }
    std::shared_ptr<platform::Image> decodeImage(const std::string& data) override { return base.decodeImage(data); }
    bool render(const DisplayList& list, int width, int height, float scale, platform::Bitmap& out) override { return base.render(list, width, height, scale, out); }
    std::string genericFamily(std::string_view generic) override { return base.genericFamily(generic); }
    std::unique_ptr<platform::Canvas> createCanvas(int width, int height) override { return base.createCanvas(width, height); }
#if WEBKIT_WITH_MEDIA_CAPTURE
    std::shared_ptr<platform::Image> createImage(const platform::VideoFrame& frame) override { return base.createImage(frame); }
#endif
#if WEBKIT_WITH_WEBRTC
    std::unique_ptr<platform::VideoEncoder> createVideoEncoder(int width, int height, int bitrate) override { return base.createVideoEncoder(width, height, bitrate); }
    std::unique_ptr<platform::VideoDecoder> createVideoDecoder() override { return base.createVideoDecoder(); }
    std::unique_ptr<platform::SoundDecoder> createSoundDecoder() override { return base.createSoundDecoder(); }
#endif

#if WEBKIT_WITH_MEDIA_CAPTURE
    std::vector<platform::CaptureDevice> captureDevices() override
    {
        if (!present)
            return {};
        return {{false, "mic", "Test microphone"}, {true, "front", "Test camera"}, {true, "back", "Second camera"}};
    }
    /// A camera whose left half is dark and whose right half is bright red ("front") or blue.
    std::unique_ptr<platform::Capture> openCamera(const std::string& id, int width, int height, double rate, platform::VideoSink sink) override
    {
        return std::make_unique<Running>(cameras, int(1000 / rate), [this, id, width, height, sink = std::move(sink)] {
            if (unplug) {
                sink(nullptr);
                return false;
            }
            auto f = std::make_shared<platform::VideoFrame>();
            f->width = width & ~1, f->height = height & ~1;
            f->data.assign(std::size_t(f->width) * f->height * 3 / 2, 16);
            for (int y = 0; y < f->height * 3 / 2; ++y)
                for (int x = 0; x < f->width; ++x) {
                    const bool right = x >= f->width / 2, front = id == "front";
                    std::uint8_t& v = f->data[std::size_t(y) * f->width + x];
                    if (y < f->height)
                        v = right ? front ? 81 : 41 : 16;
                    else
                        v = !right ? 128 : x % 2 ? front ? 240 : 110 : front ? 90 : 240;
                }
            sink(std::move(f));
            return true;
        });
    }
    /// A tone of 1000 Hz.
    std::unique_ptr<platform::Capture> openMicrophone(const std::string&, platform::SoundSink sink) override
    {
        return std::make_unique<Running>(microphones, 10, [at = 0, sink = std::move(sink)]() mutable {
            float stereo[960];
            for (int i = 0; i < 480; ++i, ++at)
                stereo[2 * i] = stereo[2 * i + 1] = 0.5f * float(std::sin(at * 2 * 3.14159265358979 * 1000 / 48000));
            sink(stereo, 480);
            return true;
        });
    }
#endif
};

inline bool runUntil(const std::function<bool()>& done, int milliseconds = 5000)
{
    platform::RunLoop& loop = platform::defaultPlatform().runLoop();
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < end) {
        loop.addTimer(2, [&] { loop.stop(); });
        loop.run();
    }
    return done();
}

struct Tab : WebViewHost, NavigationDelegate
{
    std::string console;
    int finished = 0;
    WebView view;
    explicit Tab(const WebViewConfiguration& c) : view(c)
    {
        view.host = this;
        view.navigationDelegate = this;
        view.setFrame(400, 300);
    }
    void consoleMessage(WebView&, int, const std::string& text) override { console += text + "\n"; }
    void didFinishNavigation(WebView&, const Navigation&) override { ++finished; }
    bool open(const std::string& url)
    {
        const int before = finished;
        view.load(URLRequest(url));
        return runUntil([&] { return finished > before; });
    }
    std::string run(const std::string& js)
    {
        bool done = false;
        std::string out;
        view.evaluateJavaScript(js, [&](const std::string& result, const Error* error) {
            out = error ? "error: " + error->description : result.size() > 1 && result.front() == '"' ? result.substr(1, result.size() - 2) : result;
            done = true;
        });
        runUntil([&] { return done; });
        return out;
    }
    /// The value of the expression, also of a promise, as text.
    std::string eval(const std::string& source, int milliseconds = 5000)
    {
        run("delete globalThis.__value; (async () => { try { globalThis.__value = String(await (" + source + ")); } catch (e) { globalThis.__value = 'error: ' + e; } })(); 0");
        runUntil([&] { return run("'__value' in globalThis") == "true"; }, milliseconds);
        return run("globalThis.__value");
    }
};

}  // namespace test
