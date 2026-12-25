// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The macOS platform: Core Text metrics, an ImageIO image, and snapshots drawn by Core Graphics.

#include <chrono>
#include <fstream>
#include <iterator>

#include <mutex>
#include <thread>

#include <CoreGraphics/CoreGraphics.h>
#include <unistd.h>

#include <http/server.hpp>

#include "platform/webm.hpp"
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
    // The line of a font is as high as in Safari: whole px, and Helvetica, Times and Courier have 15% more ascent.
    CHECK(r->metrics.lineSpacing() == 18);
    platform::FontDescription menlo = regular;
    menlo.family = "Menlo";
    CHECK(mac.fonts().font(menlo)->metrics.lineSpacing() == 19);
    CHECK(r->offsetForX("abc", 0.1f) == 0);
    CHECK(r->offsetForX("abc", 1000) == 3);
    // font-size: 0: the text has no size.
    platform::FontDescription none = regular;
    none.size = 0;
    CHECK(mac.fonts().font(none)->measure("1") == 0 && mac.fonts().font(none)->metrics.ascent == 0);

    // A family in parts by unicode-range: Latin text takes the Latin part, wherever it is in the list.
    auto file = [](const char* path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string courier = file("/System/Library/Fonts/Supplemental/Courier New.ttf");
    const std::string arial = file("/System/Library/Fonts/Supplemental/Arial.ttf");
    CHECK(mac.fonts().registerFont("Parts", 400, false, courier, {{0x400, 0x4FF}}));
    CHECK(mac.fonts().registerFont("Parts", 400, false, arial, {{0, 0xFF}}));
    CHECK(mac.fonts().registerFont("Arial only", 400, false, arial, {}));
    platform::FontDescription parts = regular;
    parts.family = "Parts";
    platform::FontDescription arialOnly = regular;
    arialOnly.family = "Arial only";
    CHECK(mac.fonts().font(parts)->measure("Wiiiii") == mac.fonts().font(arialOnly)->measure("Wiiiii"));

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
    // Into memory of the caller (a content process draws into shared memory): the pixels of the snapshot, premultiplied
    // B, G, R, A, in rows with padding.
    {
        const int w = 400, h = 200;
        const std::size_t stride = w * 4 + 64;
        std::vector<std::uint8_t> memory(stride * h, 0x55);
        const auto at = [&](int x, int y) {
            const std::uint8_t* p = &memory[std::size_t(y) * stride + std::size_t(x) * 4];
            return std::to_string(p[2]) + "," + std::to_string(p[1]) + "," + std::to_string(p[0]) + "," + std::to_string(p[3]);
        };
        CHECK(mac.renderInto(view.displayList(), memory.data(), w, h, stride, 2, {}));
        int differ = 0;
        for (int y = 0; y < h && shot.width == w; ++y)
            for (int x = 0; x < w; ++x)
                for (int k = 0; k < 4; ++k)
                    differ += memory[std::size_t(y) * stride + std::size_t(x) * 4 + std::size_t(k == 3 ? 3 : 2 - k)] !=
                              shot.pixels[(std::size_t(y) * w + std::size_t(x)) * 4 + std::size_t(k)];
        CHECK(differ == 0);
        CHECK(memory[w * 4] == 0x55);  // (the padding)
        // A part: the pixels outside it stay.
        std::fill(memory.begin(), memory.end(), 0x55);
        CHECK(mac.renderInto(view.displayList(), memory.data(), w, h, stride, 2, {platform::PixelRect{0, 0, 100, 100}, platform::PixelRect{240, 40, 20, 20}}));
        CHECK_EQ(at(50, 50), "255,0,0,255");
        CHECK_EQ(at(150, 50), "85,85,85,85");
        CHECK_EQ(at(250, 50), "0,0,255,255");
        CHECK_EQ(at(239, 50), "85,85,85,85");
        CHECK(!mac.renderInto(view.displayList(), memory.data(), w, h, w * 4 - 4, 2, {}));
    }
    // A bold that the family does not have is the regular glyph with more ink: the stem of an "l" is full, and wider.
    {
        auto stem = [&](const char* weight) {
            WebView page(cfg);
            Done loaded;
            page.navigationDelegate = &loaded;
            page.setFrame(200, 200);
            page.loadHTMLString(std::string("<body style='margin:0;background:#fff'><p style='margin:0;font:") + weight +
                                    " 200px/200px \"Arial only\";color:#000'>l</p>",
                                "about:blank");
            runUntil(mac.runLoop(), [&] { return loaded.finished; });
            int first = -1, last = -1, darkPixels = 0;
            SnapshotConfiguration all;
            all.snapshotWidth = 200;
            page.takeSnapshot(all, [&](const platform::Bitmap* bitmap, const Error*) {
                if (!bitmap || bitmap->width != 200)
                    return;
                for (int x = 0; x < 200; ++x) {
                    if (bitmap->pixels[(std::size_t(100) * 200 + std::size_t(x)) * 4] < 100) {
                        first = first < 0 ? x : first;
                        last = x;
                        ++darkPixels;
                    }
                }
            });
            // (the width of the stem; 0 when it has a hole)
            return darkPixels > 0 && darkPixels == last - first + 1 ? darkPixels : 0;
        };
        const int regularStem = stem("400"), boldStem = stem("700");
        CHECK(regularStem > 10);
        CHECK(boldStem > regularStem + 4);
    }
    // An italic made by a slant (a family with no italic face) leans to the right: the top of an "l" is right of its foot.
    {
        WebView slanted(cfg);
        Done slantedDone;
        slanted.navigationDelegate = &slantedDone;
        slanted.setFrame(100, 100);
        slanted.loadHTMLString("<body style='margin:0;background:#fff'><p style=\"margin:0 0 0 30px;font:italic 80px/100px 'Arial only';color:#000\">l</p>",
                               "about:blank");
        runUntil(mac.runLoop(), [&] { return slantedDone.finished; });
        slanted.takeSnapshot({}, [&](const platform::Bitmap* bitmap, const Error*) {
            CHECK(bitmap);
            if (!bitmap)
                return;
            // The mean x of the dark pixels of the first and of the last rows that have some.
            std::vector<double> rows;
            for (int y = 0; y < bitmap->height; ++y) {
                double sum = 0;
                int count = 0;
                for (int x = 0; x < bitmap->width; ++x)
                    if (bitmap->pixels[(std::size_t(y) * std::size_t(bitmap->width) + std::size_t(x)) * 4] < 100) {
                        sum += x;
                        ++count;
                    }
                if (count)
                    rows.push_back(sum / count);
            }
            CHECK(rows.size() > 30);
            if (rows.size() > 30)
                CHECK(rows.front() > rows.back() + 5);
        });
    }

    // Gradients: stops at lengths, a fade to transparent (it keeps the color), a repeating one, and a circle at a place.
    {
        WebView gradients(cfg);
        Done gradientsDone;
        gradients.navigationDelegate = &gradientsDone;
        gradients.setFrame(200, 100);
        gradients.loadHTMLString("<body style='margin:0;background:#000'><style>div { position: absolute; top: 0; width: 50px; height: 50px }</style>"
                                 "<div style='left:0;background:linear-gradient(to right, red 0 20px, blue 20px)'></div>"
                                 "<div style='left:50px;background:linear-gradient(to right, white, transparent)'></div>"
                                 "<div style='left:100px;background:repeating-linear-gradient(to right, red 0 10px, blue 10px 20px)'></div>"
                                 "<div style='left:150px;background:radial-gradient(circle 10px at 10px 10px, red, red 99%, blue 99%)'></div>",
                                 "about:blank");
        runUntil(mac.runLoop(), [&] { return gradientsDone.finished; });
        SnapshotConfiguration twice;
        twice.snapshotWidth = 400;
        gradients.takeSnapshot(twice, [&](const platform::Bitmap* bitmap, const Error*) {
            CHECK(bitmap && bitmap->width == 400);
            if (!bitmap || bitmap->width != 400)
                return;
            CHECK_EQ(pixel(*bitmap, 20, 50) + " " + pixel(*bitmap, 60, 50), "255,0,0 0,0,255");
            CHECK(bitmap->pixels[(std::size_t(50) * 400 + 150) * 4] > 110);  // half of white over black
            CHECK_EQ(pixel(*bitmap, 290, 50) + " " + pixel(*bitmap, 310, 50), "255,0,0 0,0,255");
            CHECK_EQ(pixel(*bitmap, 320, 20) + " " + pixel(*bitmap, 350, 50), "255,0,0 0,0,255");
        });
    }

    // SVG: shapes in a viewBox, currentColor, a <use> of a symbol in a hidden sprite, an SVG file as an <img>, a
    // gradient and an arc.
    WebView svgView(cfg);
    Done svgDone;
    svgView.navigationDelegate = &svgDone;
    svgView.setFrame(200, 100);
    svgView.loadHTMLString(
        "<body style='margin:0;background:#fff;color:rgb(0,0,255)'>"
        "<svg style='display:none'><symbol id='s' viewBox='0 0 2 2'><path d='M0 0h2v2H0z'/></symbol></svg>"
        "<svg style='position:absolute;left:0;top:0' width='40' height='40' viewBox='0 0 10 10'>"
        "<rect width='5' height='10' fill='rgb(0,128,0)'/><circle cx='7.5' cy='5' r='2' fill='currentColor'/></svg>"
        "<svg style='position:absolute;left:50px;top:0' width='20' height='20' fill='rgb(255,0,255)'><use href='#s'/></svg>"
        "<img style='position:absolute;left:80px;top:0' src=\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' "
        "viewBox='0 0 4 2' width='40'><style>.o{fill:rgb(255,165,0)}</style><rect class='o' width='4' height='2'/></svg>\">"
        "<svg style='position:absolute;left:0;top:50px' width='100' height='20'><defs><linearGradient id='g'>"
        "<stop offset='0' stop-color='rgb(255,0,0)'/><stop offset='1' stop-color='rgb(0,0,255)'/></linearGradient></defs>"
        "<rect width='100' height='20' fill='url(#g)'/></svg>"
        "<svg style='position:absolute;left:120px;top:50px' width='40' height='40'>"
        "<path d='M0 20 A20 20 0 0 1 40 20 Z' fill='rgb(0,0,0)' stroke='rgb(0,128,0)' stroke-width='4'/></svg>"
        "<i style='position:absolute;left:164px;top:0;width:32px;height:16px;background:rgb(255,0,0);"
        "-webkit-mask:url(\"data:image/svg+xml,<svg xmlns=%27http://www.w3.org/2000/svg%27 viewBox=%270 0 2 1%27>"
        "<rect width=%271%27 height=%271%27/></svg>\") no-repeat center / contain'></i>"
        "<i style='position:absolute;left:164px;top:20px;width:32px;height:16px;background:rgb(0,0,255);"
        "mask-image:linear-gradient(black, transparent)'></i>"
        "<svg style='position:absolute;left:0;top:75px' width='100' height='25'><defs>"
        "<filter id='fm'><feColorMatrix values='0 0 1 0 0  0 0 0 0 0  0 0 0 0 0  0 0 0 1 0'/></filter>"
        "<filter id='fo' x='0' y='0' width='4' height='1'><feOffset dx='20'/></filter>"
        "<filter id='fb' x='-1' y='-1' width='3' height='3'><feGaussianBlur stdDeviation='2'/></filter></defs>"
        "<rect x='10' y='5' width='20' height='10' fill='rgb(0,0,255)' filter='url(#fm)'/>"
        "<rect x='40' y='5' width='10' height='10' fill='rgb(0,128,0)' filter='url(#fo)'/>"
        "<rect x='80' y='5' width='10' height='10' fill='rgb(0,0,0)' filter='url(#fb)'/>"
        "<rect x='10' y='18' width='20' height='5' fill='rgb(0,0,255)' filter='url(#none)'/></svg>",
        "about:blank");
    runUntil(mac.runLoop(), [&] { return svgDone.finished; });
    platform::Bitmap svgShot;
    SnapshotConfiguration one;
    one.snapshotWidth = 200;
    // The first paint starts the loads of mask and background images.
    svgView.takeSnapshot(one, [](const platform::Bitmap*, const Error*) {});
    const auto settle = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    runUntil(mac.runLoop(), [&] { return std::chrono::steady_clock::now() > settle; });
    svgView.takeSnapshot(one, [&](const platform::Bitmap* bitmap, const Error*) {
        if (bitmap)
            svgShot = *bitmap;
    });
    CHECK(svgShot.width == 200 && svgShot.height == 100);
    if (svgShot.width == 200 && svgShot.height == 100) {
        CHECK_EQ(pixel(svgShot, 10, 20), "0,128,0");       // the rect: the left half of the viewBox
        CHECK_EQ(pixel(svgShot, 30, 20), "0,0,255");       // the circle in currentColor
        CHECK_EQ(pixel(svgShot, 30, 4), "255,255,255");    // above the circle
        CHECK_EQ(pixel(svgShot, 60, 10), "255,0,255");     // the symbol, filled by the <use>'s svg
        CHECK_EQ(pixel(svgShot, 100, 10), "255,165,0");    // the image: its own <style>
        CHECK_EQ(pixel(svgShot, 100, 25), "255,255,255");  // 40 x 20 from its viewBox
        // The gradient: red at the left end, blue at the right end.
        auto channel = [&](int x, int y, int c) { return int(svgShot.pixels[(std::size_t(y) * 200 + std::size_t(x)) * 4 + std::size_t(c)]); };
        CHECK(channel(2, 60, 0) > 240 && channel(2, 60, 2) < 15);
        CHECK(channel(97, 60, 0) < 15 && channel(97, 60, 2) > 240);
        CHECK(channel(50, 60, 0) > 100 && channel(50, 60, 0) < 155 && channel(50, 60, 1) == 0);
        CHECK_EQ(pixel(svgShot, 140, 62), "0,0,0");        // in the half disk
        CHECK_EQ(pixel(svgShot, 140, 80), "255,255,255");  // below its flat side
        CHECK_EQ(pixel(svgShot, 140, 51), "0,128,0");      // its stroke at the top
        CHECK_EQ(pixel(svgShot, 170, 8), "255,0,0");       // a color under an SVG mask: the left half has the shape
        CHECK_EQ(pixel(svgShot, 190, 8), "255,255,255");   // the right half does not
        // Filters: a color matrix makes blue into red; an offset moves the box; a blur spreads it.
        CHECK_EQ(pixel(svgShot, 20, 85), "255,0,0");
        CHECK_EQ(pixel(svgShot, 45, 85), "255,255,255");
        CHECK(channel(65, 85, 0) <= 1 && std::abs(channel(65, 85, 1) - 128) <= 1 && channel(65, 85, 2) <= 1);
        CHECK(channel(81, 85, 0) > 20 && channel(81, 85, 0) < 235);  // (in the box at its edge: lighter than black)
        CHECK(channel(77, 85, 0) > 60 && channel(77, 85, 0) < 250);  // (3 px outside the box: darker than white)
        CHECK_EQ(pixel(svgShot, 99, 99), "255,255,255");
        CHECK_EQ(pixel(svgShot, 20, 95), "255,255,255");   // a filter that is not there: the box does not show
        // A gradient mask that fades to nothing: about half of the background shows in its middle.
        CHECK(channel(180, 28, 2) == 255 && channel(180, 28, 0) > 100 && channel(180, 28, 0) < 160);
    }
    // Mask layers on each other (mask-composite): a ring (exclude, and -webkit-mask-composite: xor), the part that two
    // layers share (intersect), and the part of the top layer that the other one does not cover (subtract).
    WebView maskView(cfg);
    Done maskDone;
    maskView.navigationDelegate = &maskDone;
    maskView.setFrame(200, 100);
    maskView.loadHTMLString("<style>body{margin:0} i{position:absolute;top:0;width:40px;height:20px;padding:5px;background:rgb(0,128,0)}"
                            "#a{left:0;mask:linear-gradient(#000 0 0) content-box,linear-gradient(#000 0 0);mask-composite:exclude}"
                            "#b{left:60px;-webkit-mask:linear-gradient(#000 0 0) content-box,linear-gradient(#000 0 0);-webkit-mask-composite:xor}"
                            "#c,#d{top:40px;padding:0;width:50px;mask:linear-gradient(#000 0 0) no-repeat 0 0 / 30px 100%,"
                            "linear-gradient(#000 0 0) no-repeat 20px 0 / 30px 100%}"
                            "#c{left:0;mask-composite:intersect} #d{left:60px;mask-composite:subtract}"
                            "#e{left:120px;border-radius:15px;mask:linear-gradient(#000 0 0) content-box,linear-gradient(#000 0 0);"
                            "mask-composite:exclude}</style>"
                            "<i id=a></i><i id=b></i><i id=c></i><i id=d></i><i id=e></i>",
                            "about:blank");
    runUntil(mac.runLoop(), [&] { return maskDone.finished; });
    platform::Bitmap maskShot;
    maskView.takeSnapshot(one, [&](const platform::Bitmap* bitmap, const Error*) {
        if (bitmap)
            maskShot = *bitmap;
    });
    CHECK(maskShot.width == 200 && maskShot.height == 100);
    if (maskShot.width == 200 && maskShot.height == 100) {
        CHECK_EQ(pixel(maskShot, 2, 15), "0,128,0");       // a: the ring in the padding
        CHECK_EQ(pixel(maskShot, 25, 15), "255,255,255");  // and nothing in the content box
        CHECK_EQ(pixel(maskShot, 62, 15), "0,128,0");      // b: the same with the -webkit- names
        CHECK_EQ(pixel(maskShot, 85, 15), "255,255,255");
        CHECK_EQ(pixel(maskShot, 10, 50), "255,255,255");  // c: only where both layers are (20 to 30 px)
        CHECK_EQ(pixel(maskShot, 25, 50), "0,128,0");
        CHECK_EQ(pixel(maskShot, 40, 50), "255,255,255");
        CHECK_EQ(pixel(maskShot, 70, 50), "0,128,0");      // d: the top layer (0 to 30 px) without the other one
        CHECK_EQ(pixel(maskShot, 85, 50), "255,255,255");
        CHECK_EQ(pixel(maskShot, 100, 50), "255,255,255");
        // e: a round ring: the corners of the boxes are round, the inner one with the radius less the padding.
        CHECK_EQ(pixel(maskShot, 121, 15), "0,128,0");     // at the middle of the left side
        CHECK_EQ(pixel(maskShot, 122, 2), "255,255,255");  // outside the round corner
        CHECK_EQ(pixel(maskShot, 126, 6), "0,128,0");      // in the ring at the corner
        CHECK_EQ(pixel(maskShot, 140, 15), "255,255,255"); // in the content box
    }
    // SVG text (its anchor and baseline), a dashed stroke, and the shape at a point.
    WebView textView(cfg);
    Done textDone;
    textView.navigationDelegate = &textDone;
    textView.setFrame(200, 100);
    textView.loadHTMLString(
        "<body style='margin:0;background:#fff'><svg id='s' width='200' height='100' style='display:block'>"
        "<text id='t' x='100' y='50' font-size='40' font-family='Helvetica' text-anchor='middle' dominant-baseline='central' "
        "fill='rgb(255,0,0)'>HH<tspan id='n' fill='rgb(0,128,0)'>H</tspan></text>"
        "<line x1='0' x2='200' y1='90' y2='90' stroke='rgb(0,0,255)' stroke-width='4' stroke-dasharray='20 20'/>"
        "<line x1='0' x2='40' y1='50' y2='50' stroke='rgb(128,0,128)' style='stroke-width:10%'/>"
        "<rect id='z' x='150' y='0' width='40' height='20' fill='transparent'/>"
        "<circle id='c' cx='20' cy='20' r='10' fill='rgb(0,128,0)' style='pointer-events:none'/>"
        "<path id='p' d='M60 5h20v10h-20z' fill='none' stroke='rgb(0,0,0)' stroke-width='4'/></svg>",
        "about:blank");
    runUntil(mac.runLoop(), [&] { return textDone.finished; });
    platform::Bitmap textShot;
    textView.takeSnapshot(one, [&](const platform::Bitmap* bitmap, const Error*) {
        if (bitmap)
            textShot = *bitmap;
    });
    CHECK(textShot.width == 200 && textShot.height == 100);
    if (textShot.width == 200 && textShot.height == 100) {
        // The pixels of one color in a rectangle.
        auto count = [&](int x0, int x1, int y0, int y1, const char* color) {
            int n = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x)
                    n += pixel(textShot, x, y) == color;
            return n;
        };
        CHECK(count(50, 100, 30, 66, "255,0,0") > 100);    // text-anchor: middle: the red letters are left of x
        CHECK(count(118, 150, 30, 66, "0,128,0") > 50);    // the <tspan>, in its own fill, ends the text
        CHECK(count(150, 200, 22, 86, "0,128,0") == 0);    // nothing right of the centered text
        CHECK(count(0, 200, 68, 86, "255,0,0") == 0);      // dominant-baseline: central: no letter hangs below y
        CHECK(count(50, 100, 34, 50, "255,0,0") > 20);     // letters above y
        CHECK(count(50, 100, 50, 66, "255,0,0") > 20);     // and below
        CHECK_EQ(pixel(textShot, 10, 90), "0,0,255");      // a dash
        CHECK_EQ(pixel(textShot, 30, 90), "255,255,255");  // a gap
        CHECK_EQ(pixel(textShot, 50, 90), "0,0,255");
        // stroke-width: 10% of the diagonal of the viewport (158 / 10: from y 42 to y 58).
        CHECK_EQ(pixel(textShot, 20, 44), "128,0,128");
        CHECK_EQ(pixel(textShot, 20, 56), "128,0,128");
        CHECK_EQ(pixel(textShot, 20, 39), "255,255,255");
    }
    std::string hits;
    textView.evaluateJavaScript("[[160, 10], [20, 20], [100, 50], [130, 50], [5, 60], [61, 10], [70, 10]].map(p => document.elementFromPoint(p[0], p[1]).id).join()",
                                [&](const std::string& result, const Error* error) {
                                    hits = error ? "error: " + error->description : result;
                                });
    runUntil(mac.runLoop(), [&] { return !hits.empty(); });
    // A transparent fill takes the point; pointer-events: none does not; the text and its <tspan>; the <svg> itself;
    // a stroke; and the inside of a shape without a fill does not.
    CHECK_EQ(hits, "\"z,s,t,n,s,p,s\"");
    // An image that arrives after a layout: the next layout has its size (the styles stay).
    WebView imgView(cfg);
    Done imgDone;
    imgView.navigationDelegate = &imgDone;
    imgView.setFrame(200, 100);
    imgView.loadHTMLString("<body style='margin:0'><img id=i src=\"data:image/svg+xml,<svg xmlns=%27http://www.w3.org/2000/svg%27 "
                           "width=%2730%27 height=%2720%27></svg>\"><script>window.before = document.getElementById('i').offsetWidth</script>",
                           "about:blank");
    runUntil(mac.runLoop(), [&] { return imgDone.finished; });
    std::string sizes;
    imgView.evaluateJavaScript("const i = document.getElementById('i'); before + ' ' + i.offsetWidth + 'x' + i.offsetHeight",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(mac.runLoop(), [&] { return !sizes.empty(); });
    CHECK_EQ(sizes, "\"0 30x20\"");
    // The ch and ex units are of the element's font: the advance of "0" and the x-height.
    sizes.clear();
    imgView.evaluateJavaScript("document.body.insertAdjacentHTML('beforeend', '<div id=ch style=\"font:20px Menlo;width:10ch;height:10ex\"></div>');"
                               "const c = document.getElementById('ch').getBoundingClientRect(); c.width.toFixed(1) + 'x' + c.height.toFixed(1)",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(mac.runLoop(), [&] { return !sizes.empty(); });
    CHECK_EQ(sizes, "\"120.4x109.4\"");
    // A new source: the next layout has the new size.
    sizes.clear();
    imgView.evaluateJavaScript("document.getElementById('i').src = \"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' "
                               "width='50' height='10'></svg>\"; 0",
                               [&](const std::string&, const Error*) {});
    const auto later = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    runUntil(mac.runLoop(), [&] { return std::chrono::steady_clock::now() > later; });
    imgView.evaluateJavaScript("const j = document.getElementById('i'); j.offsetWidth + 'x' + j.offsetHeight",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(mac.runLoop(), [&] { return !sizes.empty(); });
    CHECK_EQ(sizes, "\"50x10\"");
    // A canvas: its drawing is painted at its CSS size (here 2 x its bitmap, at device scale 2: 4 pixels for 1).
    WebView canvasView(cfg);
    Done canvasDone;
    canvasView.navigationDelegate = &canvasDone;
    canvasView.setFrame(200, 100);
    canvasView.loadHTMLString(
        "<body style='margin:0;background:#fff'><canvas id=c width=100 height=50 style='width:200px;height:100px'></canvas><script>"
        "const x = document.getElementById('c').getContext('2d');"
        "x.fillStyle = 'rgb(255,0,0)'; x.fillRect(0, 0, 20, 20); x.clearRect(5, 5, 4, 4);"
        "x.fillStyle = 'rgb(0,0,255)'; x.beginPath(); x.arc(40, 10, 8, 0, Math.PI * 2); x.fill();"
        "const g = x.createLinearGradient(50, 0, 70, 0); g.addColorStop(0, 'rgb(0,255,0)'); g.addColorStop(1, 'rgb(0,255,0)');"
        "x.fillStyle = g; x.fillRect(50, 0, 20, 20);"
        "const o = document.createElement('canvas'); o.width = o.height = 10; const y = o.getContext('2d');"
        "y.fillStyle = 'rgb(255,0,255)'; y.fillRect(0, 0, 10, 10); x.drawImage(o, 0, 30, 20, 20);"
        "const d = x.createImageData(10, 10); for (let i = 0; i < d.data.length; i += 4) { d.data[i + 1] = 128; d.data[i + 3] = 255; }"
        "x.putImageData(d, 30, 30);"
        "x.strokeStyle = 'rgb(0,0,0)'; x.lineWidth = 4; x.strokeRect(60, 30, 20, 15);"
        "window.read = String(x.getImageData(10, 10, 1, 1).data) + ' ' + String(x.getImageData(35, 35, 1, 1).data) + ' '"
        " + document.getElementById('c').toDataURL().slice(0, 30);"
        "</script>",
        "about:blank");
    runUntil(mac.runLoop(), [&] { return canvasDone.finished; });
    std::string read;
    canvasView.evaluateJavaScript("read", [&](const std::string& result, const Error* error) {
        read = error ? "error: " + error->description : result;
    });
    runUntil(mac.runLoop(), [&] { return !read.empty(); });
    CHECK_EQ(read, "\"255,0,0,255 0,128,0,255 data:image/png;base64,iVBORw0K\"");
    platform::Bitmap canvasShot;
    canvasView.takeSnapshot(whole, [&](const platform::Bitmap* bitmap, const Error*) {
        if (bitmap)
            canvasShot = *bitmap;
    });
    CHECK(canvasShot.width == 400 && canvasShot.height == 200);
    if (canvasShot.width == 400 && canvasShot.height == 200) {
        CHECK_EQ(pixel(canvasShot, 40, 60), "255,0,0");      // fillRect
        CHECK_EQ(pixel(canvasShot, 28, 28), "255,255,255");  // clearRect: the page shows through
        CHECK_EQ(pixel(canvasShot, 160, 40), "0,0,255");     // the arc
        CHECK_EQ(pixel(canvasShot, 240, 40), "0,255,0");     // the gradient
        CHECK_EQ(pixel(canvasShot, 40, 160), "255,0,255");   // another canvas, drawn with drawImage
        CHECK_EQ(pixel(canvasShot, 140, 140), "0,128,0");    // putImageData
        CHECK_EQ(pixel(canvasShot, 240, 152), "0,0,0");      // the stroke of strokeRect
        CHECK_EQ(pixel(canvasShot, 280, 152), "255,255,255");
    }
    // A video: the player of the system loads the file (2 s, 160 x 120: red for 1 s, then blue). The element takes the
    // size and the duration, plays to the end with its events, and the snapshot shows the frame of the time.
    {
        WebView videoView(cfg);
        Done videoDone;
        videoView.navigationDelegate = &videoDone;
        videoView.setFrame(200, 150);
        videoView.loadHTMLString(
            "<body style='margin:0;background:#fff'><video id=v muted src='file://" WEBKIT_TEST_DATA "/red-blue.mp4'></video><script>"
            "const v = document.getElementById('v'); window.log = [];"
            "for (const t of ['loadedmetadata', 'canplay', 'play', 'playing', 'seeked', 'pause', 'ended']) v.addEventListener(t, () => log.push(t));"
            "</script>",
            "about:blank");
        runUntil(mac.runLoop(), [&] { return videoDone.finished; });
        auto eval = [&](const char* js) {
            std::string out;
            videoView.evaluateJavaScript(js, [&](const std::string& result, const Error* error) {
                out = error ? "error: " + error->description : result;
            });
            runUntil(mac.runLoop(), [&] { return !out.empty(); });
            return out;
        };
        auto shot = [&](int x, int y) {
            platform::Bitmap bitmap;
            videoView.takeSnapshot(whole, [&](const platform::Bitmap* b, const Error*) {
                if (b)
                    bitmap = *b;
            });
            // (The codec does not keep the colors to the last bit: which of red and blue is the strong one.)
            if (bitmap.width != 400)
                return std::string("no picture");
            const std::uint8_t* p = &bitmap.pixels[(std::size_t(y) * std::size_t(bitmap.width) + std::size_t(x)) * 4];
            return std::string(p[0] > 180 && p[2] < 80 ? "red" : p[2] > 180 && p[0] < 80 ? "blue" : p[0] > 240 && p[2] > 240 ? "white" : "other");
        };
        runUntil(mac.runLoop(), [&] { return eval("v.readyState") == "4"; });
        CHECK_EQ(eval("[v.readyState, v.duration, v.videoWidth, v.videoHeight, v.offsetWidth, v.offsetHeight, v.paused, v.canPlayType('video/mp4'),"
                      " v.canPlayType('video/x-none'), v.seekable.length].join()"),
                 "\"4,2,160,120,160,120,true,maybe,,1\"");
        runUntil(mac.runLoop(), [&] { return shot(100, 100) == "red"; });
        CHECK_EQ(shot(100, 100), "red");      // the first frame
        CHECK_EQ(shot(360, 100), "white");    // the page next to the video
        // A move in time while the video does not play shows the frame of that time.
        eval("v.currentTime = 1.5; 0");
        runUntil(mac.runLoop(), [&] { return shot(100, 100) == "blue"; });
        CHECK_EQ(shot(100, 100), "blue");
        CHECK_EQ(eval("[v.currentTime, v.paused, v.seeking].join()"), "\"1.5,true,false\"");
        eval("v.currentTime = 0; v.play().then(() => log.push('promise')); 0");
        runUntil(mac.runLoop(), [&] { return eval("v.ended") == "true"; });
        CHECK_EQ(eval("[v.ended, v.paused, v.currentTime].join()"), "\"true,true,2\"");
        CHECK_EQ(eval("log.join()"), "\"loadedmetadata,canplay,seeked,promise,play,playing,seeked,pause,ended\"");
        CHECK_EQ(shot(100, 100), "blue");  // the last frame
        // The page plays sound (the audio indicator of a tab, P7.8): only while an element plays, not muted, with volume.
        struct Sound final : UIDelegate
        {
            std::vector<bool> changes;
            void playingAudioChanged(WebView&, bool playing) override { changes.push_back(playing); }
        } sound;
        videoView.uiDelegate = &sound;
        CHECK(!videoView.isPlayingAudio());
        eval("v.currentTime = 0; v.play(); 0");  // (muted)
        CHECK(!videoView.isPlayingAudio());
        eval("v.muted = false; 0");
        CHECK(videoView.isPlayingAudio());
        eval("v.volume = 0; 0");
        CHECK(!videoView.isPlayingAudio());
        eval("v.volume = 1; 0");
        CHECK(videoView.isPlayingAudio());
        runUntil(mac.runLoop(), [&] { return eval("v.ended") == "true"; });
        CHECK(!videoView.isPlayingAudio());  // (at the end)
        CHECK(sound.changes == std::vector<bool>({true, false, true, false}));
        eval("v.currentTime = 0; v.play(); 0");
        CHECK(videoView.isPlayingAudio());
        eval("v.pause(); 0");
        CHECK(!videoView.isPlayingAudio());
        CHECK(sound.changes.size() == 6);
        videoView.uiDelegate = nullptr;
        // The full screen button of the controls (P7.8): at the right end of the bar of a wide video.
        videoView.setFrame(500, 400);
        eval("v.controls = true; v.style.width = '400px'; v.style.height = '300px'; 0");
        auto press = [&](float x, float y) {
            videoView.mouseMove(x, y, 0);
            videoView.mouseDown(x, y, MouseButton::Left, 1, 0);
            videoView.mouseUp(x, y, MouseButton::Left, 1, 0);
        };
        press(400 - 6 - 32 + 13, 300 - 6 - 15);
        CHECK(videoView.isFullscreen());
        runUntil(mac.runLoop(), [&] { return eval("document.fullscreenElement === v") == "true"; });
        CHECK_EQ(eval("[document.fullscreenElement === v, v.getBoundingClientRect().width, v.paused].join()"), "\"true,500,true\"");
        press(500 - 6 - 32 + 13, 400 - 6 - 15);  // (the button of the video that now covers the view)
        CHECK(!videoView.isFullscreen());
        // A canvas draws the frame of a video; the page cannot read the pixels of a file of another origin.
        CHECK_EQ(eval("const c = document.createElement('canvas'); c.width = c.height = 10; const x = c.getContext('2d');"
                      " x.drawImage(v, 0, 0, 10, 10); try { x.getImageData(5, 5, 1, 1); 'read' } catch (e) { e.name }"),
                 "\"SecurityError\"");
        // A file that is no video: the error event, and play() fails.
        CHECK_EQ(eval("window.bad = ''; const a = new Audio('file:///System/Library/CoreServices/SystemVersion.plist');"
                      " a.onerror = () => { bad += 'error' + a.error.code; }; a.play().then(() => { bad += ' played'; }, e => { bad += ' ' + e.name; }); 0"),
                 "0");
        runUntil(mac.runLoop(), [&] { return eval("bad").find("Error") != std::string::npos; });
        CHECK_EQ(eval("bad"), "\"error4 NotSupportedError\"");
    }
    // A WebM video (VP9, 2 s, 160 x 120: red for 1 s, then blue; made by tests/data/red-blue-webm.swift). The demuxer
    // gets the file in small parts; the player of the engine decodes it with VideoToolbox.
    {
        std::ifstream in(WEBKIT_TEST_DATA "/red-blue.webm", std::ios::binary);
        const std::string webmFile((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        platform::webm::Demuxer demuxer;
        for (std::size_t i = 0; i < webmFile.size(); i += 7)
            CHECK(demuxer.append(std::string_view(webmFile).substr(i, 7)));
        CHECK(demuxer.tracksKnown() && demuxer.video() && demuxer.video()->codec == "V_VP9" && demuxer.video()->width == 160);
        CHECK(demuxer.duration() == 2 && demuxer.frames().size() == 20);
        CHECK(demuxer.frames()[10].time == 1 && demuxer.frames()[10].key && !demuxer.frames()[9].key);
        platform::webm::Demuxer notWebm;
        CHECK(!notWebm.append(std::string_view("\x00\x00\x00\x18" "ftypmp42", 12)));

        WebView videoView(cfg);
        Done videoDone;
        videoView.navigationDelegate = &videoDone;
        videoView.setFrame(200, 150);
        videoView.loadHTMLString(
            "<body style='margin:0;background:#fff'><video id=v muted src='file://" WEBKIT_TEST_DATA "/red-blue.webm'></video><script>"
            "const v = document.getElementById('v'); window.log = [];"
            "for (const t of ['loadedmetadata', 'canplay', 'play', 'playing', 'seeked', 'pause', 'ended']) v.addEventListener(t, () => log.push(t));"
            "</script>",
            "about:blank");
        runUntil(mac.runLoop(), [&] { return videoDone.finished; });
        auto eval = [&](const char* js) {
            std::string out;
            videoView.evaluateJavaScript(js, [&](const std::string& result, const Error* error) {
                out = error ? "error: " + error->description : result;
            });
            runUntil(mac.runLoop(), [&] { return !out.empty(); });
            return out;
        };
        auto shot = [&](int x, int y) {
            platform::Bitmap bitmap;
            videoView.takeSnapshot(whole, [&](const platform::Bitmap* b, const Error*) {
                if (b)
                    bitmap = *b;
            });
            if (bitmap.width != 400)
                return std::string("no picture");
            const std::uint8_t* p = &bitmap.pixels[(std::size_t(y) * std::size_t(bitmap.width) + std::size_t(x)) * 4];
            return std::string(p[0] > 180 && p[2] < 80 ? "red" : p[2] > 180 && p[0] < 80 ? "blue" : p[0] > 240 && p[2] > 240 ? "white" : "other");
        };
        runUntil(mac.runLoop(), [&] { return eval("v.readyState") == "4" || eval("v.error ? 'e' : ''") != "\"\""; });
        CHECK_EQ(eval("[v.readyState, v.duration, v.videoWidth, v.videoHeight, v.paused, v.canPlayType('video/webm'),"
                      " v.canPlayType('video/webm; codecs=\"vp9\"'), v.canPlayType('video/webm; codecs=\"vp09.00.10.08\"'),"
                      " v.canPlayType('video/webm; codecs=\"vp8\"'), v.canPlayType('video/webm; codecs=\"vp9, opus\"'),"
                      " v.canPlayType('audio/webm')].join()"),
                 "\"4,2,160,120,true,maybe,probably,probably,,,\"");
        runUntil(mac.runLoop(), [&] { return shot(100, 100) == "red"; });
        CHECK_EQ(shot(100, 100), "red");  // the first frame
        CHECK_EQ(shot(360, 100), "white");
        eval("v.currentTime = 1.5; 0");  // (a frame after the second keyframe)
        runUntil(mac.runLoop(), [&] { return shot(100, 100) == "blue"; });
        CHECK_EQ(shot(100, 100), "blue");
        eval("v.currentTime = 0.5; 0");  // (back: from the first keyframe)
        runUntil(mac.runLoop(), [&] { return shot(100, 100) == "red"; });
        CHECK_EQ(shot(100, 100), "red");
        eval("v.currentTime = 0; v.play().then(() => log.push('promise')); 0");
        runUntil(mac.runLoop(), [&] { return eval("v.ended") == "true"; });
        CHECK_EQ(eval("[v.ended, v.paused, v.currentTime].join()"), "\"true,true,2\"");
        CHECK_EQ(eval("log.join()"), "\"loadedmetadata,canplay,seeked,seeked,promise,play,playing,seeked,pause,ended\"");
        CHECK_EQ(shot(100, 100), "blue");  // the last frame
    }
    {
        // A video from a server goes through the loader of the engine: the server gets byte ranges with the headers of
        // the engine (Sec-GPC), never a request of the player of the system ("AppleCoreMedia").
        std::ifstream in(WEBKIT_TEST_DATA "/red-blue.mp4", std::ios::binary);
        const std::string video((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::ifstream inWebm(WEBKIT_TEST_DATA "/red-blue.webm", std::ios::binary);
        const std::string webmVideo((std::istreambuf_iterator<char>(inWebm)), std::istreambuf_iterator<char>());
        std::mutex seenMutex;
        std::vector<std::string> seen;  // for each request: its Range, and "engine" or the User-Agent
        http::ServerConfig sc;
        sc.host = "127.0.0.1";
        sc.port = 0;
        sc.ioThreads = 1;
        http::Server server(sc);
        auto serve = [&](const std::string& body, const char* type) {
            return [&, type](http::HttpContext& c) {
                const std::string range(c.request().headers.get("Range"));
                {
                    std::lock_guard<std::mutex> lock(seenMutex);
                    seen.push_back(range + " " + (c.request().headers.get("Sec-GPC") == "1" ? std::string("engine") : std::string(c.request().headers.get("User-Agent"))));
                }
                std::size_t from = 0, to = body.size() - 1;
                if (range.rfind("bytes=", 0) == 0) {
                    from = std::stoul(range.substr(6));
                    const std::size_t dash = range.find('-');
                    if (dash + 1 < range.size())
                        to = std::min<std::size_t>(std::stoul(range.substr(dash + 1)), body.size() - 1);
                    c.status(206).header("Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(body.size()));
                }
                c.header("Accept-Ranges", "bytes").bytes(body.data() + from, to - from + 1, type);
            };
        };
        server.onGet("/red-blue.mp4", serve(video, "video/mp4"));
        server.onGet("/clip", serve(webmVideo, "video/webm"));  // (a WebM file of no extension)
        std::thread serverThread([&] { server.run(); });
        for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        WebView v(cfg);
        Done loaded;
        v.navigationDelegate = &loaded;
        const std::string site = "http://127.0.0.1:" + std::to_string(server.boundPort());
        v.loadHTMLString("<video id=v muted src='" + site + "/red-blue.mp4'></video>", site + "/");
        runUntil(mac.runLoop(), [&] { return loaded.finished; });
        std::string state;
        for (int i = 0; i < 50 && state.rfind("\"4,2", 0) != 0; ++i) {
            bool got = false;
            v.evaluateJavaScript("const e = document.getElementById('v'); [e.readyState, e.duration, e.videoWidth].join()",
                                 [&](const std::string& json, const Error*) {
                                     state = json;
                                     got = true;
                                 });
            runUntil(mac.runLoop(), [&] { return got; });
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            runUntil(mac.runLoop(), [&] { return std::chrono::steady_clock::now() > until; });
        }
        CHECK_EQ(state, std::string("\"4,2,160\""));
        // The video is of the origin of the page: a canvas gives its pixels.
        std::string red;
        for (int i = 0; i < 50 && red != "true"; ++i) {
            bool got = false;
            v.evaluateJavaScript("(() => { const c = document.createElement('canvas'); c.width = c.height = 10; const x = c.getContext('2d');"
                                 " x.drawImage(document.getElementById('v'), 0, 0, 10, 10); const d = x.getImageData(5, 5, 1, 1).data;"
                                 " return d[0] > 180 && d[2] < 80; })()",
                                 [&](const std::string& json, const Error* e) {
                                     red = e ? "error" : json;
                                     got = true;
                                 });
            runUntil(mac.runLoop(), [&] { return got; });
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            runUntil(mac.runLoop(), [&] { return std::chrono::steady_clock::now() > until; });
        }
        CHECK_EQ(red, std::string("true"));
        {
            WebView w(cfg);
            Done webmLoaded;
            w.navigationDelegate = &webmLoaded;
            w.loadHTMLString("<video id=v muted src='http://127.0.0.1:" + std::to_string(server.boundPort()) + "/clip'></video>", "about:blank");
            runUntil(mac.runLoop(), [&] { return webmLoaded.finished; });
            std::string webmState;
            for (int i = 0; i < 50 && webmState.rfind("\"4,2", 0) != 0; ++i) {
                bool got = false;
                w.evaluateJavaScript("const e = document.getElementById('v'); [e.readyState, e.duration, e.videoWidth].join()",
                                     [&](const std::string& json, const Error*) {
                                         webmState = json;
                                         got = true;
                                     });
                runUntil(mac.runLoop(), [&] { return got; });
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                runUntil(mac.runLoop(), [&] { return std::chrono::steady_clock::now() > until; });
            }
            CHECK_EQ(webmState, std::string("\"4,2,160\""));
        }
        // HLS: AVFoundation loads the parts of a playlist itself, so the engine does not offer it.
        std::string hls;
        v.evaluateJavaScript("document.getElementById('v').canPlayType('application/vnd.apple.mpegurl')",
                             [&](const std::string& json, const Error*) { hls = json; });
        runUntil(mac.runLoop(), [&] { return !hls.empty(); });
        CHECK_EQ(hls, std::string("\"\""));
        {
            std::lock_guard<std::mutex> lock(seenMutex);
            CHECK(!seen.empty());
            for (const std::string& s : seen)
                CHECK_EQ(s.substr(s.rfind(' ') + 1), std::string("engine"));
        }
        server.stop();
        serverThread.join();
    }
    {
        // Strict fingerprint protection: a font that is not on the fixed list is as a font that is not installed.
        auto widths = [&](bool strict) {
            WebViewConfiguration c;
            c.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
            c.strictFingerprintProtection = strict;
            WebView v(c);
            Done loaded;
            v.navigationDelegate = &loaded;
            v.loadHTMLString("<span id=a style='font:20px Papyrus'>Hello World</span><br>"
                             "<span id=b style='font:20px NoSuchFontAtAll'>Hello World</span><br>"
                             "<span id=c style='font:20px Menlo'>Hello World</span>",
                             "about:blank");
            runUntil(mac.runLoop(), [&] { return loaded.finished; });
            std::string out;
            bool got = false;
            v.evaluateJavaScript("['a', 'b', 'c'].map((id) => document.getElementById(id).getBoundingClientRect().width.toFixed(1)).join()",
                                 [&](const std::string& json, const Error*) {
                                     out = json;
                                     got = true;
                                 });
            runUntil(mac.runLoop(), [&] { return got; });
            return out;
        };
        auto parts = [](std::string s) {
            std::vector<std::string> out;
            s = s.substr(1, s.size() - 2);
            for (std::size_t at = 0; at <= s.size();) {
                const std::size_t end = std::min(s.find(',', at), s.size());
                out.push_back(s.substr(at, end - at));
                at = end + 1;
            }
            return out;
        };
        const auto open = parts(widths(false)), strict = parts(widths(true));
        CHECK(open.size() == 3 && strict.size() == 3);
        if (open.size() == 3 && strict.size() == 3) {
            CHECK(open[0] != open[1]);    // Papyrus is installed
            CHECK_EQ(strict[0], strict[1]);  // not with the protection
            CHECK_EQ(strict[2], open[2]);    // Menlo is on the list
            CHECK(strict[2] != strict[1]);
        }
    }
    {
        // Export as PDF (P7.8): the whole page on pages of the size asked for, scaled to the width of the page; the view
        // keeps its size and its scroll position.
        WebViewConfiguration pc;
        pc.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView v(pc);
        Done loaded;
        v.navigationDelegate = &loaded;
        v.setFrame(1080, 600);
        v.loadHTMLString("<body style='margin:0'><div style='height:3000px;background:linear-gradient(#fff,#00f)'>Top</div>"
                         "<p style='position:fixed;top:0'>Fixed</p>",
                         "about:blank");
        runUntil(mac.runLoop(), [&] { return loaded.finished; });
        v.scrollTo(0, 500);
        const std::string path = "/tmp/webkit-test-" + std::to_string(getpid()) + ".pdf";
        // A US Letter page with a margin of 36 pt: 540 pt for 1080 px (scale 0.5), so 720 pt of page take 1440 px.
        CHECK(v.exportPDF(path, 612, 792, 36));
        CHECK(v.width() == 1080 && v.height() == 600 && v.scrollY() == 500);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(path.c_str()), CFIndex(path.size()), false);
        CGPDFDocumentRef pdf = CGPDFDocumentCreateWithURL(url);
        CFRelease(url);
        CHECK(pdf != nullptr);
        if (pdf) {
            CHECK(CGPDFDocumentGetNumberOfPages(pdf) == 3);  // (3000 px / 1440 px for each page)
            const CGRect box = CGPDFPageGetBoxRect(CGPDFDocumentGetPage(pdf, 1), kCGPDFMediaBox);
            CHECK(box.size.width == 612 && box.size.height == 792);
            CGPDFDocumentRelease(pdf);
        }
        std::remove(path.c_str());
        CHECK(!v.exportPDF("/nonexistent-folder/x.pdf", 612, 792, 36));
        // The same PDF as bytes (for a process with no files).
        const std::string data = v.exportPDFData(612, 792, 36);
        CHECK(data.rfind("%PDF", 0) == 0);
        CFDataRef bytes = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(data.data()), CFIndex(data.size()));
        CGDataProviderRef provider = CGDataProviderCreateWithCFData(bytes);
        CGPDFDocumentRef fromData = CGPDFDocumentCreateWithProvider(provider);
        CHECK(fromData != nullptr && CGPDFDocumentGetNumberOfPages(fromData) == 3);
        if (fromData)
            CGPDFDocumentRelease(fromData);
        CGDataProviderRelease(provider);
        CFRelease(bytes);
        CHECK(v.width() == 1080 && v.height() == 600 && v.scrollY() == 500);
        CHECK(v.exportPDFData(612, 792, 400).empty());  // (no room between the margins)
    }
    return check::finish("mac");
}
