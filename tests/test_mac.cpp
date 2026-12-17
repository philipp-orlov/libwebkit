// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The macOS platform: Core Text metrics, an ImageIO image, and snapshots drawn by Core Graphics.

#include <chrono>

#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct Done final : NavigationDelegate
{
    bool finished = false;
    void didFinishNavigation(WebView&, const Navigation&) override { finished = true; }
};

void runUntil(platform::RunLoop& loop, const std::function<bool()>& done)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done() && std::chrono::steady_clock::now() < end) {
        loop.addTimer(5, [&] { loop.stop(); });
        loop.run();
    }
}

/// The pixel at x, y (in pixels) as "r,g,b".
std::string pixel(const platform::Bitmap& b, int x, int y)
{
    const std::uint8_t* p = &b.pixels[(std::size_t(y) * std::size_t(b.width) + std::size_t(x)) * 4];
    return std::to_string(p[0]) + "," + std::to_string(p[1]) + "," + std::to_string(p[2]);
}

}  // namespace

int main()
{
    platform::Platform& mac = platform::defaultPlatform();

    // Fonts: real metrics, and a bold face wider than the regular one.
    platform::FontDescription regular;
    regular.family = "Helvetica";
    regular.size = 16;
    platform::FontDescription bold = regular;
    bold.weight = 700;
    platform::Font* r = mac.fonts().font(regular);
    platform::Font* b = mac.fonts().font(bold);
    CHECK(r->metrics.ascent > 10 && r->metrics.ascent < 16);
    CHECK(r->measure("Hello, world") > 60 && r->measure("Hello, world") < 120);
    CHECK(b->measure("Hello, world") > r->measure("Hello, world"));
    CHECK(mac.fonts().font(regular) == r);
    CHECK(r->offsetForX("abc", 0.1f) == 0);
    CHECK(r->offsetForX("abc", 1000) == 3);

    // An image: a 1 x 1 PNG.
    static const unsigned char kPng[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44,
                                         0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90,
                                         0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08, 0xD7, 0x63, 0xF8,
                                         0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D, 0xB0, 0x00, 0x00, 0x00,
                                         0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    auto image = mac.decodeImage(std::string(reinterpret_cast<const char*>(kPng), sizeof(kPng)));
    CHECK(image && image->width == 1 && image->height == 1);
    CHECK(!mac.decodeImage("not an image"));

    // A snapshot of a page: the boxes are where layout put them, in their colors, at device scale 2.
    WebViewConfiguration cfg;
    cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
    WebView view(cfg);
    Done done;
    view.navigationDelegate = &done;
    view.setFrame(200, 100);
    view.loadHTMLString("<body style='margin:0;background:#fff'>"
                        "<div style='width:50px;height:50px;background:rgb(255,0,0)'></div>"
                        "<div style='position:absolute;left:100px;top:0;width:50px;height:50px;border-radius:25px;"
                        "background:linear-gradient(to right, rgb(0,0,255), rgb(0,0,255))'></div>"
                        "<p style='position:absolute;left:0;top:60px;margin:0;font:20px Helvetica;color:#000'>Text</p>"
                        "<i style='position:absolute;left:160px;top:0;width:30px;height:30px;background:red;"
                        "-webkit-mask-image:url(icon.svg)'></i>",
                        "about:blank");
    runUntil(mac.runLoop(), [&] { return done.finished; });
    CHECK(done.finished);
    platform::Bitmap shot;
    bool ok = false;
    SnapshotConfiguration whole;
    whole.snapshotWidth = 400;
    view.takeSnapshot(whole, [&](const platform::Bitmap* bitmap, const Error* error) {
        ok = bitmap && !error;
        if (bitmap)
            shot = *bitmap;
    });
    CHECK(ok);
    CHECK(shot.width == 400 && shot.height == 200);
    if (shot.width == 400 && shot.height == 200) {
        CHECK_EQ(pixel(shot, 50, 50), "255,0,0");      // in the red box
        CHECK_EQ(pixel(shot, 150, 50), "255,255,255"); // beside it
        CHECK_EQ(pixel(shot, 250, 50), "0,0,255");     // the middle of the circle
        CHECK_EQ(pixel(shot, 202, 2), "255,255,255");  // its rounded corner
        CHECK_EQ(pixel(shot, 350, 30), "255,255,255"); // a masked box: no mask is drawn, so no background either
        // Some dark pixels where the text is.
        int dark = 0;
        for (int y = 120; y < 170; ++y)
            for (int x = 0; x < 100; ++x)
                dark += shot.pixels[(std::size_t(y) * 400 + std::size_t(x)) * 4] < 100;
        CHECK(dark > 50);
    }

    // A part of the view.
    SnapshotConfiguration part;
    part.x = 100;
    part.width = 50;
    part.height = 50;
    view.takeSnapshot(part, [&](const platform::Bitmap* bitmap, const Error*) {
        CHECK(bitmap && bitmap->width == 50 && bitmap->height == 50);
        if (bitmap && bitmap->width == 50)
            CHECK_EQ(pixel(*bitmap, 25, 25), "0,0,255");
    });
    return check::finish("mac");
}
