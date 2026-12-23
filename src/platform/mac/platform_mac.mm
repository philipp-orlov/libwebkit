// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The macOS platform: fonts with Core Text, images with ImageIO, drawing with Core Graphics, the run loop with
// CFRunLoop and the main dispatch queue.

#import <AppKit/AppKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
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
    bool quoted = false;
    // (A generic name in quotes is the name of a font, and no font has such a name: it is left out.)
    auto push = [&] {
        const std::size_t start = current.find_first_not_of(" \t\n");
        const std::string name = lower(start == std::string::npos ? std::string() : current.substr(start));
        if (!(quoted && (name == "serif" || name == "sans-serif" || name == "monospace" || name == "cursive" || name == "fantasy")))
            out.push_back(current);
        current.clear();
        quoted = false;
    };
    for (char c : list) {
        if (quote) {
            if (c == quote)
                quote = 0;
            else
                current += c;
        } else if (c == '"' || c == '\'') {
            quote = c;
            quoted = true;
        } else if (c == ',') {
            push();
        } else {
            current += c;
        }
    }
    push();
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
    /// `bold`: the family has no bold face for the bold weight that the description asks for: the glyphs are made
    /// bolder here, and each is wider by 1/36 of the font size (as Safari does).
    /// `slant`: the family has no italic face for the italic that the description asks for: the glyphs are drawn
    /// slanted, and their widths stay those of the upright face (as Safari does).
    MacFont(FontDescription d, CTFontRef font, bool bold, bool slant)
        : Font(std::move(d)), font_(font), bold_(bold ? description.size / 36 : 0), slant_(slant)
    {
        // (font-size: 0 gives text no size at all; Core Text would use its default size for it.)
        if (description.size <= 0)
            return;
        // As Safari's engine has them: Times, Helvetica and Courier get 15% more ascent (they have no line gap, and
        // pages were made for the line height that they have with it), and each metric is a whole number of px.
        float ascent = float(CTFontGetAscent(font));
        const float descent = float(CTFontGetDescent(font));
        CF<CFStringRef> family(CTFontCopyFamilyName(font));
        if (family.ref && (CFEqual(family.ref, CFSTR("Times")) || CFEqual(family.ref, CFSTR("Helvetica")) ||
                           CFEqual(family.ref, CFSTR("Courier"))))
            ascent += std::floor((ascent + descent) * 0.15f + 0.5f);
        metrics.ascent = std::round(ascent);
        metrics.descent = std::round(descent);
        metrics.lineGap = std::round(float(CTFontGetLeading(font)));
        metrics.xHeight = float(CTFontGetXHeight(font));
        // The x-height is the top of the glyph of "x" when the font has one, as in Safari's engine (the value of the
        // font's table can differ).
        const UniChar x = 'x';
        CGGlyph xGlyph = 0;
        if (CTFontGetGlyphsForCharacters(font, &x, &xGlyph, 1) && xGlyph)
            metrics.xHeight = float(CGRectGetMaxY(CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationDefault, &xGlyph, nullptr, 1)));
        metrics.capHeight = float(CTFontGetCapHeight(font));
        metrics.spaceWidth = measure(" ");
        // The character width of text fields, as Safari's engine has it: the average width from the OS/2 table and the
        // width of the font's bounding box; for system fonts and some old families, the width of "0" only.
        static const char* const kNoAverage[] = {
            "American Typewriter", "Arial Hebrew", "Chalkboard", "Cochin", "Corsiva Hebrew", "Courier", "Euphemia UCAS",
            "Geneva", "Gill Sans", "Hei", "Helvetica", "Hoefler Text", "Inai Mathi", "Kai", "Lucida Grande", "Marker Felt",
            "Monaco", "Mshtakan", "New Peninim MT", "Osaka", "Raanana", "Sathu", "Symbol", "Times", "Apple Braille",
            "Apple LiGothic", "Apple LiSung", "Apple Symbols", "AppleGothic", "AppleMyungjo"};
        bool average = family.ref != nullptr;
        if (average) {
            char name[128] = "";
            CFStringGetCString(family.ref, name, sizeof name, kCFStringEncodingUTF8);
            average = name[0] != '.' && name[0] != '\0';
            for (const char* n : kNoAverage)
                average = average && std::strcmp(n, name) != 0;
        }
        metrics.avgCharWidth = measure("0");
        if (average) {
            CF<CFDataRef> os2(CTFontCopyTable(font, kCTFontTableOS2, kCTFontTableOptionNoOptions));
            const unsigned unitsPerEm = CTFontGetUnitsPerEm(font);
            if (os2.ref && CFDataGetLength(os2.ref) >= 4 && unitsPerEm) {
                const UInt8* p = CFDataGetBytePtr(os2.ref);
                const std::int16_t xAvgCharWidth = std::int16_t((p[2] << 8) | p[3]);
                metrics.avgCharWidth = std::round(float(xAvgCharWidth) / float(unitsPerEm) * description.size);
                metrics.maxCharWidth = std::round(float(CTFontGetBoundingBox(font).size.width));
            }
        }
    }
    ~MacFont() override
    {
        for (auto& entry : lines_)
            CFRelease(entry.second);
        CFRelease(font_);
    }

    CTFontRef font() const { return font_; }
    /// How far a glyph leans to the right for each unit of its height (an italic that the font does not have).
    CGFloat slant() const { return slant_ ? 0.21 : 0; }

    /// Draws the line at (x, y) in `color`. A bold that the font does not have draws the line a second time, 4.9% of
    /// the font size to the right: Safari's bold is wider by that much, and not taller.
    void draw(CGContextRef context, CTLineRef line, CGColorRef color, CGFloat x, CGFloat y) const
    {
        CGContextSetFillColorWithColor(context, color);
        CGContextSetTextMatrix(context, CGAffineTransformMake(1, 0, slant(), -1, 0, 0));
        CGContextSetTextPosition(context, x, y);
        CTLineDraw(line, context);
        if (bold_ > 0) {
            CGContextSetTextPosition(context, x + 0.049 * description.size, y);
            CTLineDraw(line, context);
        }
    }

    /// The text as a line of glyphs (retained: release it). It draws in the fill color of the context. The font keeps
    /// the lines that it made: layout measures each word, and each frame draws the same text again, and to make a line
    /// (shaping, kerning) costs much more than to draw it.
    CTLineRef line(std::string_view utf8, float letterSpacing) const
    {
        if (description.size <= 0)
            return nullptr;
        std::string key(reinterpret_cast<const char*>(&letterSpacing), sizeof letterSpacing);
        key.append(utf8.data(), utf8.size());
        std::lock_guard<std::mutex> lock(linesMutex_);
        auto found = lines_.find(key);
        if (found != lines_.end())
            return static_cast<CTLineRef>(CFRetain(found->second));
        CTLineRef made = makeLine(utf8, letterSpacing);
        if (!made)
            return nullptr;
        if (lines_.size() >= kMaxLines) {
            for (auto& entry : lines_)
                CFRelease(entry.second);
            lines_.clear();
        }
        lines_.emplace(std::move(key), made);
        return static_cast<CTLineRef>(CFRetain(made));
    }

    float measure(std::string_view utf8) override
    {
        if (utf8.empty())
            return 0;
        CF<CTLineRef> l(line(utf8, 0));
        return l ? float(CTLineGetTypographicBounds(l, nullptr, nullptr, nullptr)) : 0;
    }

    std::size_t offsetForX(std::string_view utf8, float x) override
    {
        CF<CTLineRef> l(line(utf8, 0));
        if (!l)
            return 0;
        const CFIndex index = CTLineGetStringIndexForPosition(l, CGPointMake(x, 0));
        return index == kCFNotFound ? utf8.size() : utf8Offset(utf8, index);
    }

private:
    CTLineRef makeLine(std::string_view utf8, float letterSpacing) const
    {
        CF<CFStringRef> text(makeString(utf8));
        if (!text)
            return nullptr;
        const void* keys[4] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, nullptr, nullptr};
        const void* values[4] = {font_, kCFBooleanTrue, nullptr, nullptr};
        CFIndex n = 2;
        CF<CFNumberRef> kern(nullptr);
        letterSpacing += bold_;
        // (A kern attribute, also one of 0, turns the kerning of the font off: font-kerning: none comes as "kern=0".)
        if (letterSpacing != 0 || description.features.find("kern=0") != std::string::npos) {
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

    CTFontRef font_;
    float bold_ = 0;
    bool slant_ = false;
    static constexpr std::size_t kMaxLines = 4096;  ///< then the font starts again with none
    mutable std::mutex linesMutex_;
    mutable std::unordered_map<std::string, CTLineRef> lines_;  ///< by the letter spacing and the text
};

