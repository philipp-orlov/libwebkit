// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The macOS platform: fonts with Core Text, images with ImageIO, drawing with Core Graphics, the run loop with
// CFRunLoop and the main dispatch queue.

#import <CoreFoundation/CoreFoundation.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "platform/mac/draw_mac.hpp"
#include "webkit/platform.hpp"

namespace webkit::platform {

namespace {

template <class T>
struct CF
{
    T ref = nullptr;
    CF() = default;
    explicit CF(T r) : ref(r) {}
    CF(const CF&) = delete;
    CF& operator=(const CF&) = delete;
    ~CF()
    {
        if (ref)
            CFRelease(ref);
    }
    operator T() const { return ref; }
};

CFStringRef makeString(std::string_view utf8)
{
    CFStringRef s = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(utf8.data()), CFIndex(utf8.size()),
                                            kCFStringEncodingUTF8, false);
    if (!s)  // (not UTF-8: the bytes as Latin-1)
        s = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(utf8.data()), CFIndex(utf8.size()),
                                    kCFStringEncodingISOLatin1, false);
    return s;
}

std::string lower(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return out;
}

/// The families of a font-family list, without quotes.
std::vector<std::string> families(std::string_view list)
{
    std::vector<std::string> out;
    std::string current;
    char quote = 0;
    for (char c : list) {
        if (quote) {
            if (c == quote)
                quote = 0;
            else
                current += c;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == ',') {
            out.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    out.push_back(current);
    for (std::string& f : out) {
        const std::size_t a = f.find_first_not_of(" \t\n");
        const std::size_t b = f.find_last_not_of(" \t\n");
        f = a == std::string::npos ? std::string() : f.substr(a, b - a + 1);
    }
    out.erase(std::remove(out.begin(), out.end(), std::string()), out.end());
    return out;
}

CGFloat weightTrait(int weight)
{
    static const CGFloat kTraits[] = {-0.8, -0.6, -0.4, 0, 0.23, 0.3, 0.4, 0.56, 0.62};
    const int i = std::clamp((weight + 50) / 100, 1, 9) - 1;
    return kTraits[i];
}

/// UTF-16 index → UTF-8 byte offset of the same text.
std::size_t utf8Offset(std::string_view utf8, CFIndex utf16)
{
    std::size_t i = 0;
    CFIndex units = 0;
    while (i < utf8.size() && units < utf16) {
        const std::uint8_t c = std::uint8_t(utf8[i]);
        const std::size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        units += len == 4 ? 2 : 1;
        i += len;
    }
    return std::min(i, utf8.size());
}

// ----------------------------------------------------------------------------------------------- fonts ---

class MacFont final : public Font
{
public:
    MacFont(FontDescription d, CTFontRef font) : Font(std::move(d)), font_(font)
    {
        metrics.ascent = float(CTFontGetAscent(font));
        metrics.descent = float(CTFontGetDescent(font));
        metrics.lineGap = float(CTFontGetLeading(font));
        metrics.xHeight = float(CTFontGetXHeight(font));
        metrics.spaceWidth = measure(" ");
    }
    ~MacFont() override { CFRelease(font_); }

    CTFontRef font() const { return font_; }

    CTLineRef line(std::string_view utf8, CGColorRef color, float letterSpacing) const
    {
        CF<CFStringRef> text(makeString(utf8));
        if (!text)
            return nullptr;
        const void* keys[3] = {kCTFontAttributeName, nullptr, nullptr};
        const void* values[3] = {font_, nullptr, nullptr};
        CFIndex n = 1;
        CF<CFNumberRef> kern(nullptr);
        if (color) {
            keys[n] = kCTForegroundColorAttributeName;
            values[n++] = color;
        }
        if (letterSpacing != 0) {
            const CGFloat k = letterSpacing;
            kern.ref = CFNumberCreate(nullptr, kCFNumberCGFloatType, &k);
            keys[n] = kCTKernAttributeName;
            values[n++] = kern.ref;
        }
        CF<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, n, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
        CF<CFAttributedStringRef> s(CFAttributedStringCreate(nullptr, text, attrs));
        return CTLineCreateWithAttributedString(s);
    }

    float measure(std::string_view utf8) override
    {
        if (utf8.empty())
            return 0;
        CF<CTLineRef> l(line(utf8, nullptr, 0));
        return l ? float(CTLineGetTypographicBounds(l, nullptr, nullptr, nullptr)) : 0;
    }

    std::size_t offsetForX(std::string_view utf8, float x) override
    {
        CF<CTLineRef> l(line(utf8, nullptr, 0));
        if (!l)
            return 0;
        const CFIndex index = CTLineGetStringIndexForPosition(l, CGPointMake(x, 0));
        return index == kCFNotFound ? utf8.size() : utf8Offset(utf8, index);
    }

private:
    CTFontRef font_;
};

class MacFonts final : public FontBackend
{
public:
    Font* font(const FontDescription& d) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = d.family + "|" + std::to_string(d.size) + "|" + std::to_string(d.weight) + (d.italic ? "i" : "");
        auto it = cache_.find(key);
        if (it != cache_.end())
            return it->second;
        CTFontRef ct = nullptr;
        for (const std::string& family : families(d.family)) {
            ct = create(family, d);
            if (ct)
                break;
        }
        if (!ct)
            ct = create("Times", d);
        if (!ct)
            ct = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, d.size, nullptr);
        auto font = std::make_unique<MacFont>(d, ct);
        Font* out = font.get();
        all_.push_back(std::move(font));
        cache_[key] = out;
        return out;
    }

    bool registerFont(const std::string& family, int weight, bool italic, const std::string& data) override
    {
        CF<CFDataRef> bytes(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(data.data()), CFIndex(data.size())));
        CTFontDescriptorRef descriptor = CTFontManagerCreateFontDescriptorFromData(bytes);
        if (!descriptor)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        web_[lower(family)].push_back(WebFace{weight, italic, descriptor});
        // Lookups made before the font came go again (the fonts stay: display lists may still use them).
        cache_.clear();
        return true;
    }

