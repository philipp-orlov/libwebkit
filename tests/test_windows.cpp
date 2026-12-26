// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Windows platform: DirectWrite metrics, a WIC image, and snapshots drawn by Direct2D.

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

#include <atomic>
#include <thread>

#define NOMINMAX
#include <http/server.hpp>  // (before windows.h, which has the old sockets)
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <uiautomation.h>
#include <wrl/client.h>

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

/// The items of a window as a screen reader gets them: "<control type> <name> [<value>]" for each. It presses the link.
std::string readScreen(HWND window)
{
    using Microsoft::WRL::ComPtr;
    std::string out;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IUIAutomation> automation;
        ComPtr<IUIAutomationElement> page;
        ComPtr<IUIAutomationCondition> all;
        ComPtr<IUIAutomationElementArray> items;
        int count = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(automation.GetAddressOf()))) &&
            SUCCEEDED(automation->ElementFromHandle(window, page.GetAddressOf())) && SUCCEEDED(automation->CreateTrueCondition(all.GetAddressOf())) &&
            SUCCEEDED(page->FindAll(TreeScope_Subtree, all.Get(), items.GetAddressOf())) && items)
            items->get_Length(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IUIAutomationElement> item;
            items->GetElement(i, item.GetAddressOf());
            CONTROLTYPEID type = 0;
            BSTR name = nullptr;
            VARIANT level{}, value{};
            item->get_CurrentControlType(&type);
            item->get_CurrentName(&name);
            item->GetCurrentPropertyValue(UIA_HeadingLevelPropertyId, &level);
            item->GetCurrentPropertyValue(UIA_ValueValuePropertyId, &value);
            const std::wstring text(name ? name : L""), valueText(value.vt == VT_BSTR && value.bstrVal ? value.bstrVal : L"");
            SysFreeString(name);
            VariantClear(&value);
            out += std::to_string(type - UIA_ButtonControlTypeId) + " " + std::string(text.begin(), text.end());
            if (!valueText.empty())
                out += " [" + std::string(valueText.begin(), valueText.end()) + "]";
            if (level.vt == VT_I4 && level.lVal > HeadingLevel_None)
                out += " h" + std::to_string(level.lVal - HeadingLevel_None);
            out += "\n";
            ComPtr<IUIAutomationInvokePattern> invoke;
            if (type == UIA_HyperlinkControlTypeId &&
                SUCCEEDED(item->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(invoke.GetAddressOf()))) && invoke)
                invoke->Invoke();
        }
    }
    CoUninitialize();
    return out;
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
    platform::Platform& win = platform::defaultPlatform();

    // Fonts: real metrics, and a bold face wider than the regular one.
    platform::FontDescription regular;
    regular.family = "Arial";
    regular.size = 16;
    platform::FontDescription bold = regular;
    bold.weight = 700;
    platform::Font* r = win.fonts().font(regular);
    platform::Font* b = win.fonts().font(bold);
    CHECK(r->metrics.ascent > 10 && r->metrics.ascent < 16);
    CHECK(r->measure("Hello, world") > 60 && r->measure("Hello, world") < 120);
    CHECK(b->measure("Hello, world") > r->measure("Hello, world"));
    CHECK(win.fonts().font(regular) == r);
    // The line of a font is as high as in Chrome: whole px (Arial 16px: 18px).
    CHECK(r->metrics.lineSpacing() == 18);
    // The names of the fonts of other systems: Helvetica is Arial.
    platform::FontDescription helvetica = regular;
    helvetica.family = "Helvetica";
    CHECK(win.fonts().font(helvetica)->measure("Hello, world") == r->measure("Hello, world"));
    CHECK(r->offsetForX("abc", 0.1f) == 0);
    CHECK(r->offsetForX("abc", 1000) == 3);
    // font-size: 0: the text has no size.
    platform::FontDescription none = regular;
    none.size = 0;
    CHECK(win.fonts().font(none)->measure("1") == 0 && win.fonts().font(none)->metrics.ascent == 0);

    // A family in parts by unicode-range: Latin text takes the Latin part, wherever it is in the list.
    auto file = [](const char* path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string courier = file("C:/Windows/Fonts/cour.ttf");
    const std::string arial = file("C:/Windows/Fonts/arial.ttf");
    CHECK(win.fonts().registerFont("Parts", 400, false, courier, {{0x400, 0x4FF}}));
    CHECK(win.fonts().registerFont("Parts", 400, false, arial, {{0, 0xFF}}));
    CHECK(win.fonts().registerFont("Arial only", 400, false, arial, {}));
    platform::FontDescription parts = regular;
    parts.family = "Parts";
    platform::FontDescription arialOnly = regular;
    arialOnly.family = "Arial only";
    CHECK(win.fonts().font(parts)->measure("Wiiiii") == win.fonts().font(arialOnly)->measure("Wiiiii"));

    // An image: a 1 x 1 PNG.
    static const unsigned char kPng[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44,
                                         0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90,
                                         0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08, 0xD7, 0x63, 0xF8,
                                         0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D, 0xB0, 0x00, 0x00, 0x00,
                                         0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    auto image = win.decodeImage(std::string(reinterpret_cast<const char*>(kPng), sizeof(kPng)));
    CHECK(image && image->width == 1 && image->height == 1);
    CHECK(!win.decodeImage("not an image"));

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
    runUntil(win.runLoop(), [&] { return done.finished; });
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
    // Into memory of the caller (a content process draws into shared memory): premultiplied B, G, R, A, in rows with
    // padding.
    {
        const int w = 400, h = 200;
        const std::size_t stride = w * 4 + 64;
        std::vector<std::uint8_t> memory(stride * h, 0x55);
        const auto at = [&](int x, int y) {
            const std::uint8_t* p = &memory[std::size_t(y) * stride + std::size_t(x) * 4];
            return std::to_string(p[2]) + "," + std::to_string(p[1]) + "," + std::to_string(p[0]) + "," + std::to_string(p[3]);
        };
        CHECK(win.renderInto(view.displayList(), memory.data(), w, h, stride, 2, {}));
        CHECK_EQ(at(50, 50), "255,0,0,255");
        CHECK_EQ(at(250, 50), "0,0,255,255");
        CHECK(memory[w * 4] == 0x55);  // (the padding)
        // A part: the pixels outside it stay.
        std::fill(memory.begin(), memory.end(), 0x55);
        CHECK(win.renderInto(view.displayList(), memory.data(), w, h, stride, 2, {platform::PixelRect{0, 0, 100, 100}, platform::PixelRect{240, 40, 20, 20}}));
        CHECK_EQ(at(50, 50), "255,0,0,255");
        CHECK_EQ(at(150, 50), "85,85,85,85");
        CHECK_EQ(at(250, 50), "0,0,255,255");
        CHECK_EQ(at(239, 50), "85,85,85,85");
        CHECK(!win.renderInto(view.displayList(), memory.data(), w, h, w * 4 - 4, 2, {}));
        // A picture of more than one band is the same as the picture in parts.
        const int bw = 2000, bh = 1000;
        std::vector<std::uint8_t> all(std::size_t(bw) * bh * 4), parts(all.size());
        CHECK(win.renderInto(view.displayList(), all.data(), bw, bh, bw * 4, 10, {}));
        CHECK(win.renderInto(view.displayList(), parts.data(), bw, bh, bw * 4, 10, {platform::PixelRect{0, 0, bw, 300}, platform::PixelRect{0, 300, bw, 700}}));
        std::size_t differ = 0;
        for (std::size_t i = 0; i < all.size(); ++i)
            differ += std::abs(all[i] - parts[i]) > 2;
        CHECK_EQ(std::to_string(differ), "0");
        CHECK(all[(std::size_t(bh / 4) * bw + 250) * 4 + 2] == 255);
    }
    // An empty field (its line is a zero-width space) does not stop the picture.
    {
        WebView page(cfg);
        Done loaded;
        page.navigationDelegate = &loaded;
        page.setFrame(100, 100);
        page.loadHTMLString("<body style='margin:0'><input style='width:50px'><p style='position:absolute;margin:0;left:0;top:60px;width:40px;height:40px;"
                            "background:#f00'></p>",
                            "about:blank");
        runUntil(win.runLoop(), [&] { return loaded.finished; });
        std::vector<std::uint8_t> memory(100 * 100 * 4);
        CHECK(win.renderInto(page.displayList(), memory.data(), 100, 100, 400, 1, {}));
        CHECK_EQ(std::to_string(memory[(80 * 100 + 20) * 4 + 2]), "255");
        CHECK_EQ(std::to_string(memory[(80 * 100 + 20) * 4]), "0");
    }
    // The page for a screen reader: the items with their roles, and a press of a link.
    {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        WebView v(cfg);
        Done loaded;
        v.navigationDelegate = &loaded;
        HWND window = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, 400, 300, nullptr, nullptr, nullptr, nullptr);
        HWND view = static_cast<HWND>(v.nativeView());
        SetParent(view, window);
        SetWindowPos(view, nullptr, 0, 0, 400, 300, SWP_NOZORDER);
        v.loadHTMLString("<title>Reader</title><h2>Head</h2><a href='#' onclick='document.title=\"pressed\"'>Link</a> <button>Push</button>"
                         "<input aria-label='Field' value='text'><input type=checkbox aria-label='Check' checked>",
                         "about:blank");
        runUntil(win.runLoop(), [&] { return loaded.finished; });
        std::string read;
        std::atomic<bool> done{false};
        std::thread reader([&] {
            read = readScreen(view);
            done = true;
        });
        runUntil(win.runLoop(), [&] { return done.load() && v.title() == "pressed"; });
        CHECK(done);
        if (!done) {
            std::fprintf(stderr, "the reader does not end\n");
            std::_Exit(1);
        }
        reader.join();
        CHECK_EQ(read, "30 Reader\n20 Head h2\n5 Link\n0 Push\n4 Field [text]\n2 Check\n");
        CHECK_EQ(v.title(), "pressed");
    }
    // Export as PDF: as many pages as the content needs, and the view stays as it was.
    {
        WebView v(cfg);
        Done loaded;
        v.navigationDelegate = &loaded;
        v.setFrame(1080, 600);
        v.loadHTMLString("<body style='margin:0'><div style='height:3000px;background:linear-gradient(#fff,#00f)'>Top</div>"
                         "<p style='position:fixed;top:0;opacity:0.5'>Fixed</p>",
                         "about:blank");
        runUntil(win.runLoop(), [&] { return loaded.finished; });
        v.scrollTo(0, 500);
        // A US Letter page with a margin of 36 pt: 540 pt for 1080 px (scale 0.5), so 720 pt of page take 1440 px.
        const std::string data = v.exportPDFData(612, 792, 36);
        CHECK(data.rfind("%PDF", 0) == 0);
        CHECK(data.find("/Count 3>>") != std::string::npos);
        CHECK(data.find("/MediaBox[0 0 612 792]") != std::string::npos);
        CHECK(data.find("/ToUnicode") != std::string::npos);
        CHECK(v.width() == 1080 && v.height() == 600 && v.scrollY() == 500);
        CHECK(!v.exportPDF("Z:/nonexistent-folder/x.pdf", 612, 792, 36));
        CHECK(v.exportPDFData(612, 792, 400).empty());  // (no room between the margins)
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
            runUntil(win.runLoop(), [&] { return loaded.finished; });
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
        // (The bold of DirectWrite: 2% of the size wider, 4 px at 200 px.)
        CHECK(boldStem > regularStem + 3);
    }
    // An italic made by a slant (a family with no italic face) leans to the right: the top of an "l" is right of its foot.
    {
        WebView slanted(cfg);
        Done slantedDone;
        slanted.navigationDelegate = &slantedDone;
        slanted.setFrame(100, 100);
        slanted.loadHTMLString("<body style='margin:0;background:#fff'><p style=\"margin:0 0 0 30px;font:italic 80px/100px 'Arial only';color:#000\">l</p>",
                               "about:blank");
        runUntil(win.runLoop(), [&] { return slantedDone.finished; });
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
        runUntil(win.runLoop(), [&] { return gradientsDone.finished; });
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
    runUntil(win.runLoop(), [&] { return svgDone.finished; });
    platform::Bitmap svgShot;
    SnapshotConfiguration one;
    one.snapshotWidth = 200;
    // The first paint starts the loads of mask and background images.
    svgView.takeSnapshot(one, [](const platform::Bitmap*, const Error*) {});
    const auto settle = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    runUntil(win.runLoop(), [&] { return std::chrono::steady_clock::now() > settle; });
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
#if WEBKIT_WITH_FILTERS
    // CSS filters on HTML: colors, a blur past the box, a shadow, a backdrop; a transition goes through the middle.
    {
        WebView filterView(cfg);
        Done filterDone;
        filterView.navigationDelegate = &filterDone;
        filterView.setFrame(200, 100);
        filterView.loadHTMLString(
            "<!doctype html><style>body { margin: 0; background: white } div { position: absolute; width: 20px; height: 20px }</style>"
            "<div style='left: 0; top: 0; background: rgb(255,0,0); filter: invert(1)'></div>"
            "<div style='left: 30px; top: 0; background: rgb(100,100,100); filter: brightness(200%)'></div>"
            "<div style='left: 60px; top: 0; background: rgb(255,0,0); filter: grayscale(1)'></div>"
            "<div style='left: 100px; top: 10px; background: black; filter: blur(4px)'></div>"
            "<div style='left: 140px; top: 0; background: rgb(0,0,255); filter: drop-shadow(30px 0 0 rgb(0,128,0))'></div>"
            "<div style='left: 0; top: 50px; width: 50px; background: black'></div>"
            "<div style='left: 50px; top: 50px; width: 50px; background: white'></div>"
            "<div id=glass style='left: 20px; top: 50px; width: 60px; backdrop-filter: blur(5px)'></div>"
            "<div style='left: 120px; top: 50px; background: rgb(255,0,0)'></div>"
            "<div style='left: 120px; top: 50px; backdrop-filter: invert(1); border-radius: 10px'></div>",
            "about:blank");
        runUntil(win.runLoop(), [&] { return filterDone.finished; });
        platform::Bitmap shot;
        filterView.takeSnapshot(one, [&](const platform::Bitmap* bitmap, const Error*) {
            if (bitmap)
                shot = *bitmap;
        });
        CHECK(shot.width == 200);
        if (shot.width == 200) {
            const auto red = [&](int x, int y) { return int(shot.pixels[(std::size_t(y) * 200 + std::size_t(x)) * 4]); };
            CHECK_EQ(pixel(shot, 10, 10), "0,255,255");
            CHECK_EQ(pixel(shot, 40, 10), "200,200,200");
            CHECK_EQ(pixel(shot, 70, 10), "54,54,54");
            CHECK(red(97, 20) > 60 && red(97, 20) < 250);   // the blur goes out of the box
            CHECK(red(110, 20) < 60);
            CHECK_EQ(pixel(shot, 150, 10), "0,0,255");
            CHECK_EQ(pixel(shot, 180, 10), "0,128,0");
            CHECK(red(10, 60) == 0 && red(90, 60) == 255);  // beside the glass: as it was
            CHECK(red(47, 60) > 30 && red(47, 60) < 128 && red(53, 60) > 128 && red(53, 60) < 225);  // in it: the edge is soft
            CHECK_EQ(pixel(shot, 130, 60), "0,255,255");
            CHECK_EQ(pixel(shot, 121, 51), "255,0,0");      // (outside its round corner)
        }
        std::string text;
        filterView.evaluateJavaScript("getComputedStyle(glass).backdropFilter + ' ' + CSS.supports('backdrop-filter', 'blur(2px)') + ' ' + CSS.supports('filter', 'blur(red)')",
                                      [&](const std::string& json, const Error*) { text = json; });
        runUntil(win.runLoop(), [&] { return !text.empty(); });
        CHECK_EQ(text, "\"blur(5px) true false\"");
    }
#endif
#if WEBKIT_WITH_CLIP_PATH
    // clip-path: what shows, the hit test, the values and an animation.
    {
        WebView view(cfg);
        Done done;
        view.navigationDelegate = &done;
        view.setFrame(400, 200);
        SnapshotConfiguration whole;
        whole.snapshotWidth = 400;
        view.loadHTMLString(
            "<!doctype html><style>body { margin: 0; background: white } div { position: absolute; width: 80px; height: 80px; top: 0; background: rgb(255,0,0) }"
            " @keyframes grow { from { clip-path: inset(0 100% 0 0) } to { clip-path: inset(0) } }</style>"
            "<svg width=0 height=0 style='position:absolute'><clipPath id=half clipPathUnits=objectBoundingBox><rect width=.5 height=1 /></clipPath></svg>"
            "<div id=circle style='left: 0; clip-path: circle(closest-side)'><div id=in style='left: 60px; background: rgb(0,0,255)'></div></div>"
            "<div id=star style='left: 100px; clip-path: polygon(evenodd, 0 0, 100% 0, 100% 100%, 0 100%, 0 0, 25% 25%, 75% 25%, 75% 75%, 25% 75%, 25% 25%)'></div>"
            "<div id=url style='left: 200px; clip-path: url(#half)'></div><div id=none style='left: 300px; clip-path: url(#nothing)'></div>"
            "<div id=path style='left: 0; top: 100px; clip-path: path(\"M0 0H40V40H0Z\")'></div>"
            "<div id=move style='left: 100px; top: 100px; animation: grow 10s linear -5s paused'></div>"
            "<div id=box style='left: 200px; top: 100px; width: 40px; height: 40px; padding: 20px; clip-path: content-box'></div>"
            "<div id=inset style='left: 300px; top: 100px; clip-path: inset(10px round 20px / 30px)'></div>",
            "about:blank");
        runUntil(win.runLoop(), [&] { return done.finished; });
        const auto ask = [&](const std::string& code) {
            std::string text;
            view.evaluateJavaScript(code, [&](const std::string& json, const Error* error) { text = error ? "error" : json; });
            runUntil(win.runLoop(), [&] { return !text.empty(); });
            return text;
        };
        std::string shown;
        view.takeSnapshot(whole, [&](const platform::Bitmap* bitmap, const Error*) {
            for (const auto& [x, y] : {std::pair{40, 40}, {3, 3}, {72, 40}, {105, 40}, {140, 40}, {230, 40}, {250, 40}, {340, 5}, {20, 120}, {60, 120}, {120, 140}, {160, 140}, {240, 140}, {210, 140}, {340, 140}, {313, 113}, {305, 140}})
                shown += bitmap ? pixel(*bitmap, x, y) == "255,255,255" ? "." : pixel(*bitmap, x, y) == "0,0,255" ? "b" : "r" : "";
        });
        CHECK_EQ(shown, "r.br.r.rr.r.r.r..");
        CHECK_EQ(ask("[[40, 40], [3, 3], [72, 40], [105, 40], [140, 40], [230, 40], [250, 40], [340, 5], [20, 120], [60, 120], [120, 140], [160, 140], [240, 140], [210, 140], [340, 140], [313, 113]]"
                     ".map((p) => (document.elementFromPoint(...p) || {}).id || '-').join()"),
                 "\"circle,-,in,star,-,url,-,none,path,-,move,-,box,-,inset,-\"");
        CHECK_EQ(ask("(() => { const s = document.getElementById('none').style; return ['circle(10px)', 'inset(1px 2px 1px 2px round 3px)', 'rect(10px auto 20px 5px)', 'xywh(1px 2px 30px 40%)', 'ellipse(farthest-side 10% at right top)',"
                     " 'polygon(0 0, 1px)', 'circle(-1px)', 'padding-box circle()', 'path(\"M0 0\")', 'none'].map((v) => { s.cssText = 'clip-path: margin-box; clip-path: ' + v; return getComputedStyle(document.getElementById('none')).clipPath; }).join('|'); })()"),
                 "\"circle(10px at 50% 50%)|inset(1px 2px round 3px)|inset(10px 0% calc(100% - 20px) 5px)|inset(2px calc(100% - 31px) calc(60% - 2px) 1px)|ellipse(farthest-side 10% at 100% 0%)|"
                 "margin-box|margin-box|circle(at 50% 50%) padding-box|path(\\\"M0 0\\\")|none\"");
        CHECK_EQ(ask("getComputedStyle(move).clipPath + (CSS.supports('clip-path', 'circle()') ? 1 : 0) + (CSS.supports('clip-path', 'shape(from 0 0, close)') ? 1 : 0)"), "\"inset(0px 50% 0px 0px)10\"");
    }
#endif
#if WEBKIT_WITH_TRANSFORMS_3D
    // Transforms in space: a perspective, the two sides of a card, a cube in any order of its elements, the hit test, the
    // rectangles, the computed values and a transition.
    {
        WebView view(cfg);
        Done done;
        view.navigationDelegate = &done;
        view.setFrame(400, 200);
        SnapshotConfiguration whole;
        whole.snapshotWidth = 400;
        view.loadHTMLString(
            "<!doctype html><style>body { margin: 0; background: white } div { position: absolute; width: 100px; height: 100px }"
            " .eye { perspective: 200px } .space { transform-style: preserve-3d } .side { backface-visibility: hidden }"
            " #cube div { width: 40px; height: 40px }</style>"
            "<div class=eye style='left: 0; top: 0'><div id=slant style='background: rgb(255,0,0); transform: rotateY(60deg)'></div></div>"
            "<div id=card class=space style='left: 120px; top: 0; transform: rotateY(180deg)'>"
            "<div id=back class=side style='background: rgb(0,128,0); transform: rotateY(180deg)'></div><div id=front class=side style='background: rgb(0,0,255)'></div></div>"
            "<div class=eye style='left: 240px; top: 0; width: 40px; height: 40px'><div id=cube class=space style='transform: rotateX(-30deg) rotateY(30deg); width: 40px; height: 40px'>"
            "<div id=near style='background: rgb(255,0,0); transform: translateZ(20px)'></div>"
            "<div id=up style='background: rgb(0,0,255); transform: rotateX(90deg) translateZ(20px)'></div>"
            "<div id=left style='background: rgb(0,128,0); transform: rotateY(-90deg) translateZ(20px)'></div>"
            "<div id=down style='background: rgb(9,9,9); transform: rotateX(-90deg) translateZ(20px)'></div>"
            "<div id=right style='background: rgb(8,8,8); transform: rotateY(90deg) translateZ(20px)'></div>"
            "<div id=far style='background: rgb(7,7,7); transform: rotateY(180deg) translateZ(20px)'></div></div></div>"
            "<div style='left: 0; top: 120px; width: 60px; height: 60px; perspective: 100px'><div id=behind style='background: black; width: 60px; height: 60px; transform: translateZ(150px)'></div></div>"
            "<div style='left: 100px; top: 120px; width: 60px; height: 60px; perspective: 100px; overflow: hidden'><div id=floor style='background: rgb(255,0,0); left: -100px; width: 260px; height: 600px; top: 30px; transform-origin: 50% 0; transform: rotateX(80deg)'></div></div>"
            "<div id=move style='left: 200px; top: 120px; width: 40px; height: 40px; background: rgb(0,128,0); transform: rotateX(0deg)'></div>",
            "about:blank");
        runUntil(win.runLoop(), [&] { return done.finished; });
        platform::Bitmap shot;
        const auto draw = [&] {
            shot = {};
            view.takeSnapshot(whole, [&](const platform::Bitmap* bitmap, const Error*) {
                if (bitmap)
                    shot = *bitmap;
            });
        };
        const auto ask = [&](const std::string& code) {
            std::string text;
            view.evaluateJavaScript(code, [&](const std::string& json, const Error* error) { text = error ? "error" : json; });
            runUntil(win.runLoop(), [&] { return !text.empty(); });
            return text;
        };
        draw();
        CHECK(shot.width == 400);
        if (shot.width == 400) {
            // rotateY(60deg) from 200 px: the left side is nearer (43 px, 1.28 times as large), the right one farther.
            CHECK_EQ(pixel(shot, 50, 50), "255,0,0");
            CHECK_EQ(pixel(shot, 16, 50), "255,255,255");
            CHECK_EQ(pixel(shot, 74, 50), "255,255,255");
            CHECK_EQ(pixel(shot, 68, 5), "255,255,255");
            CHECK_EQ(pixel(shot, 68, 18), "255,0,0");
            CHECK_EQ(pixel(shot, 21, 2), "255,0,0");
            CHECK_EQ(pixel(shot, 170, 50), "0,128,0");       // the back of the card
            CHECK_EQ(pixel(shot, 30, 150), "255,255,255");   // (it is behind the eye)
            CHECK_EQ(pixel(shot, 130, 175), "255,0,0");      // a floor that goes on behind the eye
            CHECK_EQ(pixel(shot, 130, 145), "255,255,255");
        }
        CHECK_EQ(ask("[[50, 50], [17, 50], [170, 50], [30, 150], [130, 175]].map((p) => (document.elementFromPoint(...p) || {}).id || '-').join()"), "\"slant,-,back,-,floor\"");
        // The three sides of the cube that show, by the hit test and by the pixels.
        CHECK_EQ(ask("(() => { const seen = new Set(); for (let y = -10; y < 55; y += 3) for (let x = 225; x < 295; x += 3) seen.add((document.elementFromPoint(x, y) || {}).id); return [...seen].filter((i) => /near|up|left|down|right|far/.test(i)).sort().join(); })()"),
                 "\"left,near,up\"");
        if (shot.width == 400) {
            int wrong = 0, seen[3] = {};
            for (int y = 0; y < 60; ++y)
                for (int x = 225; x < 300; ++x) {
                    const std::string c = pixel(shot, x, y);
                    wrong += c == "9,9,9" || c == "8,8,8" || c == "7,7,7";
                    seen[0] += c == "255,0,0", seen[1] += c == "0,0,255", seen[2] += c == "0,128,0";
                }
            CHECK(wrong == 0);
            CHECK(seen[0] > 500 && seen[1] > 150 && seen[2] > 250);
        }
        CHECK_EQ(ask("(() => { const r = slant.getBoundingClientRect(); return [r.left, r.right, r.top, r.bottom].map((v) => Math.round(v)).join(); })()"), "\"18,71,-14,114\"");
        CHECK_EQ(ask("[getComputedStyle(slant.parentNode).perspective, getComputedStyle(card).transformStyle, getComputedStyle(front).webkitBackfaceVisibility, getComputedStyle(near).transform,"
                     " getComputedStyle(move).transform, CSS.supports('transform-style', 'preserve-3d'), CSS.supports('perspective', '-1px')].join('|')"),
                 "\"200px|preserve-3d|hidden|matrix3d(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 20, 1)|matrix(1, 0, 0, 1, 0, 0)|true|false\"");
        // A turn that runs: at its middle the box is half as high (cos 60).
        ask("document.head.insertAdjacentHTML('beforeend', '<style>@keyframes turn { from { transform: rotateX(0deg) } to { transform: rotateX(120deg) } }</style>'); move.style.animation = 'turn 1s linear -0.5s paused'; 0");
        CHECK_EQ(ask("Math.round(move.getBoundingClientRect().height)"), "20");
        // The other side of the card; the damage of a change in a perspective.
        ask("card.style.transform = 'none'; slant.style.background = 'rgb(0,0,255)'; 0");
        draw();
        if (shot.width == 400) {
            CHECK_EQ(pixel(shot, 170, 50), "0,0,255");
            CHECK_EQ(pixel(shot, 50, 50), "0,0,255");
        }
        CHECK_EQ(ask("document.elementFromPoint(170, 50).id"), "\"front\"");
    }
#endif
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
    runUntil(win.runLoop(), [&] { return textDone.finished; });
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
    runUntil(win.runLoop(), [&] { return !hits.empty(); });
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
    runUntil(win.runLoop(), [&] { return imgDone.finished; });
    std::string sizes;
    imgView.evaluateJavaScript("const i = document.getElementById('i'); before + ' ' + i.offsetWidth + 'x' + i.offsetHeight",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(win.runLoop(), [&] { return !sizes.empty(); });
    CHECK_EQ(sizes, "\"0 30x20\"");
    // The ch and ex units are of the element's font: the advance of "0" and the x-height.
    sizes.clear();
    imgView.evaluateJavaScript("document.body.insertAdjacentHTML('beforeend', '<div id=ch style=\"font:20px Consolas;width:10ch;height:10ex\"></div>');"
                               "const c = document.getElementById('ch').getBoundingClientRect(); c.width.toFixed(1) + 'x' + c.height.toFixed(1)",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(win.runLoop(), [&] { return !sizes.empty(); });
    {
        platform::FontDescription consolas = regular;
        consolas.family = "Consolas";
        consolas.size = 20;
        platform::Font* c = win.fonts().font(consolas);
        char expected[64];
        std::snprintf(expected, sizeof expected, "\"%.1fx%.1f\"", 10 * c->measure("0"), 10 * c->metrics.xHeight);
        CHECK_EQ(sizes, expected);
    }
    // A new source: the next layout has the new size.
    sizes.clear();
    imgView.evaluateJavaScript("document.getElementById('i').src = \"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' "
                               "width='50' height='10'></svg>\"; 0",
                               [&](const std::string&, const Error*) {});
    const auto later = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    runUntil(win.runLoop(), [&] { return std::chrono::steady_clock::now() > later; });
    imgView.evaluateJavaScript("const j = document.getElementById('i'); j.offsetWidth + 'x' + j.offsetHeight",
                               [&](const std::string& result, const Error* error) {
                                   sizes = error ? "error: " + error->description : result;
                               });
    runUntil(win.runLoop(), [&] { return !sizes.empty(); });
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
    runUntil(win.runLoop(), [&] { return canvasDone.finished; });
    std::string read;
    canvasView.evaluateJavaScript("read", [&](const std::string& result, const Error* error) {
        read = error ? "error: " + error->description : result;
    });
    runUntil(win.runLoop(), [&] { return !read.empty(); });
#ifdef WEBKIT_WITH_ZIP
    CHECK_EQ(read, "\"255,0,0,255 0,128,0,255 data:image/png;base64,iVBORw0K\"");
#else
    CHECK_EQ(read, "\"255,0,0,255 0,128,0,255 data:,\"");  // (no deflater: no PNG)
#endif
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

#if WEBKIT_WITH_MEDIA_SOURCE
    // Media Source Extensions: red-blue-fragments.mp4 is red-blue.mp4 as an init segment (673 bytes) and a media segment.
    // And a video from the blob: URL of a Blob.
    {
        WebView sourceView(cfg);
        Done sourceDone;
        sourceView.navigationDelegate = &sourceDone;
        sourceView.setFrame(200, 150);
        std::ifstream in(WEBKIT_TEST_DATA "/red-blue-fragments.mp4", std::ios::binary);
        std::string hex;
        for (std::istreambuf_iterator<char> i(in), end; i != end; ++i) {
            hex += "0123456789abcdef"[std::uint8_t(*i) >> 4];
            hex += "0123456789abcdef"[std::uint8_t(*i) & 15];
        }
        sourceView.loadHTMLString(
            "<body style='margin:0'><video id=v muted></video><script>const v = document.getElementById('v'); window.log = [];"
            "const bytes = Uint8Array.from('" + hex + "'.match(/../g), (x) => parseInt(x, 16));"
            "const ms = new MediaSource(), type = 'video/mp4; codecs=\"avc1.42E01E\"';"
            "for (const t of ['loadedmetadata', 'loadeddata', 'canplay', 'play', 'playing', 'seeked', 'ended', 'error']) v.addEventListener(t, () => log.push(t));"
            "for (const t of ['sourceopen', 'sourceended', 'sourceclose']) ms.addEventListener(t, () => log.push(t));"
            "const next = (target, t) => new Promise((done) => target.addEventListener(t, done, { once: true }));"
            "const run = async () => { const url = URL.createObjectURL(ms); v.src = url; await next(ms, 'sourceopen'); URL.revokeObjectURL(url);"
            "  window.sb = ms.addSourceBuffer(type); sb.appendBuffer(bytes.subarray(0, 673)); let again = 0;"
            "  try { sb.appendBuffer(bytes); } catch (e) { again = e.name; } window.facts = [again, sb.updating];"
            "  await next(sb, 'updateend'); facts.push(sb.updating, sb.buffered.length); sb.appendBuffer(bytes.subarray(673)); await next(sb, 'updateend');"
            "  facts.push(sb.buffered.length, sb.buffered.end(0), ms.sourceBuffers.length, ms.sourceBuffers[0] === sb); ms.endOfStream(); window.ready = true; };"
            "run().catch((e) => { window.ready = String(e); });</script>",
            "about:blank");
        runUntil(win.runLoop(), [&] { return sourceDone.finished; });
        auto eval = [&](const std::string& js) {
            std::string out;
            sourceView.evaluateJavaScript(js, [&](const std::string& result, const Error* error) { out = error ? "error: " + error->description : result; });
            runUntil(win.runLoop(), [&] { return !out.empty(); });
            return out;
        };
        CHECK_EQ(eval("[MediaSource.isTypeSupported(type), MediaSource.isTypeSupported('video/x-none')].join()"), "\"true,false\"");
        // (The parameters besides the codecs do not count; each container and codec is asked once.)
        CHECK_EQ(eval("[type + '; width=99999; eotf=none', type.replaceAll('\"', ''), type.replace('avc1', 'none')].map(t => MediaSource.isTypeSupported(t)).join()"),
                 "\"true,true,false\"");
        runUntil(win.runLoop(), [&] { return eval("window.ready || ''") != "\"\"" && eval("v.readyState") == "4"; });
        // (Media Foundation knows the size of the video with its first frame.)
        runUntil(win.runLoop(), [&] { return eval("v.videoWidth") == "160"; });
        CHECK_EQ(eval("ready"), "true");
        CHECK_EQ(eval("facts.join()"), "\"InvalidStateError,true,false,0,1,2,1,true\"");
        CHECK_EQ(eval("[v.readyState, v.duration, ms.duration, ms.readyState, v.videoWidth, v.videoHeight, v.buffered.length, v.buffered.end(0), v.seekable.end(0)].join()"),
                 "\"4,2,2,ended,160,120,1,2,2\"");
        eval("v.currentTime = 1.5; 0");
        runUntil(win.runLoop(), [&] { return eval("log.includes('seeked')") == "true"; });
        auto blue = [&] {
            platform::Bitmap bitmap;
            sourceView.takeSnapshot(whole, [&](const platform::Bitmap* b, const Error*) { if (b) bitmap = *b; });
            if (bitmap.width != 400)
                return false;
            const std::uint8_t* p = &bitmap.pixels[(std::size_t(100) * 400 + 100) * 4];
            return p[2] > 180 && p[0] < 80;
        };
        runUntil(win.runLoop(), blue);
        CHECK(blue());
        eval("v.currentTime = 1; v.play(); 0");
        runUntil(win.runLoop(), [&] { return eval("v.ended") == "true"; });
        // (The source and the element send their events on their own.)
        CHECK_EQ(eval("[...new Set(log)].filter((t) => !t.startsWith('source')).join()"), "\"loadedmetadata,loadeddata,canplay,seeked,play,playing,ended\"");
        CHECK_EQ(eval("log.filter((t) => t.startsWith('source')).join()"), "\"sourceopen,sourceended\"");
        // Another source closes the first one. (The Blob has no media fragments: a plain file.)
        eval("fetch('data:,x'); v.src = URL.createObjectURL(new Blob([bytes], { type: 'video/mp4' })); 0");
        runUntil(win.runLoop(), [&] { return eval("ms.readyState") == "\"closed\"" && eval("v.readyState") == "4"; });
        CHECK_EQ(eval("[ms.readyState, ms.sourceBuffers.length, log.includes('sourceclose'), log.includes('error'), v.readyState, v.videoWidth].join()"),
                 "\"closed,0,true,false,4,160\"");
    }
#endif

    // A video: Media Foundation loads the file (2 s, 160 x 120: red for 1 s, then blue). The element takes the size and
    // the duration, plays to the end with its events, and the snapshot shows the frame of the time.
    {
        WebView videoView(cfg);
        Done videoDone;
        videoView.navigationDelegate = &videoDone;
        videoView.setFrame(200, 150);
        videoView.loadHTMLString(
            "<body style='margin:0;background:#fff'><video id=v muted src='file:///" WEBKIT_TEST_DATA "/red-blue.mp4'></video><script>"
            "const v = document.getElementById('v'); window.log = [];"
            "for (const t of ['loadedmetadata', 'canplay', 'play', 'playing', 'seeked', 'pause', 'ended']) v.addEventListener(t, () => log.push(t));"
            "</script>",
            "about:blank");
        runUntil(win.runLoop(), [&] { return videoDone.finished; });
        auto eval = [&](const char* js) {
            std::string out;
            videoView.evaluateJavaScript(js, [&](const std::string& result, const Error* error) {
                out = error ? "error: " + error->description : result;
            });
            runUntil(win.runLoop(), [&] { return !out.empty(); });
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
        runUntil(win.runLoop(), [&] { return eval("v.readyState") == "4"; });
        CHECK_EQ(eval("[v.readyState, v.duration, v.videoWidth, v.videoHeight, v.offsetWidth, v.offsetHeight, v.paused, v.canPlayType('video/mp4'),"
                      " v.canPlayType('video/x-none') + v.canPlayType('application/vnd.apple.mpegurl'), v.seekable.length].join()"),
                 "\"4,2,160,120,160,120,true,maybe,,1\"");
        runUntil(win.runLoop(), [&] { return shot(100, 100) == "red"; });
        CHECK_EQ(shot(100, 100), "red");    // the first frame
        CHECK_EQ(shot(360, 100), "white");  // the page next to the video
        // A move in time while the video does not play shows the frame of that time.
        eval("v.currentTime = 1.5; 0");
        runUntil(win.runLoop(), [&] { return shot(100, 100) == "blue"; });
        CHECK_EQ(shot(100, 100), "blue");
        CHECK_EQ(eval("[v.currentTime, v.paused, v.seeking].join()"), "\"1.5,true,false\"");
        eval("v.setAttribute('onplay', 'window.handlers = [1]'); v.onended = () => handlers.push(2); 0");
        eval("v.currentTime = 0; v.play().then(() => log.push('promise')); 0");
        runUntil(win.runLoop(), [&] { return eval("v.ended") == "true"; });
        CHECK_EQ(eval("[v.ended, v.paused, v.currentTime].join()"), "\"true,true,2\"");
        CHECK_EQ(eval("log.join()"), "\"loadedmetadata,canplay,seeked,promise,play,playing,seeked,pause,ended\"");
        CHECK_EQ(eval("handlers.join()"), "\"1,2\"");  // (onplay, onended)
        CHECK_EQ(shot(100, 100), "blue");  // the last frame
        // A canvas draws the frame of a video. (Script cannot read it: the page is of no origin.)
        CHECK_EQ(eval("const c = document.createElement('canvas'); c.width = c.height = 40; c.style.cssText = 'position:fixed;left:160px;top:30px';"
                      " document.body.append(c); const x = c.getContext('2d'); x.drawImage(v, 0, 0, 40, 40);"
                      " try { x.getImageData(5, 5, 1, 1); 'read' } catch (e) { e.name }"),
                 "\"SecurityError\"");
        CHECK_EQ(shot(360, 100), "blue");
        // A file that is no video: the error event, and play() fails.
        CHECK_EQ(eval("window.bad = ''; const a = new Audio('file:///C:/Windows/win.ini');"
                      " a.onerror = () => { bad += 'error' + a.error.code; }; a.play().then(() => { bad += ' played'; }, e => { bad += ' ' + e.name; }); 0"),
                 "0");
        runUntil(win.runLoop(), [&] { return eval("bad").find("Error") != std::string::npos; });
        CHECK_EQ(eval("bad"), "\"error4 NotSupportedError\"");
    }

    // The files of a server come through the loader of the engine (Sec-GPC), in parts, also from a server without byte
    // ranges: the media engine makes no request of its own.
    {
        std::ifstream in(WEBKIT_TEST_DATA "/red-blue.mp4", std::ios::binary);
        const std::string video((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // (5 MB of silence: 60 s of 44100 samples in 16 bits)
        std::string sound = "RIFF----WAVEfmt ";
        auto number = [&](std::uint32_t v, int bytes) {
            for (int i = 0; i < bytes; ++i)
                sound += char(v >> (8 * i) & 255);
        };
        const std::uint32_t samples = 60 * 44100 * 2;
        number(16, 4), number(1, 2), number(1, 2), number(44100, 4), number(88200, 4), number(2, 2), number(16, 2);
        sound += "data";
        number(samples, 4);
        sound.resize(sound.size() + samples);
        std::atomic<int> requests{0}, others{0};
        http::ServerConfig sc;
        sc.host = "127.0.0.1";
        sc.port = 0;
        sc.ioThreads = 1;
        http::Server server(sc);
        auto serve = [&](const std::string& body, const char* type, bool ranges) {
            return [&, type, ranges](http::HttpContext& c) {
                ++requests;
                if (c.request().headers.get("Sec-GPC") != "1")
                    ++others;
                const std::string range(c.request().headers.get("Range"));
                std::size_t from = 0, to = body.size() - 1;
                if (ranges && range.rfind("bytes=", 0) == 0) {
                    from = std::stoul(range.substr(6));
                    to = std::min<std::size_t>(std::stoul(range.substr(range.find('-') + 1)), body.size() - 1);
                    c.status(206).header("Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(body.size()));
                }
                c.bytes(body.data() + from, to - from + 1, type);
            };
        };
        server.onGet("/clip", serve(video, "video/mp4", true));
        server.onGet("/whole", serve(video, "video/mp4", false));
        server.onGet("/sound", serve(sound, "audio/wav", true));
        server.onGet("/sound-whole", serve(sound, "audio/wav", false));
        std::thread serverThread([&] { server.run(); });
        for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const std::string base = "http://127.0.0.1:" + std::to_string(server.boundPort());
        for (const std::string path : {"/clip", "/whole", "/sound", "/sound-whole", "/none"}) {
            WebView view(cfg);
            Done loaded;
            view.navigationDelegate = &loaded;
            view.loadHTMLString("<video id=v muted src='" + base + path + "'></video>", "about:blank");
            runUntil(win.runLoop(), [&] { return loaded.finished; });
            auto eval = [&](const std::string& js) {
                std::string out;
                view.evaluateJavaScript("const v = document.getElementById('v'); " + js, [&](const std::string& result, const Error* error) {
                    out = error ? "error: " + error->description : result;
                });
                runUntil(win.runLoop(), [&] { return !out.empty(); });
                return out;
            };
            if (path == "/none") {  // (404)
                runUntil(win.runLoop(), [&] { return eval("v.error ? v.error.code : 0") != "0"; });
                CHECK_EQ(eval("v.error ? v.error.code : 0"), "4");
                continue;
            }
            eval("v.play(); 0");  // (before the first bytes)
            runUntil(win.runLoop(), [&] { return eval("v.readyState") == "4"; });
            const bool sounds = path.rfind("/sound", 0) == 0;
            CHECK_EQ(eval("[v.readyState, Math.round(v.duration), v.videoWidth].join()"), sounds ? "\"4,60,0\"" : "\"4,2,160\"");
            if (sounds)
                eval("v.currentTime = 59; 0");  // (far from the parts that are there)
            runUntil(win.runLoop(), [&] { return eval("v.ended") == "true"; });
            CHECK_EQ(eval("[v.ended, v.error === null].join()"), "\"true,true\"");
        }
        CHECK(others.load() == 0);
        CHECK(requests.load() >= 5 && requests.load() < 20);
        {
            // A page that goes away while its file loads.
            WebView view(cfg);
            view.loadHTMLString("<audio autoplay muted src='" + base + "/sound'></audio>", "about:blank");
            const int before = requests.load();
            runUntil(win.runLoop(), [&] { return requests.load() > before; });
        }
        server.stop();
        serverThread.join();
    }

    // The keys of a text field as on Windows: Control moves and deletes by words, Control+Home goes to the start.
    WebView fieldView(cfg);
    Done fieldDone;
    fieldView.navigationDelegate = &fieldDone;
    fieldView.setFrame(300, 100);
    fieldView.loadHTMLString("<input id=f value='one two three'>", "about:blank");
    runUntil(win.runLoop(), [&] { return fieldDone.finished; });
    const auto evalField = [&](const std::string& source) {
        std::string out;
        bool got = false;
        fieldView.evaluateJavaScript(source, [&](const std::string& result, const Error*) {
            out = result;
            got = true;
        });
        runUntil(win.runLoop(), [&] { return got; });
        return out;
    };
    evalField("f.focus(); f.setSelectionRange(13, 13); 0");
    const auto key = [&](const char* name, int modifiers) {
        KeyEventInfo info;
        info.key = info.code = name;
        info.modifiers = modifiers;
        fieldView.keyDown(info);
    };
    key("ArrowLeft", ModifierControl);
    CHECK_EQ(evalField("f.selectionStart"), "8");
    key("Backspace", ModifierControl);
    CHECK_EQ(evalField("f.value + ' ' + f.selectionStart"), "\"one three 4\"");
    key("ArrowRight", ModifierControl | ModifierShift);
    CHECK_EQ(evalField("f.selectionStart + ',' + f.selectionEnd"), "\"4,9\"");
    key("Home", ModifierControl);
    CHECK_EQ(evalField("f.selectionStart + ',' + f.selectionEnd"), "\"0,0\"");

    // A drag of a file from another program, as OLE gives it to the window.
    {
        using Microsoft::WRL::ComPtr;
        CHECK(SUCCEEDED(OleInitialize(nullptr)));
        const std::filesystem::path path = std::filesystem::temp_directory_path() / L"webkit drop \xe9.pdf";
        std::ofstream(path, std::ios::binary) << "%PDF-1.4";
        ComPtr<IShellItem> item;
        ComPtr<IDataObject> data;
        CHECK(SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.GetAddressOf()))));
        CHECK(item && SUCCEEDED(item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(data.GetAddressOf()))));
        HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 300, 100, nullptr, nullptr, nullptr, nullptr);
        WebView view(cfg);
        Done done;
        view.navigationDelegate = &done;
        view.setFrame(300, 100);
        HWND window = static_cast<HWND>(view.nativeView());
        SetParent(window, parent);
        view.loadHTMLString("<style>body { margin: 0 }</style><div id=d style='height: 30px'></div><script>var out = '';"
                            "d.ondragover = (e) => e.preventDefault();"
                            "d.ondrop = (e) => { const f = e.dataTransfer.files[0]; out = f.name.length + f.name.slice(-4) + ' ' + f.type + ' ' + f.size; };</script>",
                            "about:blank");
        runUntil(win.runLoop(), [&] { return done.finished; });
        // (The property where OLE keeps the target of a window.)
        auto* target = static_cast<IDropTarget*>(GetPropW(window, L"OleDropTargetInterface"));
        CHECK(target != nullptr);
        if (target && data) {
            POINT in{5, 5}, below{5, 95};
            ClientToScreen(window, &in);
            ClientToScreen(window, &below);
            DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
            target->DragEnter(data.Get(), MK_LBUTTON, POINTL{below.x, below.y}, &effect);
            CHECK(effect == DROPEFFECT_NONE);
            effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
            target->DragOver(MK_LBUTTON, POINTL{in.x, in.y}, &effect);
            CHECK(effect == DROPEFFECT_COPY);
            effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
            target->Drop(data.Get(), 0, POINTL{in.x, in.y}, &effect);
            CHECK(effect == DROPEFFECT_COPY);
            std::string out;
            view.evaluateJavaScript("out", [&](const std::string& result, const Error*) { out = result; });
            runUntil(win.runLoop(), [&] { return !out.empty(); });
            CHECK_EQ(out, "\"17.pdf application/pdf 8\"");
        }
        std::error_code bad;
        std::filesystem::remove(path, bad);
        DestroyWindow(parent);
        OleUninitialize();
    }

    // Images for script, from a server with two names (two origins): the orientation of EXIF, an image that no script
    // holds, pixels of another origin, an SVG image and an ImageBitmap. And a typed array from a worker to a frame.
    {
        // (A TIFF of 2 x 1 pixels, red and blue, with the orientation 6: it is 1 x 2, red at the top.)
        auto two = [](unsigned v) { return std::string{char(v & 255), char(v >> 8)}; };
        auto entry = [&](unsigned tag, unsigned type, unsigned count, unsigned value) { return two(tag) + two(type) + two(count) + two(0) + two(value) + two(0); };
        std::string tiff = "II*" + std::string(1, '\0') + two(8) + two(0) + two(10);
        tiff += entry(256, 4, 1, 2) + entry(257, 4, 1, 1) + entry(258, 3, 3, 134) + entry(259, 3, 1, 1) + entry(262, 3, 1, 2) + entry(273, 4, 1, 140) +
                entry(274, 3, 1, 6) + entry(277, 3, 1, 3) + entry(278, 4, 1, 1) + entry(279, 4, 1, 6) + two(0) + two(0);
        tiff += two(8) + two(8) + two(8) + std::string("\xFF\0\0\0\0\xFF", 6);
        const auto turned = win.decodeImage(tiff);
        CHECK(turned && turned->width == 1 && turned->height == 2);
        std::vector<std::uint8_t> straight;
        CHECK(turned && turned->straightPixels(straight) && straight.size() == 8 && straight[0] == 255 && straight[2] == 0 && straight[4] == 0 && straight[6] == 255);

        const std::string png(reinterpret_cast<const char*>(kPng), sizeof(kPng));
        http::ServerConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        config.ioThreads = 1;
        http::Server server(config);
        std::atomic<int> origins{0};
        server.onGet("/plain.png", [&](http::HttpContext& c) { c.text(png, "image/png"); });
        server.onGet("/cors.png", [&](http::HttpContext& c) {
            if (!c.request().headers.get("Origin").empty())
                ++origins;
            c.header("Access-Control-Allow-Origin", "*").text(png, "image/png");
        });
        server.onGet("/w.js", [](http::HttpContext& c) { c.text("onmessage = (e) => postMessage(e.data);", "text/javascript"); });
        server.onGet("/frame", [](http::HttpContext& c) {
            c.text("<script>const w = new Worker('/w.js'); w.onmessage = (e) => parent.got(e.data instanceof Float32Array ? e.data.join() : 'other realm');"
                   " w.postMessage(new Float32Array([1.5, 2]));</script>", "text/html");
        });
        std::thread serverThread([&] { server.run(); });
        for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const std::string port = std::to_string(server.boundPort());
        WebView images(cfg);
        Done loaded;
        images.navigationDelegate = &loaded;
        images.setFrame(100, 100);
        images.loadHTMLString(
            "<script>window.log = {}; window.got = (v) => log.worker = v; const other = 'http://localhost:" + port + "';"
            "const pixel = (i, w = 1, h = 1) => { const c = document.createElement('canvas'); c.width = w; c.height = h; const x = c.getContext('2d'); x.drawImage(i, 0, 0); try { return x.getImageData(0, 0, 1, 1).data.join(); } catch (e) { return e.name; } };"
            "const get = (name, url, cors) => { const i = new Image(); if (cors) i.crossOrigin = cors; i.onload = () => log[name] = pixel(i); i.onerror = () => log[name] = 'error'; i.src = url; };"
            "get('same', '/plain.png'); get('other', other + '/plain.png'); get('cors', other + '/cors.png', 'anonymous'); get('refused', other + '/plain.png', 'anonymous');"
            "get('svg', 'data:image/svg+xml,<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\"><rect width=\"4\" height=\"4\" fill=\"%2300ff00\"/></svg>');"
            "createImageBitmap(new ImageData(new Uint8ClampedArray([1, 2, 3, 255]), 1, 1)).then((b) => log.bitmap = b.width + ':' + pixel(b));</script><iframe src=/frame></iframe>",
            "http://127.0.0.1:" + port + "/page");
        std::string result;
        const auto evaluate = [&](const std::string& js) {
            result.clear();
            images.evaluateJavaScript(js, [&](const std::string& r, const Error* error) { result = error ? "error: " + error->description : r; });
            runUntil(win.runLoop(), [&] { return !result.empty(); });
            return result;
        };
        runUntil(win.runLoop(), [&] { return evaluate("Object.keys(log).length") == "7"; });
        const std::string color = evaluate("log.same");
        CHECK(color.size() > 8 && color.find("255") != std::string::npos);
        CHECK_EQ(evaluate("log.cors"), color);
        CHECK(origins == 1);
        CHECK_EQ(evaluate("[log.other, log.refused, log.svg, log.bitmap, log.worker].join(' ')"), "\"SecurityError error 0,255,0,255 1:1,2,3,255 1.5,2\"");
        server.stop();
        serverThread.join();
    }
    return check::finish("windows");
}