class MacFonts final : public FontBackend
{
public:
    Font* font(const FontDescription& d) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = d.family + "|" + std::to_string(d.size) + "|" + std::to_string(d.weight) + (d.italic ? "i" : "") + "|" + d.features;
        auto it = cache_.find(key);
        if (it != cache_.end())
            return it->second;
        CTFontRef ct = nullptr;
        bool bold = false;   // the face is not bold and the description is
        bool slant = false;  // the face is not italic and the description is
        for (const std::string& family : families(d.family)) {
            ct = create(family, d, bold, slant);
            if (ct)
                break;
        }
        if (!ct)
            ct = create("Times", d, bold, slant);
        if (!ct)
            ct = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, d.size, nullptr);
        if (!d.features.empty())
            ct = withFeatures(ct, d.features);
        auto font = std::make_unique<MacFont>(d, ct, bold, slant);
        Font* out = font.get();
        all_.push_back(std::move(font));
        cache_[key] = out;
        return out;
    }

    /// A web font for use: a variable font at the weight of its @font-face rule (one file serves several weights).
    /// Takes the font over.
    static CTFontRef adjustedWebFont(CTFontRef font, CGFloat size, int weight)
    {
        CF<CTFontDescriptorRef> descriptor;
        if (CF<CFArrayRef> axes{CTFontCopyVariationAxes(font)}; axes.ref) {
            for (CFIndex i = 0; i < CFArrayGetCount(axes); ++i) {
                auto axis = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(axes, i));
                auto id = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisIdentifierKey));
                std::int64_t tag = 0;
                if (!id || !CFNumberGetValue(id, kCFNumberSInt64Type, &tag) || tag != 0x77676874)  // 'wght'
                    continue;
                double low = 1, high = 1000;
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisMinimumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &low);
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisMaximumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &high);
                CF<CTFontDescriptorRef> own(CTFontCopyFontDescriptor(font));
                if (!descriptor.ref)
                    descriptor.ref = CTFontDescriptorCreateCopyWithVariation(own, id, std::clamp(double(weight), low, high));
            }
        }
        if (!descriptor.ref)
            return font;
        CTFontRef out = CTFontCreateCopyWithAttributes(font, size, nullptr, descriptor);
        if (!out)
            return font;
        CFRelease(font);
        return out;
    }

    bool registerFont(const std::string& family, int weight, bool italic, const std::string& data,
                      const std::vector<std::pair<char32_t, char32_t>>& ranges, int weightMax, float sizeAdjust) override
    {
        CF<CFDataRef> bytes(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(data.data()), CFIndex(data.size())));
        CTFontDescriptorRef descriptor = CTFontManagerCreateFontDescriptorFromData(bytes);
        if (!descriptor)
            return false;
        bool latin = ranges.empty();
        for (const auto& [first, last] : ranges)
            latin = latin || (first <= U'a' && U'a' <= last);
        if (weightMax < 0) {
            // No font-weight in the rule: a variable font has the weights of its weight axis.
            CF<CTFontRef> font(CTFontCreateWithFontDescriptor(descriptor, 16, nullptr));
            CF<CFArrayRef> axes(font.ref ? CTFontCopyVariationAxes(font) : nullptr);
            for (CFIndex i = 0, n = axes.ref ? CFArrayGetCount(axes) : 0; i < n; ++i) {
                auto axis = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(axes, i));
                auto id = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisIdentifierKey));
                std::int64_t tag = 0;
                if (!id || !CFNumberGetValue(id, kCFNumberSInt64Type, &tag) || tag != 0x77676874)  // 'wght'
                    continue;
                double low = weight, high = weight;
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisMinimumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &low);
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(axis, kCTFontVariationAxisMaximumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &high);
                weight = int(low);
                weightMax = int(high);
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        web_[lower(family)].push_back(WebFace{weight, std::max(weight, weightMax), italic, latin, sizeAdjust, descriptor});
        // Lookups made before the font came go again (the fonts stay: display lists may still use them).
        cache_.clear();
        return true;
    }