private:
    struct WebFace
    {
        int weight;
        bool italic;
        CTFontDescriptorRef descriptor;
    };

    CTFontRef create(const std::string& name, const FontDescription& d)
    {
        const std::string family = lower(name);
        // Web fonts first: the face of the nearest weight and the same style.
        auto web = web_.find(family);
        if (web != web_.end() && !web->second.empty()) {
            const WebFace* best = nullptr;
            int bestScore = 1 << 30;
            for (const WebFace& f : web->second) {
                const int score = std::abs(f.weight - d.weight) + (f.italic != d.italic ? 1000 : 0);
                if (score < bestScore) {
                    bestScore = score;
                    best = &f;
                }
            }
            CTFontRef font = CTFontCreateWithFontDescriptor(best->descriptor, d.size, nullptr);
            if (font && d.italic && !best->italic) {
                if (CTFontRef slanted = CTFontCreateCopyWithSymbolicTraits(font, d.size, nullptr, kCTFontItalicTrait, kCTFontItalicTrait)) {
                    CFRelease(font);
                    font = slanted;
                }
            }
            return font;
        }
        if (family == "system-ui" || family == "-apple-system" || family == "blinkmacsystemfont" || family == "ui-sans-serif") {
            CTFontRef base = CTFontCreateUIFontForLanguage(d.weight >= 600 ? kCTFontUIFontEmphasizedSystem : kCTFontUIFontSystem, d.size, nullptr);
            return withTraits(base, d);
        }
        if (family == "ui-monospace")
            return withTraits(CTFontCreateWithName(CFSTR("Menlo"), d.size, nullptr), d);
        std::string real = name;
        if (family == "serif" || family == "ui-serif")
            real = "Times";
        else if (family == "sans-serif")
            real = "Helvetica";
        else if (family == "monospace")
            real = "Menlo";
        else if (family == "cursive")
            real = "Apple Chancery";
        else if (family == "fantasy")
            real = "Papyrus";
        else if (family == "arial" || family == "helvetica neue")
            real = name;
        CF<CFStringRef> familyName(makeString(real));
        // A descriptor of the family with the weight and the slant; null when the system has no such family.
        CGFloat w = weightTrait(d.weight);
        CF<CFNumberRef> weight(CFNumberCreate(nullptr, kCFNumberCGFloatType, &w));
        const std::uint32_t symbolic = d.italic ? kCTFontItalicTrait : 0;
        CF<CFNumberRef> sym(CFNumberCreate(nullptr, kCFNumberSInt32Type, &symbolic));
        const void* traitKeys[] = {kCTFontWeightTrait, kCTFontSymbolicTrait};
        const void* traitValues[] = {weight.ref, sym.ref};
        CF<CFDictionaryRef> traits(CFDictionaryCreate(nullptr, traitKeys, traitValues, 2, &kCFTypeDictionaryKeyCallBacks,
                                                      &kCFTypeDictionaryValueCallBacks));
        const void* keys[] = {kCTFontFamilyNameAttribute, kCTFontTraitsAttribute};
        const void* values[] = {familyName.ref, traits.ref};
        CF<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
        CF<CTFontDescriptorRef> wanted(CTFontDescriptorCreateWithAttributes(attrs));
        const void* mandatory[] = {kCTFontFamilyNameAttribute};
        CF<CFSetRef> must(CFSetCreate(nullptr, mandatory, 1, &kCFTypeSetCallBacks));
        CF<CTFontDescriptorRef> match(CTFontDescriptorCreateMatchingFontDescriptor(wanted, must));
        if (!match)
            return nullptr;
        CTFontRef font = CTFontCreateWithFontDescriptor(match, d.size, nullptr);
        if (font && d.italic && !(CTFontGetSymbolicTraits(font) & kCTFontItalicTrait)) {
            if (CTFontRef slanted = CTFontCreateCopyWithSymbolicTraits(font, d.size, nullptr, kCTFontItalicTrait, kCTFontItalicTrait)) {
                CFRelease(font);
                font = slanted;
            }
        }
        return font;
    }

    static CTFontRef withTraits(CTFontRef base, const FontDescription& d)
    {
        if (!base)
            return nullptr;
        CTFontSymbolicTraits want = 0;
        if (d.weight >= 600)
            want |= kCTFontBoldTrait;
        if (d.italic)
            want |= kCTFontItalicTrait;
        if (!want)
            return base;
        CTFontRef copy = CTFontCreateCopyWithSymbolicTraits(base, d.size, nullptr, want, want);
        if (!copy)
            return base;
        CFRelease(base);
        return copy;
    }

    std::mutex mutex_;
    std::unordered_map<std::string, Font*> cache_;
    std::vector<std::unique_ptr<Font>> all_;
    std::unordered_map<std::string, std::vector<WebFace>> web_;
};

