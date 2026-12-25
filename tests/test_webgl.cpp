// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebGL: the checks of data/webgl.html, and the canvas in the page. With arguments: the page of that URL
// instead, and the most seconds for it; the page sets `done`, and `failures` has its errors.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct Console final : WebViewHost
{
    void consoleMessage(WebView&, int, const std::string& text) override { std::printf("%s\n", text.c_str()), std::fflush(stdout); }
};

std::string pixel(const platform::Bitmap& b, int x, int y)
{
    const std::uint8_t* p = &b.pixels[(std::size_t(y) * std::size_t(b.width) + std::size_t(x)) * 4];
    return std::to_string(p[0]) + "," + std::to_string(p[1]) + "," + std::to_string(p[2]);
}

}  // namespace

int main(int argc, char** argv)
{
    platform::RunLoop& loop = platform::defaultPlatform().runLoop();
    const auto runUntil = [&](const std::function<bool()>& done, int seconds) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (!done() && std::chrono::steady_clock::now() < end) {
            loop.addTimer(5, [&] { loop.stop(); });
            loop.run();
        }
    };
    WebView view;
    Console console;
    view.host = &console;
    view.setFrame(200, 150);
    view.load(URLRequest(argc > 1 ? argv[1] : "file:///" WEBKIT_TEST_DATA "/webgl.html"));
    const auto eval = [&](const std::string& js) {
        std::string out;
        view.evaluateJavaScript(js, [&](const std::string& result, const Error* error) { out = error ? "error: " + error->description : result; });
        runUntil([&] { return !out.empty(); }, 5);
        return out;
    };
    runUntil([&] { return eval("typeof done !== 'undefined' && done") == "true"; }, argc > 2 ? std::atoi(argv[2]) : 20);
    CHECK_EQ(eval("done"), "true");
    CHECK_EQ(eval("failures.join('\\n')"), "\"\"");
    if (argc > 1)
        return check::finish("webgl");
    CHECK_EQ(eval("checks > 80"), "true");
    CHECK_EQ(eval("lostEvents"), "\"lost restored false\"");

    SnapshotConfiguration whole;
    platform::Bitmap shot;
    view.takeSnapshot(whole, [&](const platform::Bitmap* bitmap, const Error*) {
        if (bitmap)
            shot = *bitmap;
    });
    CHECK(shot.width >= 200);
    if (shot.width >= 200) {
        const int scale = shot.width / 200;
        CHECK_EQ(pixel(shot, 30 * scale, 5 * scale), "255,0,0");
        CHECK_EQ(pixel(shot, 30 * scale, 35 * scale), "0,0,255");
        CHECK_EQ(pixel(shot, 100 * scale, 35 * scale), "255,255,255");
    }
    return check::finish("webgl");
}