private:
    struct WebFace
    {
        int weight;
        int weightMax;  ///< more than `weight` for a variable font that has each weight of the range
        bool italic;
        bool latin;  ///< its unicode-range has the Latin letters (or there is no range)
        float sizeAdjust;
        CTFontDescriptorRef descriptor;
    };

    CTFontRef create(const std::string& name, const FontDescription& d, bool& bold, bool& slant)
    {
        bold = false;
        slant = false;
        const std::string family = lower(name);
        // Web fonts first: the face of the nearest weight and the same style, for Latin text when the family comes in
        // parts by unicode-range. The other parts of that weight and style give the characters it does not have.
        auto web = web_.find(family);
        if (web != web_.end() && !web->second.empty()) {
            const WebFace* best = nullptr;
            int bestScore = 1 << 30;
            for (const WebFace& f : web->second) {
                const int score = std::abs(std::clamp(d.weight, f.weight, f.weightMax) - d.weight) +
                                  (f.italic != d.italic ? 1000 : 0) + (f.latin ? 0 : 2000);
                if (score < bestScore) {
                    bestScore = score;
                    best = &f;
                }
            }
            CF<CFMutableArrayRef> parts(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
            for (const WebFace& f : web->second)
                if (&f != best && f.weight == best->weight && f.italic == best->italic)
                    CFArrayAppendValue(parts, f.descriptor);
            const CGFloat size = d.size * best->sizeAdjust;
            bold = d.weight >= 600 && best->weightMax < 600;
            CTFontRef font = nullptr;
            if (CFArrayGetCount(parts) > 0) {
                const void* keys[] = {kCTFontCascadeListAttribute};
                const void* values[] = {parts};
                CF<CFDictionaryRef> attributes(CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                                  &kCFTypeDictionaryValueCallBacks));
                CF<CTFontDescriptorRef> withParts(CTFontDescriptorCreateCopyWithAttributes(best->descriptor, attributes));
                font = CTFontCreateWithFontDescriptor(withParts, size, nullptr);
            } else {
                font = CTFontCreateWithFontDescriptor(best->descriptor, size, nullptr);
            }
            slant = d.italic && !best->italic;
            return font ? adjustedWebFont(font, size, std::clamp(d.weight, best->weight, best->weightMax)) : font;
        }
        if (family == "system-ui" || family == "-apple-system" || family == "blinkmacsystemfont" || family == "ui-sans-serif") {
            // The system font has each weight, on its weight axis.
            FontDescription slant = d;
            slant.weight = 400;
            CTFontRef base = withTraits(CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, d.size, nullptr), slant);
            return base ? adjustedWebFont(base, d.size, d.weight) : nullptr;
        }
        if (family == "ui-monospace" || family == "ui-serif" || family == "ui-rounded") {
            // The system font in its other designs (SF Mono, New York, SF Rounded).
            NSFontDescriptorSystemDesign design = family == "ui-monospace" ? NSFontDescriptorSystemDesignMonospaced
                                                  : family == "ui-serif"   ? NSFontDescriptorSystemDesignSerif
                                                                           : NSFontDescriptorSystemDesignRounded;
            NSFont* system = [NSFont systemFontOfSize:d.size weight:NSFontWeightRegular];
            NSFontDescriptor* descriptor = [system.fontDescriptor fontDescriptorWithDesign:design];
            NSFont* designed = descriptor ? [NSFont fontWithDescriptor:descriptor size:d.size] : nil;
            if (designed) {
                FontDescription slant = d;
                slant.weight = 400;  // (the weight is on the weight axis of the font)
                return adjustedWebFont(withTraits((CTFontRef)CFRetain((__bridge CFTypeRef)designed), slant), d.size, d.weight);
            }
            return withTraits(CTFontCreateWithName(family == "ui-serif" ? CFSTR("Times") : CFSTR("Menlo"), d.size, nullptr), d);
        }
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
        // The faces of the family; none when the system has no such family.
        const void* keys[] = {kCTFontFamilyNameAttribute};
        const void* values[] = {familyName.ref};
        CF<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
        CF<CTFontDescriptorRef> wanted(CTFontDescriptorCreateWithAttributes(attrs));
        CF<CFSetRef> must(CFSetCreate(nullptr, keys, 1, &kCFTypeSetCallBacks));
        CF<CFArrayRef> faces(CTFontDescriptorCreateMatchingFontDescriptors(wanted, must));
        // The face for the weight, as CSS chooses it: the weight itself; for 400 and 500 the other one of the two next;
        // then the nearest lighter face for a weight up to 500 and the nearest bolder face above it; then the others.
        // A face of the slant and of the normal width goes before the others.
        auto cost = [&](int face) {
            const int w = d.weight;
            if (face == w)
                return 0;
            if (w >= 400 && w <= 500) {
                if (face > w && face <= 500)
                    return face - w;
                return face < w ? 1000 + w - face : 2000 + face - w;
            }
            if (w < 400)
                return face < w ? w - face : 1000 + face - w;
            return face > w ? face - w : 1000 + w - face;
        };
        CTFontDescriptorRef match = nullptr;
        int best = 0, bestWeight = 400;
        for (CFIndex i = 0, n = faces ? CFArrayGetCount(faces) : 0; i < n; ++i) {
            CTFontDescriptorRef face = CTFontDescriptorRef(CFArrayGetValueAtIndex(faces, i));
            CF<CFDictionaryRef> traits(CFDictionaryRef(CTFontDescriptorCopyAttribute(face, kCTFontTraitsAttribute)));
            CGFloat weight = 0, width = 0;
            std::uint32_t symbolic = 0;
            if (traits) {
                if (CFNumberRef v = CFNumberRef(CFDictionaryGetValue(traits, kCTFontWeightTrait)))
                    CFNumberGetValue(v, kCFNumberCGFloatType, &weight);
                if (CFNumberRef v = CFNumberRef(CFDictionaryGetValue(traits, kCTFontWidthTrait)))
                    CFNumberGetValue(v, kCFNumberCGFloatType, &width);
                if (CFNumberRef v = CFNumberRef(CFDictionaryGetValue(traits, kCTFontSymbolicTrait)))
                    CFNumberGetValue(v, kCFNumberSInt32Type, &symbolic);
            }
            int css = 100;
            for (int k = 2; k <= 9; ++k)
                if (std::abs(weightTrait(k * 100) - weight) < std::abs(weightTrait(css) - weight))
                    css = k * 100;
            // The weight of the font's OS/2 table goes before the trait, as in Safari's engine (Avenir Heavy is 900
            // and Avenir Black is 800 there).
            if (CF<CTFontRef> font{CTFontCreateWithFontDescriptor(face, 0, nullptr)}; font.ref)
                if (CF<CFDataRef> os2{CTFontCopyTable(font, kCTFontTableOS2, kCTFontTableOptionNoOptions)}; os2.ref && CFDataGetLength(os2) > 5) {
                    const UInt8* bytes = CFDataGetBytePtr(os2);
                    const int own = (bytes[4] << 8) | bytes[5];
                    if (own >= 1 && own <= 1000)
                        css = own;
                }
            const int score = cost(css) + (bool(symbolic & kCTFontItalicTrait) != d.italic ? 10000 : 0) + (std::abs(width) > 0.05 ? 20000 : 0);
            if (!match || score < best) {
                match = face;
                best = score;
                bestWeight = css;
            }
        }
        if (!match)
            return nullptr;
        bold = d.weight >= 600 && bestWeight < 600;
        CTFontRef font = CTFontCreateWithFontDescriptor(match, d.size, nullptr);
        slant = font && d.italic && !(CTFontGetSymbolicTraits(font) & kCTFontItalicTrait);
        return font;
    }

    /// The font with the OpenType features "tag=value,tag=value" set. Takes the font over.
    static CTFontRef withFeatures(CTFontRef base, const std::string& features)
    {
        CF<CFMutableArrayRef> list(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
        for (std::string_view rest = features; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view one = rest.substr(0, comma);
            rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
            if (one.size() < 6 || one[0] == '@')
                continue;
            CF<CFStringRef> tag(makeString(one.substr(0, 4)));
            const int v = std::atoi(std::string(one.substr(5)).c_str());
            CF<CFNumberRef> value(CFNumberCreate(nullptr, kCFNumberIntType, &v));
            const void* keys[2] = {kCTFontOpenTypeFeatureTag, kCTFontOpenTypeFeatureValue};
            const void* values[2] = {tag.ref, value.ref};
            CF<CFDictionaryRef> setting(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks));
            CFArrayAppendValue(list, setting.ref);
        }
        // The variations ("@tag=value"): the axes of the font at these values, with the values that the font has
        // already (the weight of a web font). A value at the default of its axis is left out, as Safari does (the
        // optical size then follows the font size).
        CF<CFArrayRef> axes(CTFontCopyVariationAxes(base));
        auto atDefault = [&](std::int64_t axis, double value) {
            for (CFIndex i = 0, n = axes ? CFArrayGetCount(axes) : 0; i < n; ++i) {
                auto info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(axes, i));
                auto id = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCTFontVariationAxisIdentifierKey));
                std::int64_t tag = 0;
                if (!id || !CFNumberGetValue(id, kCFNumberSInt64Type, &tag) || tag != axis)
                    continue;
                double low = value, high = value, normal = value;
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCTFontVariationAxisMinimumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &low);
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCTFontVariationAxisMaximumValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &high);
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCTFontVariationAxisDefaultValueKey)))
                    CFNumberGetValue(v, kCFNumberDoubleType, &normal);
                return std::clamp(value, low, high) == normal;
            }
            return true;  // (the font has no such axis)
        };
        CF<CFDictionaryRef> has(CTFontCopyVariation(base));
        CF<CFMutableDictionaryRef> variation(has.ref ? CFDictionaryCreateMutableCopy(nullptr, 0, has)
                                                     : CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                                                 &kCFTypeDictionaryValueCallBacks));
        bool varied = false, opticalSize = false;
        for (std::string_view rest = features; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view one = rest.substr(0, comma);
            rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
            if (one.size() < 7 || one[0] != '@')
                continue;
            const std::int64_t axis = (std::int64_t(std::uint8_t(one[1])) << 24) | (std::int64_t(std::uint8_t(one[2])) << 16) |
                                      (std::int64_t(std::uint8_t(one[3])) << 8) | std::int64_t(std::uint8_t(one[4]));
            const double value = std::atof(std::string(one.substr(6)).c_str());
            if (atDefault(axis, value))
                continue;
            CF<CFNumberRef> id(CFNumberCreate(nullptr, kCFNumberSInt64Type, &axis));
            CF<CFNumberRef> number(CFNumberCreate(nullptr, kCFNumberDoubleType, &value));
            CFDictionarySetValue(variation, id.ref, number.ref);
            varied = true;
            opticalSize = opticalSize || axis == 0x6F70737A;  // 'opsz'
        }
        // ("!opsz", font-optical-sizing: none: the optical size axis stays at its default, whatever the font size. An
        // optical size of font-variation-settings wins: the font takes it as a variation.)
        CF<CFMutableDictionaryRef> attrs(
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        CFDictionarySetValue(attrs, kCTFontFeatureSettingsAttribute, list.ref);
        if (features.find("!opsz") != std::string::npos && !opticalSize)
            CFDictionarySetValue(attrs, kCTFontOpticalSizeAttribute, CFSTR("none"));
        if (varied)
            CFDictionarySetValue(attrs, kCTFontVariationAttribute, variation.ref);
        CF<CTFontDescriptorRef> descriptor(CTFontDescriptorCreateWithAttributes(attrs));
        CTFontRef copy = CTFontCreateCopyWithAttributes(base, 0, nullptr, descriptor);
        if (!copy)
            return base;
        CFRelease(base);
        return copy;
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
    ~MacImage() override
    {
        CGImageRelease(image_);
        CGImageRelease(scaled_);
    }
    CGImageRef image() const { return image_; }

    /// The image at w x h device pixels. To scale an image with good quality costs much more than to copy it, and a
    /// page draws its images at the same size frame after frame: the image keeps its last scaled copy. Null when the
    /// copy would be too large (draw the image itself then).
    CGImageRef scaled(std::size_t w, std::size_t h)
    {
        if (w == std::size_t(width) && h == std::size_t(height))
            return image_;
        if (scaled_ && CGImageGetWidth(scaled_) == w && CGImageGetHeight(scaled_) == h)
            return scaled_;
        if (w == 0 || h == 0 || w * h > kMaxScaledPixels)
            return nullptr;
        static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CF<CGContextRef> context(CGBitmapContextCreate(nullptr, w, h, 8, 0, space, kCGImageAlphaPremultipliedLast));
        if (!context)
            return nullptr;
        CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
        CGContextDrawImage(context, CGRectMake(0, 0, w, h), image_);
        CGImageRelease(scaled_);
        scaled_ = CGBitmapContextCreateImage(context);
        return scaled_;
    }

private:
    static constexpr std::size_t kMaxScaledPixels = 4u * 1024 * 1024;
    CGImageRef image_;
    CGImageRef scaled_ = nullptr;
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

// --------------------------------------------------------------------------------------------- canvas ---

CGColorRef canvasColor(CanvasColor c)
{
    const CGFloat components[] = {c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0};
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return CGColorCreate(space, components);
}

CGAffineTransform affine(const Matrix2D& m)
{
    return CGAffineTransformMake(m.a, m.b, m.c, m.d, m.e, m.f);
}

CGMutablePathRef makeCanvasPath(const CanvasPath& p)
{
    CGMutablePathRef path = CGPathCreateMutable();
    const float* pt = p.points.data();
    const std::size_t n = p.points.size();
    std::size_t k = 0;
    for (std::uint8_t verb : p.verbs) {
        const std::size_t need = verb == CanvasPath::Close ? 0 : verb == CanvasPath::Quad ? 4 : verb == CanvasPath::Cubic ? 6 : 2;
        if (k + need > n)
            break;
        switch (verb) {
        case CanvasPath::Move: CGPathMoveToPoint(path, nullptr, pt[k], pt[k + 1]); break;
        case CanvasPath::Line: CGPathAddLineToPoint(path, nullptr, pt[k], pt[k + 1]); break;
        case CanvasPath::Quad: CGPathAddQuadCurveToPoint(path, nullptr, pt[k], pt[k + 1], pt[k + 2], pt[k + 3]); break;
        case CanvasPath::Cubic:
            CGPathAddCurveToPoint(path, nullptr, pt[k], pt[k + 1], pt[k + 2], pt[k + 3], pt[k + 4], pt[k + 5]);
            break;
        case CanvasPath::Close: CGPathCloseSubpath(path); break;
        }
        k += need;
    }
    return path;
}

CGBlendMode blendMode(std::uint8_t composite)
{
    static const CGBlendMode modes[] = {
        kCGBlendModeNormal, kCGBlendModeSourceIn, kCGBlendModeSourceOut, kCGBlendModeSourceAtop,
        kCGBlendModeDestinationOver, kCGBlendModeDestinationIn, kCGBlendModeDestinationOut, kCGBlendModeDestinationAtop,
        kCGBlendModePlusLighter, kCGBlendModeCopy, kCGBlendModeXOR, kCGBlendModeMultiply, kCGBlendModeScreen,
        kCGBlendModeOverlay, kCGBlendModeDarken, kCGBlendModeLighten, kCGBlendModeColorDodge, kCGBlendModeColorBurn,
        kCGBlendModeHardLight, kCGBlendModeSoftLight, kCGBlendModeDifference, kCGBlendModeExclusion, kCGBlendModeHue,
        kCGBlendModeSaturation, kCGBlendModeColor, kCGBlendModeLuminosity};
    static_assert(sizeof(modes) / sizeof(modes[0]) == sizeof(kCanvasComposites) / sizeof(kCanvasComposites[0]), "");
    return composite < sizeof(modes) / sizeof(modes[0]) ? modes[composite] : kCGBlendModeNormal;
}

/// A canvas on a Core Graphics bitmap: premultiplied RGBA, rows from the top. Its user space is canvas pixels with y
/// down; each drawing adds its transform and takes it off again, so only the clip stays between drawings.
class MacCanvas final : public Canvas
{
public:
    MacCanvas(int w, int h)
    {
        width = w;
        height = h;
        context_ = CGBitmapContextCreate(nullptr, std::size_t(w), std::size_t(h), 8, std::size_t(w) * 4, space(),
                                         kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        if (context_) {
            CGContextTranslateCTM(context_, 0, h);
            CGContextScaleCTM(context_, 1, -1);
        }
    }
    ~MacCanvas() override
    {
        if (context_)
            CGContextRelease(context_);
    }
    bool ok() const { return context_ != nullptr; }

    void fill(const CanvasPath& path, bool evenOdd, const CanvasPaint& paint, const CanvasState& state) override
    {
        CF<CGMutablePathRef> p(makeCanvasPath(path));
        draw(state, [&] { fillPath(p, evenOdd, paint); });
    }

    void stroke(const CanvasPath& path, const CanvasStroke& stroke, const CanvasPaint& paint, const CanvasState& state) override
    {
        CF<CGMutablePathRef> p(makeCanvasPath(path));
        draw(state, [&] { strokePath(p, stroke, paint); });
    }

    void clear(float x, float y, float w, float h, const Matrix2D& transform) override
    {
        if (!context_)
            return;
        CGContextSaveGState(context_);
        CGContextConcatCTM(context_, affine(transform));
        CGContextSetBlendMode(context_, kCGBlendModeClear);
        CGContextFillRect(context_, CGRectMake(x, y, w, h));
        CGContextRestoreGState(context_);
        dirty_ = true;
    }

    void clip(const CanvasPath& path, bool evenOdd, const Matrix2D& transform) override
    {
        if (!context_)
            return;
        const CGAffineTransform t = affine(transform);
        if (t.a * t.d - t.b * t.c == 0) {
            CGContextClipToRect(context_, CGRectZero);
            return;
        }
        CGContextConcatCTM(context_, t);
        CF<CGMutablePathRef> p(makeCanvasPath(path));
        CGContextAddPath(context_, p);
        if (evenOdd)
            CGContextEOClip(context_);
        else
            CGContextClip(context_);
        CGContextConcatCTM(context_, CGAffineTransformInvert(t));
    }

    void save() override
    {
        if (context_)
            CGContextSaveGState(context_);
    }
    void restore() override
    {
        if (context_)
            CGContextRestoreGState(context_);
    }

    void text(std::string_view utf8, Font& font, float x, float y, const CanvasStroke* stroke, const CanvasPaint& paint,
              const CanvasState& state) override
    {
        auto* mac = dynamic_cast<MacFont*>(&font);
        if (!mac)
            return;
        if (!stroke && paint.kind == CanvasPaint::Kind::Color) {
            // Core Text draws it: color glyphs (emoji) as well.
            CF<CGColorRef> color(canvasColor(paint.color));
            CF<CTLineRef> line(mac->line(utf8, 0));
            if (!line)
                return;
            draw(state, [&] { mac->draw(context_, line, color, x, y); });
            return;
        }
        // The outlines of the glyphs, as a path to stroke or to fill with a gradient or a pattern.
        CF<CTLineRef> line(mac->line(utf8, 0));
        if (!line)
            return;
        CF<CGMutablePathRef> outlines(CGPathCreateMutable());
        CFArrayRef runs = CTLineGetGlyphRuns(line);
        for (CFIndex r = 0; r < CFArrayGetCount(runs); ++r) {
            auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, r));
            auto runFont = static_cast<CTFontRef>(CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName));
            const CFIndex count = CTRunGetGlyphCount(run);
            if (!runFont || count <= 0)
                continue;
            std::vector<CGGlyph> glyphs(static_cast<std::size_t>(count));
            std::vector<CGPoint> positions(static_cast<std::size_t>(count));
            CTRunGetGlyphs(run, CFRangeMake(0, 0), glyphs.data());
            CTRunGetPositions(run, CFRangeMake(0, 0), positions.data());
            for (std::size_t i = 0; i < glyphs.size(); ++i) {
                // Glyph outlines have y up.
                const CGAffineTransform m = CGAffineTransformMake(1, 0, mac->slant(), -1, x + positions[i].x, y - positions[i].y);
                CF<CGPathRef> glyph(CTFontCreatePathForGlyph(runFont, glyphs[i], &m));
                if (glyph)
                    CGPathAddPath(outlines, nullptr, glyph);
            }
        }
        draw(state, [&] {
            if (stroke)
                strokePath(outlines, *stroke, paint);
            else
                fillPath(outlines, false, paint);
        });
    }

    void image(const Image& image, float sx, float sy, float sw, float sh, float dx, float dy, float dw, float dh,
               const CanvasState& state) override
    {
        auto* mac = dynamic_cast<const MacImage*>(&image);
        if (!mac || sw <= 0 || sh <= 0 || dw == 0 || dh == 0)
            return;
        CGImageRef source = mac->image();
        CF<CGImageRef> part;
        if (sx != 0 || sy != 0 || sw != float(image.width) || sh != float(image.height)) {
            part.ref = CGImageCreateWithImageInRect(source, CGRectMake(sx, sy, sw, sh));
            if (!part)
                return;
            source = part;
        }
        draw(state, [&] {
            CGContextTranslateCTM(context_, dx, dy + dh);
            CGContextScaleCTM(context_, 1, -1);
            CGContextDrawImage(context_, CGRectMake(0, 0, dw, dh), source);
        });
    }

    void read(int x, int y, int w, int h, std::uint8_t* rgba) override
    {
        std::fill(rgba, rgba + std::size_t(w) * std::size_t(h) * 4, std::uint8_t(0));
        if (!context_)
            return;
        CGContextFlush(context_);
        const auto* data = static_cast<const std::uint8_t*>(CGBitmapContextGetData(context_));
        const std::size_t stride = CGBitmapContextGetBytesPerRow(context_);
        for (int row = 0; row < h; ++row) {
            const int py = y + row;
            if (py < 0 || py >= height)
                continue;
            for (int col = 0; col < w; ++col) {
                const int px = x + col;
                if (px < 0 || px >= width)
                    continue;
                const std::uint8_t* p = data + std::size_t(py) * stride + std::size_t(px) * 4;
                std::uint8_t* q = rgba + (std::size_t(row) * std::size_t(w) + std::size_t(col)) * 4;
                const unsigned a = p[3];
                q[3] = std::uint8_t(a);
                for (int k = 0; k < 3; ++k)
                    q[k] = a == 255 ? p[k] : a == 0 ? 0 : std::uint8_t(std::min(255u, (p[k] * 255u + a / 2) / a));
            }
        }
    }

    void write(int x, int y, int w, int h, const std::uint8_t* rgba) override
    {
        if (!context_)
            return;
        CGContextFlush(context_);
        auto* data = static_cast<std::uint8_t*>(CGBitmapContextGetData(context_));
        const std::size_t stride = CGBitmapContextGetBytesPerRow(context_);
        for (int row = 0; row < h; ++row) {
            const int py = y + row;
            if (py < 0 || py >= height)
                continue;
            for (int col = 0; col < w; ++col) {
                const int px = x + col;
                if (px < 0 || px >= width)
                    continue;
                const std::uint8_t* q = rgba + (std::size_t(row) * std::size_t(w) + std::size_t(col)) * 4;
                std::uint8_t* p = data + std::size_t(py) * stride + std::size_t(px) * 4;
                const unsigned a = q[3];
                p[3] = std::uint8_t(a);
                for (int k = 0; k < 3; ++k)
                    p[k] = std::uint8_t((q[k] * a + 127) / 255);
            }
        }
        dirty_ = true;
    }

    std::shared_ptr<Image> snapshot() override
    {
        if (snapshot_ && !dirty_)
            return snapshot_;
        if (!context_)
            return nullptr;
        // A copy of the pixels: the canvas may change them in place (write) while the image is still drawn.
        CGContextFlush(context_);
        const std::size_t stride = CGBitmapContextGetBytesPerRow(context_);
        CF<CFDataRef> bytes(CFDataCreate(nullptr, static_cast<const UInt8*>(CGBitmapContextGetData(context_)),
                                         CFIndex(stride * std::size_t(height))));
        CF<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(bytes));
        CGImageRef image = CGImageCreate(std::size_t(width), std::size_t(height), 8, 32, stride, space(),
                                         kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big, provider, nullptr, true,
                                         kCGRenderingIntentDefault);
        if (!image)
            return nullptr;
        snapshot_ = std::make_shared<MacImage>(image);
        dirty_ = false;
        return snapshot_;
    }