// ---------------------------------------------------------------------------------------------- images ---

class MacImage final : public Image
{
public:
    explicit MacImage(CGImageRef image) : image_(image)
    {
        width = int(CGImageGetWidth(image));
        height = int(CGImageGetHeight(image));
    }
    ~MacImage() override { CGImageRelease(image_); }
    CGImageRef image() const { return image_; }

private:
    CGImageRef image_;
};

// ------------------------------------------------------------------------------------------- run loop ---

class MacRunLoop final : public RunLoop
{
public:
    // Tasks and timers run in the default mode and while AppKit tracks the mouse (live resize, scrolling), but not
    // in the mode of a modal panel: an alert() panel blocks the script of its page, which must not run meanwhile.
    static CFArrayRef modes()
    {
        static CFArrayRef list = [] {
            const void* m[] = {kCFRunLoopDefaultMode, CFSTR("NSEventTrackingRunLoopMode")};
            return CFArrayCreate(nullptr, m, 2, &kCFTypeArrayCallBacks);
        }();
        return list;
    }

    void post(std::function<void()> task) override
    {
        auto shared = std::make_shared<std::function<void()>>(std::move(task));
        CFRunLoopPerformBlock(CFRunLoopGetMain(), modes(), ^{
            (*shared)();
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }

    std::uint64_t addTimer(double milliseconds, std::function<void()> task) override
    {
        const std::uint64_t id = ++next_;
        auto shared = std::make_shared<std::function<void()>>(std::move(task));
        CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler(
            nullptr, CFAbsoluteTimeGetCurrent() + std::max(0.0, milliseconds) / 1000.0, 0, 0, 0, ^(CFRunLoopTimerRef) {
                auto it = timers_.find(id);
                if (it == timers_.end())
                    return;
                CFRunLoopTimerRef self = it->second;
                timers_.erase(it);
                (*shared)();
                CFRunLoopTimerInvalidate(self);
                CFRelease(self);
            });
        timers_[id] = timer;
        for (CFIndex i = 0; i < CFArrayGetCount(modes()); ++i)
            CFRunLoopAddTimer(CFRunLoopGetMain(), timer, static_cast<CFStringRef>(CFArrayGetValueAtIndex(modes(), i)));
        return id;
    }

    void cancelTimer(std::uint64_t id) override
    {
        auto it = timers_.find(id);
        if (it == timers_.end())
            return;
        CFRunLoopTimerInvalidate(it->second);
        CFRelease(it->second);
        timers_.erase(it);
    }

    void run() override { CFRunLoopRun(); }
    void stop() override { CFRunLoopStop(CFRunLoopGetMain()); }

private:
    std::uint64_t next_ = 0;
    std::map<std::uint64_t, CFRunLoopTimerRef> timers_;
};

// ------------------------------------------------------------------------------------------- platform ---

class MacPlatform final : public Platform
{
public:
    RunLoop& runLoop() override { return loop_; }
    FontBackend& fonts() override { return fonts_; }

    std::shared_ptr<Image> decodeImage(const std::string& data) override
    {
        CF<CFDataRef> bytes(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(data.data()), CFIndex(data.size())));
        CF<CGImageSourceRef> source(CGImageSourceCreateWithData(bytes, nullptr));
        if (!source || CGImageSourceGetCount(source) == 0)
            return nullptr;
        CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
        if (!image)
            return nullptr;
        auto out = std::make_shared<MacImage>(image);
        out->frames = int(CGImageSourceGetCount(source));
        return out;
    }

    bool render(const DisplayList& list, int width, int height, float scale, Bitmap& out) override
    {
        if (width <= 0 || height <= 0)
            return false;
        CF<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        out.width = width;
        out.height = height;
        out.pixels.assign(std::size_t(width) * std::size_t(height) * 4, 0);
        CF<CGContextRef> context(CGBitmapContextCreate(out.pixels.data(), std::size_t(width), std::size_t(height), 8,
                                                       std::size_t(width) * 4, space,
                                                       kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big));
        if (!context)
            return false;
        CGContextTranslateCTM(context, 0, height);
        CGContextScaleCTM(context, scale, -scale);
        drawDisplayList(context, list);
        CGContextFlush(context);
        // Straight alpha, as Bitmap has it.
        for (std::size_t i = 0; i < out.pixels.size(); i += 4) {
            const unsigned a = out.pixels[i + 3];
            if (a == 0 || a == 255)
                continue;
            for (int k = 0; k < 3; ++k)
                out.pixels[i + std::size_t(k)] = std::uint8_t(std::min(255u, out.pixels[i + std::size_t(k)] * 255u / a));
        }
        return true;
    }

    std::string genericFamily(std::string_view generic) override
    {
        if (generic == "serif")
            return "Times";
        if (generic == "monospace")
            return "Menlo";
        if (generic == "cursive")
            return "Apple Chancery";
        if (generic == "fantasy")
            return "Papyrus";
        if (generic == "system-ui")
            return "system-ui";
        return "Helvetica";
    }

private:
    MacRunLoop loop_;
    MacFonts fonts_;
};

// ---------------------------------------------------------------------------------------------- drawing ---

CGColorRef makeColor(RGBA c)
{
    const CGFloat components[] = {c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0};
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return CGColorCreate(space, components);
}

void setFill(CGContextRef context, RGBA c) { CGContextSetRGBFillColor(context, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0); }
void setStroke(CGContextRef context, RGBA c) { CGContextSetRGBStrokeColor(context, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0); }

bool rounded(const float* r) { return r[0] > 0 || r[1] > 0 || r[2] > 0 || r[3] > 0; }

void addRoundedRect(CGMutablePathRef path, CGFloat x, CGFloat y, CGFloat w, CGFloat h, const float* radii, CGFloat shrink = 0)
{
    if (w < 0 || h < 0)
        return;
    CGFloat r[4];
    for (int i = 0; i < 4; ++i)
        r[i] = std::max<CGFloat>(0, radii[i] - shrink);
    // Radii that do not fit are scaled down together.
    CGFloat f = 1;
    if (r[0] + r[1] > w)
        f = std::min(f, w / (r[0] + r[1]));
    if (r[3] + r[2] > w)
        f = std::min(f, w / (r[3] + r[2]));
    if (r[0] + r[3] > h)
        f = std::min(f, h / (r[0] + r[3]));
    if (r[1] + r[2] > h)
        f = std::min(f, h / (r[1] + r[2]));
    for (CGFloat& v : r)
        v *= f;
    CGPathMoveToPoint(path, nullptr, x + r[0], y);
    CGPathAddLineToPoint(path, nullptr, x + w - r[1], y);
    CGPathAddArcToPoint(path, nullptr, x + w, y, x + w, y + r[1], r[1]);
    CGPathAddLineToPoint(path, nullptr, x + w, y + h - r[2]);
    CGPathAddArcToPoint(path, nullptr, x + w, y + h, x + w - r[2], y + h, r[2]);
    CGPathAddLineToPoint(path, nullptr, x + r[3], y + h);
    CGPathAddArcToPoint(path, nullptr, x, y + h, x, y + h - r[3], r[3]);
    CGPathAddLineToPoint(path, nullptr, x, y + r[0]);
    CGPathAddArcToPoint(path, nullptr, x, y, x + r[0], y, r[0]);
    CGPathCloseSubpath(path);
}

void fillShape(CGContextRef context, const DisplayItem& it)
{
    if (rounded(it.radii)) {
        CF<CGMutablePathRef> path(CGPathCreateMutable());
        addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
        CGContextAddPath(context, path);
        CGContextFillPath(context);
    } else {
        CGContextFillRect(context, CGRectMake(it.x, it.y, it.w, it.h));
    }
}

void drawBorder(CGContextRef context, const DisplayItem& it)
{
    const float* wd = it.widths;
    const bool same = wd[0] == wd[1] && wd[1] == wd[2] && wd[2] == wd[3] && std::memcmp(&it.colors[0], &it.colors[1], 4) == 0 &&
                      std::memcmp(&it.colors[1], &it.colors[2], 4) == 0 && std::memcmp(&it.colors[2], &it.colors[3], 4) == 0 &&
                      it.styles[0] == it.styles[1] && it.styles[1] == it.styles[2] && it.styles[2] == it.styles[3];
    if (same && wd[0] > 0 && (rounded(it.radii) || it.styles[0] == LineStyle::Dotted || it.styles[0] == LineStyle::Dashed)) {
        // One stroke along the middle of the border.
        CF<CGMutablePathRef> path(CGPathCreateMutable());
        addRoundedRect(path, it.x + wd[0] / 2, it.y + wd[0] / 2, it.w - wd[0], it.h - wd[0], it.radii, wd[0] / 2);
        CGContextSaveGState(context);
        setStroke(context, it.colors[0]);
        CGContextSetLineWidth(context, wd[0]);
        if (it.styles[0] == LineStyle::Dotted) {
            const CGFloat pattern[] = {0, wd[0] * 2};
            CGContextSetLineCap(context, kCGLineCapRound);
            CGContextSetLineDash(context, 0, pattern, 2);
        } else if (it.styles[0] == LineStyle::Dashed) {
            const CGFloat pattern[] = {wd[0] * 3, wd[0] * 3};
            CGContextSetLineDash(context, 0, pattern, 2);
        }
        CGContextAddPath(context, path);
        CGContextStrokePath(context);
        CGContextRestoreGState(context);
        return;
    }
    // Four trapezoids: the sides may differ in width and color.
    const CGFloat x0 = it.x, y0 = it.y, x1 = it.x + it.w, y1 = it.y + it.h;
    const CGPoint outer[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    const CGPoint inner[4] = {{x0 + wd[3], y0 + wd[0]}, {x1 - wd[1], y0 + wd[0]}, {x1 - wd[1], y1 - wd[2]}, {x0 + wd[3], y1 - wd[2]}};
    for (int side = 0; side < 4; ++side) {
        if (wd[side] <= 0 || it.colors[side].a == 0)
            continue;
        const int a = side, b = (side + 1) % 4;
        if (it.styles[side] == LineStyle::Double && wd[side] >= 3) {
            // Two lines of a third each.
            for (int part = 0; part < 2; ++part) {
                const CGFloat t0 = part == 0 ? 0 : 2.0 / 3, t1 = part == 0 ? 1.0 / 3 : 1;
                auto mix = [](CGPoint p, CGPoint q, CGFloat t) { return CGPointMake(p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t); };
                const CGPoint quad[4] = {mix(outer[a], inner[a], t0), mix(outer[b], inner[b], t0), mix(outer[b], inner[b], t1),
                                         mix(outer[a], inner[a], t1)};
                setFill(context, it.colors[side]);
                CGContextAddLines(context, quad, 4);
                CGContextClosePath(context);
                CGContextFillPath(context);
            }
            continue;
        }
        const CGPoint quad[4] = {outer[a], outer[b], inner[b], inner[a]};
        setFill(context, it.colors[side]);
        CGContextAddLines(context, quad, 4);
        CGContextClosePath(context);
        CGContextFillPath(context);
    }
}

void drawText(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    auto* font = static_cast<MacFont*>(it.font);
    if (!font || it.textLength == 0)
        return;
    CF<CGColorRef> color(makeColor(it.color));
    CF<CTLineRef> line(font->line(list.textOf(it), color, it.letterSpacing));
    if (!line)
        return;
    CGContextSaveGState(context);
    CGContextSetTextMatrix(context, CGAffineTransformMakeScale(1, -1));
    CGContextSetTextPosition(context, it.x, it.y);
    CTLineDraw(line, context);
    CGContextRestoreGState(context);
}

void drawImage(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    if (it.index >= list.images.size() || !list.images[it.index])
        return;
    auto* image = static_cast<MacImage*>(list.images[it.index].get());
    CGContextSaveGState(context);
    CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
    if (rounded(it.radii)) {
        CF<CGMutablePathRef> path(CGPathCreateMutable());
        addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
        CGContextAddPath(context, path);
        CGContextClip(context);
    }
    auto one = [&](CGFloat x, CGFloat y, CGFloat w, CGFloat h) {
        CGContextSaveGState(context);
        CGContextTranslateCTM(context, x, y + h);
        CGContextScaleCTM(context, 1, -1);
        CGContextDrawImage(context, CGRectMake(0, 0, w, h), image->image());
        CGContextRestoreGState(context);
    };
    if (it.tiled && it.tileW > 0.5f && it.tileH > 0.5f) {
        CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
        CGFloat startX = it.originX, startY = it.originY;
        while (startX > it.x)
            startX -= it.tileW;
        while (startY > it.y)
            startY -= it.tileH;
        int count = 0;
        for (CGFloat y = startY; y < it.y + it.h && count < 20000; y += it.tileH)
            for (CGFloat x = startX; x < it.x + it.w && count < 20000; x += it.tileW, ++count)
                one(x, y, it.tileW, it.tileH);
    } else {
        one(it.x, it.y, it.w, it.h);
    }
    CGContextRestoreGState(context);
}

void drawGradient(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    if (it.index >= list.gradients.size())
        return;
    const DisplayGradient& g = list.gradients[it.index];
    if (g.count == 0)
        return;
    std::vector<CGFloat> components, locations;
    for (int i = 0; i < g.count; ++i) {
        components.insert(components.end(), {g.colors[i].r / 255.0, g.colors[i].g / 255.0, g.colors[i].b / 255.0, g.colors[i].a / 255.0});
        locations.push_back(g.stops[i]);
    }
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CF<CGGradientRef> gradient(CGGradientCreateWithColorComponents(space, components.data(), locations.data(), g.count));
    CGContextSaveGState(context);
    if (rounded(it.radii)) {
        CF<CGMutablePathRef> path(CGPathCreateMutable());
        addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
        CGContextAddPath(context, path);
        CGContextClip(context);
    } else {
        CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
    }
    const CGFloat cx = it.x + it.w / 2, cy = it.y + it.h / 2;
    const CGGradientDrawingOptions extend = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
    if (g.radial) {
        // An ellipse to the farthest corner: a circle, scaled.
        const CGFloat rx = it.w / 2 * std::sqrt(2.0), ry = it.h / 2 * std::sqrt(2.0);
        CGContextTranslateCTM(context, cx, cy);
        if (rx > 0 && ry > 0)
            CGContextScaleCTM(context, 1, ry / rx);
        CGContextDrawRadialGradient(context, gradient, CGPointZero, 0, CGPointZero, rx, extend);
    } else {
        const CGFloat a = g.angle * M_PI / 180;
        const CGFloat dx = std::sin(a), dy = -std::cos(a);
        const CGFloat half = (std::abs(it.w * std::sin(a)) + std::abs(it.h * std::cos(a))) / 2;
        CGContextDrawLinearGradient(context, gradient, CGPointMake(cx - dx * half, cy - dy * half),
                                    CGPointMake(cx + dx * half, cy + dy * half), extend);
    }
    CGContextRestoreGState(context);
}

void drawPath(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    if (it.index >= list.paths.size())
        return;
    const DisplayPath& p = list.paths[it.index];
    if (p.verbBegin + p.verbCount > list.pathVerbs.size())
        return;
    CF<CGMutablePathRef> path(CGPathCreateMutable());
    std::size_t k = p.pointBegin;
    const std::size_t end = list.pathPoints.size();
    const float* pt = list.pathPoints.data();
    for (std::uint32_t i = 0; i < p.verbCount; ++i) {
        switch (list.pathVerbs[p.verbBegin + i]) {
        case DisplayPath::Move:
            if (k + 2 > end)
                return;
            CGPathMoveToPoint(path, nullptr, pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Line:
            if (k + 2 > end)
                return;
            CGPathAddLineToPoint(path, nullptr, pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Cubic:
            if (k + 6 > end)
                return;
            CGPathAddCurveToPoint(path, nullptr, pt[k], pt[k + 1], pt[k + 2], pt[k + 3], pt[k + 4], pt[k + 5]);
            k += 6;
            break;
        case DisplayPath::Close: CGPathCloseSubpath(path); break;
        }
    }
    if (p.fillGradient >= 0) {
        CGContextSaveGState(context);
        CGContextAddPath(context, path);
        if (p.evenOdd)
            CGContextEOClip(context);
        else
            CGContextClip(context);
        DisplayItem g = it;
        g.kind = DisplayItem::Kind::Gradient;
        g.index = std::uint32_t(p.fillGradient);
        std::fill(std::begin(g.radii), std::end(g.radii), 0.f);
        drawGradient(context, list, g);
        CGContextRestoreGState(context);
    } else if (p.fill.a) {
        setFill(context, p.fill);
        CGContextAddPath(context, path);
        if (p.evenOdd)
            CGContextEOFillPath(context);
        else
            CGContextFillPath(context);
    }
    if (p.stroke.a && p.strokeWidth > 0) {
        static const CGLineCap caps[] = {kCGLineCapButt, kCGLineCapRound, kCGLineCapSquare};
        static const CGLineJoin joins[] = {kCGLineJoinMiter, kCGLineJoinRound, kCGLineJoinBevel};
        CGContextSaveGState(context);
        setStroke(context, p.stroke);
        CGContextSetLineWidth(context, p.strokeWidth);
        CGContextSetLineCap(context, caps[std::min<int>(p.lineCap, 2)]);
        CGContextSetLineJoin(context, joins[std::min<int>(p.lineJoin, 2)]);
        CGContextAddPath(context, path);
        CGContextStrokePath(context);
        CGContextRestoreGState(context);
    }
}

void drawShadow(CGContextRef context, const DisplayItem& it)
{
    // The shape goes far off to one side; only its shadow lands here.
    const CGFloat far = 100000;
    CGContextSaveGState(context);
    const CGAffineTransform ctm = CGContextGetCTM(context);
    const CGSize offset = CGSizeApplyAffineTransform(CGSizeMake(far + it.dx, it.dy), ctm);
    const CGFloat scale = std::sqrt(std::abs(ctm.a * ctm.d - ctm.b * ctm.c));
    CF<CGColorRef> color(makeColor(it.color));
    CF<CGMutablePathRef> box(CGPathCreateMutable());
    addRoundedRect(box, it.x, it.y, it.w, it.h, it.radii);
    if (!it.inset) {
        // Not under the box itself.
        CF<CGMutablePathRef> outside(CGPathCreateMutable());
        CGPathAddRect(outside, nullptr, CGRectMake(it.x - far / 10, it.y - far / 10, it.w + far / 5, it.h + far / 5));
        CGPathAddPath(outside, nullptr, box);
        CGContextAddPath(context, outside);
        CGContextEOClip(context);
        CGContextSetShadowWithColor(context, offset, it.blur * scale, color);
        CF<CGMutablePathRef> shape(CGPathCreateMutable());
        float r[4];
        for (int i = 0; i < 4; ++i)
            r[i] = it.radii[i] > 0 ? it.radii[i] + it.spread : 0;
        addRoundedRect(shape, it.x - it.spread - far, it.y - it.spread, it.w + 2 * it.spread, it.h + 2 * it.spread, r);
        CGContextAddPath(context, shape);
        setFill(context, it.color);
        CGContextFillPath(context);
    } else {
        CGContextAddPath(context, box);
        CGContextClip(context);
        CGContextSetShadowWithColor(context, offset, it.blur * scale, color);
        CF<CGMutablePathRef> frame(CGPathCreateMutable());
        CGPathAddRect(frame, nullptr, CGRectMake(it.x - far - it.w, it.y - it.h - far / 10, it.w * 3 + far / 5, it.h * 3 + far / 5));
        float r[4];
        for (int i = 0; i < 4; ++i)
            r[i] = std::max(0.f, it.radii[i] - it.spread);
        addRoundedRect(frame, it.x + it.spread - far, it.y + it.spread, it.w - 2 * it.spread, it.h - 2 * it.spread, r);
        CGContextAddPath(context, frame);
        setFill(context, it.color);
        CGContextEOFillPath(context);
    }
    CGContextRestoreGState(context);
}

void drawLine(CGContextRef context, const DisplayItem& it)
{
    const CGFloat thick = std::max(1.f, it.h);
    switch (it.lineStyle) {
    case LineStyle::Solid:
        setFill(context, it.color);
        CGContextFillRect(context, CGRectMake(it.x, it.y, it.w, thick));
        break;
    case LineStyle::Double:
        setFill(context, it.color);
        CGContextFillRect(context, CGRectMake(it.x, it.y, it.w, thick));
        CGContextFillRect(context, CGRectMake(it.x, it.y + thick * 2, it.w, thick));
        break;
    case LineStyle::Dotted:
    case LineStyle::Dashed: {
        CGContextSaveGState(context);
        setStroke(context, it.color);
        CGContextSetLineWidth(context, thick);
        const CGFloat pattern[] = {it.lineStyle == LineStyle::Dotted ? thick : thick * 3, it.lineStyle == LineStyle::Dotted ? thick : thick * 2};
        CGContextSetLineDash(context, 0, pattern, 2);
        CGContextMoveToPoint(context, it.x, it.y + thick / 2);
        CGContextAddLineToPoint(context, it.x + it.w, it.y + thick / 2);
        CGContextStrokePath(context);
        CGContextRestoreGState(context);
        break;
    }
    case LineStyle::Wavy: {
        CGContextSaveGState(context);
        setStroke(context, it.color);
        CGContextSetLineWidth(context, thick);
        const CGFloat amp = thick * 1.5, step = thick * 3;
        CGContextMoveToPoint(context, it.x, it.y + amp);
        for (CGFloat x = it.x; x < it.x + it.w; x += step * 2) {
            CGContextAddQuadCurveToPoint(context, x + step / 2, it.y - amp, x + step, it.y + amp);
            CGContextAddQuadCurveToPoint(context, x + step * 1.5, it.y + amp * 3, x + step * 2, it.y + amp);
        }
        CGContextStrokePath(context);
        CGContextRestoreGState(context);
        break;
    }
    }
}

}  // namespace

void drawDisplayList(CGContextRef context, const DisplayList& list)
{
    CGContextSaveGState(context);
    setFill(context, list.background);
    CGContextFillRect(context, CGRectMake(0, 0, std::max(list.width, 1.f), std::max(list.height, 1.f)));
    CGContextSetShouldSmoothFonts(context, true);
    CGContextSetShouldAntialias(context, true);
    // What each Restore undoes: true for a layer of opacity.
    std::vector<bool> layers;
    for (const DisplayItem& it : list.items) {
        switch (it.kind) {
        case DisplayItem::Kind::Rect:
            setFill(context, it.color);
            fillShape(context, it);
            break;
        case DisplayItem::Kind::Border: drawBorder(context, it); break;
        case DisplayItem::Kind::Text: drawText(context, list, it); break;
        case DisplayItem::Kind::Image: drawImage(context, list, it); break;
        case DisplayItem::Kind::Gradient: drawGradient(context, list, it); break;
        case DisplayItem::Kind::Shadow: drawShadow(context, it); break;
        case DisplayItem::Kind::Path: drawPath(context, list, it); break;
        case DisplayItem::Kind::Line: drawLine(context, it); break;
        case DisplayItem::Kind::Clip: {
            CGContextSaveGState(context);
            layers.push_back(false);
            if (rounded(it.radii)) {
                CF<CGMutablePathRef> path(CGPathCreateMutable());
                addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
                CGContextAddPath(context, path);
                CGContextClip(context);
            } else {
                CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
            }
            break;
        }
        case DisplayItem::Kind::Opacity:
            CGContextSaveGState(context);
            CGContextSetAlpha(context, std::clamp(it.alpha, 0.f, 1.f));
            CGContextBeginTransparencyLayer(context, nullptr);
            layers.push_back(true);
            break;
        case DisplayItem::Kind::Transform:
            CGContextSaveGState(context);
            layers.push_back(false);
            CGContextConcatCTM(context, CGAffineTransformMake(it.m[0], it.m[1], it.m[2], it.m[3], it.m[4], it.m[5]));
            break;
        case DisplayItem::Kind::Restore:
            if (layers.empty())
                break;
            if (layers.back())
                CGContextEndTransparencyLayer(context);
            layers.pop_back();
            CGContextRestoreGState(context);
            break;
        }
    }
    while (!layers.empty()) {
        if (layers.back())
            CGContextEndTransparencyLayer(context);
        layers.pop_back();
        CGContextRestoreGState(context);
    }
    CGContextRestoreGState(context);
}

Platform& defaultPlatform()
{
    static MacPlatform platform;
    return platform;
}

}  // namespace webkit::platform