private:
    static CGColorSpaceRef space()
    {
        static CGColorSpaceRef s = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        return s;
    }

    template <class F>
    void draw(const CanvasState& s, F&& body)
    {
        if (!context_)
            return;
        CGContextSaveGState(context_);
        CGContextSetAlpha(context_, std::clamp(s.alpha, 0.f, 1.f));
        CGContextSetBlendMode(context_, blendMode(s.composite));
        shadowed_ = s.shadowColor.a && (s.shadowBlur > 0 || s.shadowX != 0 || s.shadowY != 0);
        if (shadowed_) {
            // The offset is in the bitmap's space, whose y goes up.
            CF<CGColorRef> color(canvasColor(s.shadowColor));
            CGContextSetShadowWithColor(context_, CGSizeMake(s.shadowX, -s.shadowY), s.shadowBlur, color);
        }
        CGContextSetInterpolationQuality(context_, s.smoothing ? kCGInterpolationHigh : kCGInterpolationNone);
        CGContextConcatCTM(context_, affine(s.transform));
        body();
        CGContextRestoreGState(context_);
        dirty_ = true;
    }

    void fillPath(CGPathRef path, bool evenOdd, const CanvasPaint& paint)
    {
        CGContextAddPath(context_, path);
        if (paint.kind == CanvasPaint::Kind::Color) {
            CF<CGColorRef> color(canvasColor(paint.color));
            CGContextSetFillColorWithColor(context_, color);
            if (evenOdd)
                CGContextEOFillPath(context_);
            else
                CGContextFillPath(context_);
            return;
        }
        // A gradient or a pattern fills the clip of the shape; a layer gives the shape its shadow.
        if (shadowed_)
            CGContextBeginTransparencyLayer(context_, nullptr);
        if (evenOdd)
            CGContextEOClip(context_);
        else
            CGContextClip(context_);
        paintClip(paint);
        if (shadowed_)
            CGContextEndTransparencyLayer(context_);
    }

    void strokePath(CGPathRef path, const CanvasStroke& stroke, const CanvasPaint& paint)
    {
        CGContextSetLineWidth(context_, stroke.width);
        CGContextSetLineCap(context_, CGLineCap(stroke.cap));
        CGContextSetLineJoin(context_, CGLineJoin(stroke.join));
        CGContextSetMiterLimit(context_, stroke.miterLimit);
        if (!stroke.dash.empty()) {
            std::vector<CGFloat> lengths(stroke.dash.begin(), stroke.dash.end());
            CGContextSetLineDash(context_, stroke.dashOffset, lengths.data(), lengths.size());
        }
        CGContextAddPath(context_, path);
        if (paint.kind == CanvasPaint::Kind::Color) {
            CF<CGColorRef> color(canvasColor(paint.color));
            CGContextSetStrokeColorWithColor(context_, color);
            CGContextStrokePath(context_);
            return;
        }
        if (shadowed_)
            CGContextBeginTransparencyLayer(context_, nullptr);
        CGContextReplacePathWithStrokedPath(context_);
        CGContextClip(context_);
        paintClip(paint);
        if (shadowed_)
            CGContextEndTransparencyLayer(context_);
    }

    /// The clip filled with a gradient or a pattern.
    void paintClip(const CanvasPaint& paint)
    {
        if (paint.kind == CanvasPaint::Kind::Pattern) {
            auto* mac = dynamic_cast<const MacImage*>(paint.image.get());
            if (!mac || paint.image->width <= 0 || paint.image->height <= 0)
                return;
            const CGFloat w = paint.image->width, h = paint.image->height;
            const CGRect area = CGContextGetClipBoundingBox(context_);
            const CGFloat x0 = paint.repeatX ? std::floor(area.origin.x / w) * w : 0;
            const CGFloat y0 = paint.repeatY ? std::floor(area.origin.y / h) * h : 0;
            const CGFloat x1 = paint.repeatX ? area.origin.x + area.size.width : w;
            const CGFloat y1 = paint.repeatY ? area.origin.y + area.size.height : h;
            int count = 0;
            for (CGFloat ty = y0; ty < y1 && count < 20000; ty += h)
                for (CGFloat tx = x0; tx < x1 && count < 20000; tx += w, ++count) {
                    CGContextSaveGState(context_);
                    CGContextTranslateCTM(context_, tx, ty + h);
                    CGContextScaleCTM(context_, 1, -1);
                    CGContextDrawImage(context_, CGRectMake(0, 0, w, h), mac->image());
                    CGContextRestoreGState(context_);
                }
            return;
        }
        const std::size_t n = std::min(paint.offsets.size(), paint.colors.size());
        if (n == 0)
            return;
        std::vector<CGFloat> components, locations;
        for (std::size_t i = 0; i < n; ++i) {
            const CanvasColor c = paint.colors[i];
            components.insert(components.end(), {c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0});
            locations.push_back(paint.offsets[i]);
        }
        CF<CGGradientRef> gradient(CGGradientCreateWithColorComponents(space(), components.data(), locations.data(), n));
        const CGGradientDrawingOptions extend = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
        if (paint.kind == CanvasPaint::Kind::Linear) {
            if (paint.x0 == paint.x1 && paint.y0 == paint.y1)
                return;  // no line to follow: nothing is painted
            CGContextDrawLinearGradient(context_, gradient, CGPointMake(paint.x0, paint.y0), CGPointMake(paint.x1, paint.y1), extend);
        } else {
            CGContextDrawRadialGradient(context_, gradient, CGPointMake(paint.x0, paint.y0), paint.r0,
                                        CGPointMake(paint.x1, paint.y1), paint.r1, extend);
        }
    }

    CGContextRef context_ = nullptr;
    std::shared_ptr<Image> snapshot_;
    bool dirty_ = true;
    bool shadowed_ = false;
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

    bool renderInto(const DisplayList& list, std::uint8_t* pixels, int width, int height, std::size_t stride, float scale,
                    const std::vector<PixelRect>& rects) override
    {
        if (!pixels || width <= 0 || height <= 0 || scale <= 0 || stride < std::size_t(width) * 4)
            return false;
        CF<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        CF<CGContextRef> context(CGBitmapContextCreate(pixels, std::size_t(width), std::size_t(height), 8, stride, space,
                                                       kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little));
        if (!context)
            return false;
        CGContextTranslateCTM(context, 0, height);
        CGContextScaleCTM(context, scale, -scale);
        if (rects.empty()) {
            CGContextClearRect(context, CGRectMake(0, 0, width / CGFloat(scale), height / CGFloat(scale)));
            drawDisplayList(context, list);
        } else {
            const CGRect whole = CGRectMake(0, 0, width, height);
            std::vector<DisplayItem> items;
            for (const PixelRect& r : rects) {
                const CGRect device = CGRectIntersection(whole, CGRectMake(r.x, r.y, r.w, r.h));
                if (CGRectIsEmpty(device))
                    continue;
                // (The clip is in whole device pixels, as the view has it.)
                const CGRect part = CGRectMake(device.origin.x / scale, device.origin.y / scale, device.size.width / scale,
                                               device.size.height / scale);
                CGContextSaveGState(context);
                CGContextClipToRect(context, part);
                CGContextClearRect(context, part);
                displayItemsIn(list, DamageRect{float(part.origin.x), float(part.origin.y), float(part.size.width), float(part.size.height)}, items);
                drawDisplayItems(context, list, items);
                CGContextRestoreGState(context);
            }
        }
        CGContextFlush(context);
        return true;
    }

    bool scrollbarsAlwaysShow() override { return NSScroller.preferredScrollerStyle == NSScrollerStyleLegacy; }

    MacPlatform()
    {
        DateFormat& format = dateFormat;
        // (The region without the user's own formats, such as a 24-hour clock in the United States: as Safari does.)
        NSLocale* locale = [NSLocale localeWithLocaleIdentifier:NSLocale.currentLocale.localeIdentifier];
        if (NSString* date = [NSDateFormatter dateFormatFromTemplate:@"ddMMyyyy" options:0 locale:locale])
            format.date = date.UTF8String;
        if (NSString* time = [NSDateFormatter dateFormatFromTemplate:@"jmm" options:0 locale:locale]) {
            // ("h:mm a", or "a h:mm": the word for the half of the day, and what is between it and the time.)
            const NSRange word = [time rangeOfString:@"a"];
            format.hour12 = word.location != NSNotFound;
            if (format.hour12) {
                NSDateFormatter* names = [[NSDateFormatter alloc] init];
                names.locale = locale;
                format.am = names.AMSymbol.UTF8String;
                format.pm = names.PMSymbol.UTF8String;
                format.wordFirst = word.location == 0;
                const NSRange digits = [time rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"hHm"]
                                                             options:format.wordFirst ? 0 : NSBackwardsSearch];
                if (digits.location != NSNotFound)
                    format.wordSpace = (format.wordFirst ? [time substringWithRange:NSMakeRange(1, digits.location - 1)]
                                                         : [time substringWithRange:NSMakeRange(digits.location + 1, word.location - digits.location - 1)])
                                           .UTF8String;
            }
        }
        if (NSString* both = [NSDateFormatter dateFormatFromTemplate:@"ddMMyyyy jmm" options:0 locale:locale])
            format.comma = [both containsString:@","];
    }

    std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url, MediaFetch fetch) override
    {
        return createMacMediaPlayer(url, std::move(fetch));
    }
    std::string canPlayMedia(std::string_view type) override { return canPlayMacMedia(type); }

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

    std::unique_ptr<Canvas> createCanvas(int width, int height) override
    {
        // Up to 16 million pixels (64 MB): a larger canvas gets no pixels.
        if (width <= 0 || height <= 0 || std::int64_t(width) * height > (std::int64_t(1) << 24))
            return nullptr;
        auto canvas = std::make_unique<MacCanvas>(width, height);
        if (!canvas->ok())
            return nullptr;
        return canvas;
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
    bool round = rounded(it.radii);
    if (round) {
        // Solid sides of one width and color, where each rounded corner has both of its sides: one stroke along the
        // middle of the sides that are there (a field outline in parts is so).
        const auto on = [&](int s) { return wd[s] > 0 && it.colors[s].a > 0; };
        int first = -1, ref = -1;
        bool plain = true;
        for (int s = 0; s < 4; ++s) {
            const int prev = (s + 3) % 4;
            if (!on(s)) {
                first = (s + 1) % 4;
                continue;
            }
            if (ref < 0)
                ref = s;
            plain = plain && it.styles[s] == LineStyle::Solid && wd[s] == wd[ref] && std::memcmp(&it.colors[s], &it.colors[ref], 4) == 0;
            // (Corner s is where side s starts and the side before it ends.)
            if (!on(prev) && it.radii[s] > 0)
                plain = false;
            if (!on((s + 1) % 4) && it.radii[(s + 1) % 4] > 0)
                plain = false;
        }
        if (plain && ref >= 0 && first >= 0) {
            const CGFloat half = wd[ref] / 2;
            const CGFloat l = x0 + (on(3) ? half : 0), t = y0 + (on(0) ? half : 0), r = x1 - (on(1) ? half : 0), b = y1 - (on(2) ? half : 0);
            const CGPoint corner[4] = {{l, t}, {r, t}, {r, b}, {l, b}};
            const CGPoint dir[4] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
            const CGFloat limit = std::min(r - l, b - t) / 2;
            const auto radius = [&](int c) { return std::clamp<CGFloat>(it.radii[c] - half, 0, std::max<CGFloat>(0, limit)); };
            CF<CGMutablePathRef> path(CGPathCreateMutable());
            for (int k = 0; k < 4; ++k) {
                const int s = (first + k) % 4, next = (s + 1) % 4;
                if (!on(s))
                    continue;
                const CGFloat ra = on((s + 3) % 4) ? radius(s) : 0, rb = on(next) ? radius(next) : 0;
                const CGPoint a = {corner[s].x + dir[s].x * ra, corner[s].y + dir[s].y * ra};
                const CGPoint e = {corner[next].x - dir[s].x * rb, corner[next].y - dir[s].y * rb};
                if (k > 0 && on((s + 3) % 4))
                    CGPathAddArcToPoint(path, nullptr, corner[s].x, corner[s].y, a.x, a.y, ra);
                else
                    CGPathMoveToPoint(path, nullptr, a.x, a.y);
                CGPathAddLineToPoint(path, nullptr, e.x, e.y);
            }
            CGContextSaveGState(context);
            setStroke(context, it.colors[ref]);
            CGContextSetLineWidth(context, wd[ref]);
            CGContextAddPath(context, path);
            CGContextStrokePath(context);
            CGContextRestoreGState(context);
            return;
        }
        // Rounded corners: only the ring between the outer and the inner rounded edge shows.
        CF<CGMutablePathRef> ring(CGPathCreateMutable());
        addRoundedRect(ring, it.x, it.y, it.w, it.h, it.radii);
        addRoundedRect(ring, it.x + wd[3], it.y + wd[0], std::max(0.f, it.w - wd[1] - wd[3]), std::max(0.f, it.h - wd[0] - wd[2]), it.radii,
                       std::max(std::max(wd[0], wd[1]), std::max(wd[2], wd[3])));
        CGContextSaveGState(context);
        CGContextAddPath(context, ring);
        CGContextEOClip(context);
    }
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
    if (round)
        CGContextRestoreGState(context);
}

void drawText(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    auto* font = static_cast<MacFont*>(it.font);
    if (!font || it.textLength == 0)
        return;
    CF<CGColorRef> color(makeColor(it.color));
    CF<CTLineRef> line(font->line(list.textOf(it), it.letterSpacing));
    if (!line)
        return;
    CGContextSaveGState(context);
    CGContextSetShouldSmoothFonts(context, it.smooth);
    font->draw(context, line, color, it.x, it.y);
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
    // Without a rotation, the image goes to whole device pixels, from a copy of that size (MacImage::scaled).
    const CGAffineTransform ctm = CGContextGetCTM(context);
    const bool upright = ctm.b == 0 && ctm.c == 0 && ctm.a > 0 && ctm.d != 0;
    auto one = [&](CGFloat x, CGFloat y, CGFloat w, CGFloat h) {
        CGImageRef picture = image->image();
        if (upright) {
            const CGRect device = CGRectApplyAffineTransform(CGRectMake(x, y, w, h), ctm);
            const CGFloat dw = std::round(device.size.width), dh = std::round(device.size.height);
            // (A frame of a video is drawn once: no copy.)
            if (CGImageRef copy = dw >= 1 && dh >= 1 && !image->transient ? image->scaled(std::size_t(dw), std::size_t(dh)) : nullptr) {
                const CGRect snapped = CGRectApplyAffineTransform(CGRectMake(std::round(device.origin.x), std::round(device.origin.y), dw, dh),
                                                                  CGAffineTransformInvert(ctm));
                x = snapped.origin.x, y = snapped.origin.y, w = snapped.size.width, h = snapped.size.height;
                picture = copy;
            }
        }
        CGContextSaveGState(context);
        CGContextTranslateCTM(context, x, y + h);
        CGContextScaleCTM(context, 1, -1);
        CGContextDrawImage(context, CGRectMake(0, 0, w, h), picture);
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
    auto add = [&](int i, CGFloat at) {
        components.insert(components.end(), {g.colors[i].r / 255.0, g.colors[i].g / 255.0, g.colors[i].b / 255.0, g.colors[i].a / 255.0});
        locations.push_back(at);
    };
    // A repeating gradient: its stops again and again over the line. The line is then from `from` to `to` (parts of
    // the line of the plain gradient), so that the first and the last copy are whole.
    CGFloat from = 0, to = 1;
    const CGFloat first = g.stops[0], period = g.stops[g.count - 1] - first;
    if (g.repeating && period > 0.002 && (first > 0 || first + period < 1)) {
        from = first - std::ceil(first / period) * period;
        to = from;
        for (; to < 1; to += period)
            for (int i = 0; i < g.count; ++i)
                add(i, to + g.stops[i] - first);
        for (CGFloat& at : locations)
            at = (at - from) / (to - from);
    } else {
        for (int i = 0; i < g.count; ++i)
            add(i, g.stops[i]);
    }
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CF<CGGradientRef> gradient(CGGradientCreateWithColorComponents(space, components.data(), locations.data(), locations.size()));
    CGContextSaveGState(context);
    if (rounded(it.radii)) {
        CF<CGMutablePathRef> path(CGPathCreateMutable());
        addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
        CGContextAddPath(context, path);
        CGContextClip(context);
    } else {
        CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
    }
    const CGFloat cx = it.x + it.w * (g.radial ? g.cx : 0.5), cy = it.y + it.h * (g.radial ? g.cy : 0.5);
    const CGGradientDrawingOptions extend = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
    if (g.conic) {
        // A bitmap in device pixels: each pixel has the color of its angle about the center (4 samples a pixel).
        const CGAffineTransform ctm = CGContextGetCTM(context);
        CGFloat scale = std::sqrt(std::abs(ctm.a * ctm.d - ctm.b * ctm.c));
        scale = std::min(scale, 2048 / std::max<CGFloat>(1, std::max(it.w, it.h)));
        const int w = std::max(1, int(std::ceil(it.w * scale))), h = std::max(1, int(std::ceil(it.h * scale)));
        const std::size_t n = locations.size();
        auto sample = [&](CGFloat t, CGFloat* rgba) {
            t = from + (t - from) - std::floor((t - from) / (to - from)) * (to - from);  // into the line
            const CGFloat u = (t - from) / (to - from);
            std::size_t k = 0;
            while (k + 1 < n && locations[k + 1] <= u)
                ++k;
            const CGFloat* c0 = &components[k * 4];
            if (u < locations[0] || k + 1 >= n) {
                for (int i = 0; i < 4; ++i)
                    rgba[i] += c0[i] * (i < 3 ? c0[3] : 1);
                return;
            }
            const CGFloat* c1 = c0 + 4;
            const CGFloat span = locations[k + 1] - locations[k], f = span > 0 ? (u - locations[k]) / span : 0;
            for (int i = 0; i < 3; ++i)
                rgba[i] += c0[i] * c0[3] * (1 - f) + c1[i] * c1[3] * f;
            rgba[3] += c0[3] * (1 - f) + c1[3] * f;
        };
        std::vector<std::uint8_t> pixels(std::size_t(w) * std::size_t(h) * 4);
        const CGFloat ox = it.w * g.cx, oy = it.h * g.cy, start = g.angle / 360;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                CGFloat rgba[4] = {0, 0, 0, 0};
                for (int s = 0; s < 4; ++s) {
                    const CGFloat px = (x + (s & 1 ? 0.75 : 0.25)) / scale - ox, py = (y + (s & 2 ? 0.75 : 0.25)) / scale - oy;
                    CGFloat t = std::atan2(px, -py) / (2 * M_PI) - start;
                    t -= std::floor(t);
                    sample(t, rgba);
                }
                std::uint8_t* p = &pixels[(std::size_t(y) * std::size_t(w) + std::size_t(x)) * 4];
                for (int i = 0; i < 4; ++i)
                    p[i] = std::uint8_t(std::clamp<CGFloat>(rgba[i] / 4 * 255 + 0.5, 0, 255));
            }
        CF<CGContextRef> bitmap(CGBitmapContextCreate(pixels.data(), std::size_t(w), std::size_t(h), 8, std::size_t(w) * 4, space,
                                                      kCGImageAlphaPremultipliedLast | kCGBitmapByteOrderDefault));
        CF<CGImageRef> image(bitmap.ref ? CGBitmapContextCreateImage(bitmap) : nullptr);
        if (image.ref) {
            CGContextTranslateCTM(context, it.x, it.y + it.h);
            CGContextScaleCTM(context, 1, -1);
            CGContextDrawImage(context, CGRectMake(0, 0, it.w, it.h), image);
        }
    } else if (g.radial) {
        // An ellipse (to the farthest corner when no radii are given): a circle, scaled.
        const CGFloat rx = g.rx >= 0 ? g.rx : it.w / 2 * std::sqrt(2.0), ry = g.rx >= 0 ? g.ry : it.h / 2 * std::sqrt(2.0);
        CGContextTranslateCTM(context, cx, cy);
        if (rx > 0 && ry > 0)
            CGContextScaleCTM(context, 1, ry / rx);
        // (A repeating one that starts before the center: only its part from the center on is drawn right.)
        CGContextDrawRadialGradient(context, gradient, CGPointZero, std::max<CGFloat>(0, rx * from), CGPointZero, rx * to, extend);
    } else {
        const CGFloat a = g.angle * M_PI / 180;
        const CGFloat dx = std::sin(a), dy = -std::cos(a);
        const CGFloat half = (std::abs(it.w * std::sin(a)) + std::abs(it.h * std::cos(a))) / 2;
        const CGFloat t0 = 2 * from - 1, t1 = 2 * to - 1;
        CGContextDrawLinearGradient(context, gradient, CGPointMake(cx + dx * half * t0, cy + dy * half * t0),
                                    CGPointMake(cx + dx * half * t1, cy + dy * half * t1), extend);
    }
    CGContextRestoreGState(context);
}

/// The path `p` of the list as a CGPath; null when its data is not whole.
CGMutablePathRef createPath(const DisplayList& list, const DisplayPath& p)
{
    if (p.verbBegin + p.verbCount > list.pathVerbs.size())
        return nullptr;
    CF<CGMutablePathRef> path(CGPathCreateMutable());
    std::size_t k = p.pointBegin;
    const std::size_t end = list.pathPoints.size();
    const float* pt = list.pathPoints.data();
    for (std::uint32_t i = 0; i < p.verbCount; ++i) {
        switch (list.pathVerbs[p.verbBegin + i]) {
        case DisplayPath::Move:
            if (k + 2 > end)
                return nullptr;
            CGPathMoveToPoint(path, nullptr, pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Line:
            if (k + 2 > end)
                return nullptr;
            CGPathAddLineToPoint(path, nullptr, pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Cubic:
            if (k + 6 > end)
                return nullptr;
            CGPathAddCurveToPoint(path, nullptr, pt[k], pt[k + 1], pt[k + 2], pt[k + 3], pt[k + 4], pt[k + 5]);
            k += 6;
            break;
        case DisplayPath::Close: CGPathCloseSubpath(path); break;
        }
    }
    CGMutablePathRef made = path.ref;
    path.ref = nullptr;
    return made;
}

void drawPath(CGContextRef context, const DisplayList& list, const DisplayItem& it)
{
    if (it.index >= list.paths.size())
        return;
    const DisplayPath& p = list.paths[it.index];
    CF<CGMutablePathRef> path(createPath(list, p));
    if (!path)
        return;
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
        if (p.dashCount) {
            CGFloat lengths[6];
            for (int i = 0; i < p.dashCount; ++i)
                lengths[i] = p.dashes[i];
            CGContextSetLineDash(context, p.dashOffset, lengths, p.dashCount);
        }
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
    // (The offset of the shadow is only the way back: the shadow's own offset is in the place of the shape, so that it
    // does not depend on which way up the base space of the context is.)
    const CGSize offset = CGSizeApplyAffineTransform(CGSizeMake(far, 0), ctm);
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
        addRoundedRect(shape, it.x + it.dx - it.spread - far, it.y + it.dy - it.spread, it.w + 2 * it.spread, it.h + 2 * it.spread, r);
        CGContextAddPath(context, shape);
        // (An opaque shape: the alpha is that of the shadow color, and must not count twice.)
        CGContextSetRGBFillColor(context, 0, 0, 0, 1);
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
        addRoundedRect(frame, it.x + it.dx + it.spread - far, it.y + it.dy + it.spread, it.w - 2 * it.spread, it.h - 2 * it.spread, r);
        CGContextAddPath(context, frame);
        CGContextSetRGBFillColor(context, 0, 0, 0, 1);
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

/// Draw the items [begin, end) of `items`, which are items of the list.
static void drawItems(CGContextRef context, const DisplayList& list, const DisplayItem* items, std::size_t begin, std::size_t end);

// A Filter group: the items begin ... end draw into a picture of the filter's area in device pixels (the part that
// can show, and what the filter can bring into it); the filter runs on the picture; the picture goes to the context.
static void drawFiltered(CGContextRef context, const DisplayList& list, const DisplayItem* items, const DisplayItem& it, std::size_t begin,
                         std::size_t end)
{
    if (it.index >= list.filters.size()) {
        drawItems(context, list, items, begin, end);
        return;
    }
    const CGAffineTransform ctm = CGContextGetCTM(context);
    const CGFloat reach = std::ceil(it.spread * std::sqrt(std::abs(ctm.a * ctm.d - ctm.b * ctm.c))) + 1;
    const CGRect clip = CGRectApplyAffineTransform(CGContextGetClipBoundingBox(context), ctm);
    const CGRect device = CGRectIntegral(CGRectIntersection(CGRectApplyAffineTransform(CGRectMake(it.x, it.y, it.w, it.h), ctm),
                                                            CGRectInset(clip, -reach, -reach)));
    if (CGRectIsNull(device) || device.size.width < 1 || device.size.height < 1)
        return;
    // (At most 4 million pixels: a larger area has a picture with fewer pixels.)
    CGFloat shrink = 1;
    while (device.size.width * device.size.height * shrink * shrink > 4e6)
        shrink /= 2;
    const std::size_t pw = std::size_t(std::ceil(device.size.width * shrink)), ph = std::size_t(std::ceil(device.size.height * shrink));
    // (The picture has the color space of the filter, as in Safari.)
    const DisplayFilter& filter = list.filters[it.index];
    std::vector<float> pixels(pw * ph * 4);
    static CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB), linear = CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB);
    CF<CGContextRef> picture(CGBitmapContextCreate(pixels.data(), pw, ph, 32, pw * 16, filter.linear ? linear : srgb,
                                                   kCGImageAlphaPremultipliedLast | kCGBitmapFloatComponents | kCGBitmapByteOrder32Host));
    if (!picture)
        return;
    CGContextScaleCTM(picture, shrink, shrink);
    CGContextTranslateCTM(picture, -device.origin.x, -device.origin.y);
    CGContextConcatCTM(picture, ctm);
    CGContextClipToRect(picture, CGRectMake(it.x, it.y, it.w, it.h));
    CGContextSetShouldSmoothFonts(picture, false);
    drawItems(picture, list, items, begin, end);
    CGContextFlush(picture);
    // The coordinates of the group in the pixels of the picture; its first row is the top (the y of the bitmap goes up).
    const float m[6] = {float(shrink * ctm.a),  float(-shrink * ctm.b), float(shrink * ctm.c), float(-shrink * ctm.d),
                        float(shrink * (ctm.tx - device.origin.x)), float(CGFloat(ph) - shrink * (ctm.ty - device.origin.y))};
    runFilter(filter, pixels.data(), int(pw), int(ph), m);
    CF<CGImageRef> image(CGBitmapContextCreateImage(picture));
    if (!image)
        return;
    CGContextSaveGState(context);
    CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
    CGContextConcatCTM(context, CGAffineTransformInvert(ctm));
    CGContextDrawImage(context, CGRectMake(device.origin.x, device.origin.y, CGFloat(pw) / shrink, CGFloat(ph) / shrink), image);
    CGContextRestoreGState(context);
}

static void drawItems(CGContextRef context, const DisplayList& list, const DisplayItem* items, std::size_t begin, std::size_t end)
{
    // What each Restore undoes: true for a layer of opacity.
    std::vector<bool> layers;
    for (std::size_t at = begin; at < end; ++at) {
        const DisplayItem& it = items[at];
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
        case DisplayItem::Kind::ClipPath: {
            CGContextSaveGState(context);
            layers.push_back(false);
            CF<CGMutablePathRef> path(it.index < list.paths.size() ? createPath(list, list.paths[it.index]) : nullptr);
            if (!path || CGPathIsEmpty(path)) {
                CGContextClipToRect(context, CGRectZero);  // (an empty clip path shows nothing)
            } else {
                CGContextAddPath(context, path);
                if (list.paths[it.index].evenOdd)
                    CGContextEOClip(context);
                else
                    CGContextClip(context);
            }
            break;
        }
        case DisplayItem::Kind::Mask: {
            CGContextSaveGState(context);
            layers.push_back(false);
            // The items of the mask draw into a picture of the area that shows, in device pixels: gray on black (the
            // luminance times the alpha), or the alpha alone. That picture clips what follows.
            const std::size_t count = std::min<std::size_t>(it.index, end - at - 1);
            if (it.w > 0)
                CGContextClipToRect(context, CGRectMake(it.x, it.y, it.w, it.h));
            const CGAffineTransform ctm = CGContextGetCTM(context);
            const CGRect device = CGRectIntegral(CGRectApplyAffineTransform(CGContextGetClipBoundingBox(context), ctm));
            const std::size_t pw = std::size_t(std::max<CGFloat>(device.size.width, 0)), ph = std::size_t(std::max<CGFloat>(device.size.height, 0));
            CGImageRef made = nullptr;
            // (Core Graphics puts a layer with a blend mode wrongly on an alpha-only picture: a mask with mask-composite
            // draws in color, and its alpha is the mask.)
            bool composited = false;
            for (std::size_t k = at + 1; k < at + 1 + count; ++k)
                composited = composited || (items[k].kind == DisplayItem::Kind::Opacity && items[k].composite != 0);
            const bool color = it.inset && composited;
            if (pw > 0 && ph > 0 && pw * ph <= 64u * 1024 * 1024) {
                CF<CGColorSpaceRef> space(color ? CGColorSpaceCreateDeviceRGB() : it.inset ? nullptr : CGColorSpaceCreateDeviceGray());
                CF<CGContextRef> picture(CGBitmapContextCreate(nullptr, pw, ph, 8, 0, space,
                                                               color ? kCGImageAlphaPremultipliedLast
                                                               : it.inset ? kCGImageAlphaOnly : kCGImageAlphaNone));
                if (picture) {
                    if (!it.inset) {
                        CGContextSetGrayFillColor(picture, 0, 1);
                        CGContextFillRect(picture, CGRectMake(0, 0, pw, ph));
                    }
                    CGContextTranslateCTM(picture, -device.origin.x, -device.origin.y);
                    CGContextConcatCTM(picture, ctm);
                    drawItems(picture, list, items, at + 1, at + 1 + count);
                    if (color) {
                        CF<CGContextRef> alpha(CGBitmapContextCreate(nullptr, pw, ph, 8, 0, nullptr, kCGImageAlphaOnly));
                        if (alpha) {
                            const auto* from = static_cast<const std::uint8_t*>(CGBitmapContextGetData(picture));
                            auto* to = static_cast<std::uint8_t*>(CGBitmapContextGetData(alpha));
                            const std::size_t fromRow = CGBitmapContextGetBytesPerRow(picture), toRow = CGBitmapContextGetBytesPerRow(alpha);
                            for (std::size_t y = 0; y < ph; ++y)
                                for (std::size_t x = 0; x < pw; ++x)
                                    to[y * toRow + x] = from[y * fromRow + x * 4 + 3];
                            made = CGBitmapContextCreateImage(alpha);
                        }
                    } else {
                        made = CGBitmapContextCreateImage(picture);
                    }
                }
            }
            CF<CGImageRef> image(made);
            if (image) {
                CGContextConcatCTM(context, CGAffineTransformInvert(ctm));
                CGContextClipToMask(context, device, image);
                CGContextConcatCTM(context, ctm);
            } else {
                CGContextClipToRect(context, CGRectZero);
            }
            at += count;
            break;
        }
#if WEBKIT_WITH_FILTERS
        case DisplayItem::Kind::Backdrop: break;  // (not on macOS: css/properties.hpp has no backdrop-filter there)
#endif
        case DisplayItem::Kind::Filter: {
            // The group to its Restore.
            std::size_t close = at + 1;
            for (std::size_t depth = 1; close < end; ++close) {
                const DisplayItem::Kind k = items[close].kind;
                if (k == DisplayItem::Kind::Restore) {
                    if (--depth == 0)
                        break;
                } else if (k == DisplayItem::Kind::Clip || k == DisplayItem::Kind::ClipPath || k == DisplayItem::Kind::Opacity ||
                           k == DisplayItem::Kind::Transform || k == DisplayItem::Kind::Mask || k == DisplayItem::Kind::Filter) {
                    ++depth;
                }
            }
            drawFiltered(context, list, items, it, at + 1, close);
            at = close;
            break;
        }
        case DisplayItem::Kind::Opacity: {
            CGContextSaveGState(context);
            CGContextSetAlpha(context, std::clamp(it.alpha, 0.f, 1.f));
            // (The blend mode puts the layer on what is under it at its end; in the layer, drawing is normal again.)
            static const CGBlendMode composites[] = {kCGBlendModeNormal, kCGBlendModeSourceOut, kCGBlendModeSourceIn, kCGBlendModeXOR};
            CGContextSetBlendMode(context, composites[std::min<int>(it.composite, 3)]);
            // (A layer without bounds is as large as the clip: the bounds of the content make it small and fast.)
            if (it.w > 0 && it.h > 0)
                CGContextBeginTransparencyLayerWithRect(context, CGRectMake(it.x, it.y, it.w, it.h), nullptr);
            else
                CGContextBeginTransparencyLayer(context, nullptr);
            CGContextSetBlendMode(context, kCGBlendModeNormal);
            layers.push_back(true);
            break;
        }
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
}

void drawDisplayItems(CGContextRef context, const DisplayList& list, const std::vector<DisplayItem>& items)
{
    CGContextSaveGState(context);
    setFill(context, list.background);
    CGContextFillRect(context, CGRectMake(0, 0, std::max(list.width, 1.f), std::max(list.height, 1.f)));
    CGContextSetShouldSmoothFonts(context, true);
    CGContextSetShouldAntialias(context, true);
    drawItems(context, list, items.data(), 0, items.size());
    CGContextRestoreGState(context);
}

void drawDisplayList(CGContextRef context, const DisplayList& list) { drawDisplayItems(context, list, list.items); }

std::shared_ptr<Image> makeImage(CGImageRef image)
{
    return std::make_shared<MacImage>(image);
}

Platform& defaultPlatform()
{
    static MacPlatform platform;
    return platform;
}

}  // namespace webkit::platform
