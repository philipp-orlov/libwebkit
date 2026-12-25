// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "layout/layout.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>

#include "base/string.hpp"
#include "dom/document.hpp"
#include "dom/rare.hpp"
#include "svg/svg.hpp"

namespace webkit {

// --------------------------------------------------------------------------------------------------- fonts ---

std::size_t platform::Font::offsetForX(std::string_view utf8, float x)
{
    if (x <= 0)
        return 0;
    // The code point boundary nearest to x.
    std::size_t best = 0;
    float bestDistance = x;
    std::size_t i = 0;
    while (i < utf8.size()) {
        nextCodePoint(utf8, i);
        const float w = measure(utf8.substr(0, i));
        const float d = std::abs(w - x);
        if (d < bestDistance) {
            bestDistance = d;
            best = i;
        }
        if (w > x)
            break;
    }
    return best;
}

platform::Font* fontFor(const ComputedStyle& style, platform::Platform& platform)
{
    // (Small caps: the smaller font for the lowercase letters, see smallCapsParts().)
    const auto withSmallCaps = [&](platform::Font* font) {
        if (style.smallCaps && font && !font->smallCaps) {
            platform::FontDescription small = font->description;
            small.size *= 0.7f;
            font->smallCaps = platform.fonts().font(small);
        }
        return font;
    };
    if (style.font)
        return withSmallCaps(style.font);
    platform::FontDescription d;
    d.family = style.fontFamily ? style.fontFamily : "serif";
    d.size = style.fontSize;
    d.weight = style.fontWeight;
    d.italic = style.italic;
    d.features = style.fontFeatureText();
    style.font = platform.fonts().font(d);
    if (style.fontSizeAdjust > 0 && style.font && style.font->metrics.xHeight > 0 && d.size > 0) {
        // font-size-adjust: the font at the size that gives its x-height that part of font-size.
        d.size *= style.fontSizeAdjust / (style.font->metrics.xHeight / d.size);
        style.font = platform.fonts().font(d);
    }
    return withSmallCaps(style.font);
}

namespace {

// A direct-mapped cache of word widths: no allocation, an old entry gives way to a new one.
struct WordCacheEntry
{
    std::uint64_t key = 0;
    float width = 0;
};

constexpr std::size_t kWordCacheSize = 1 << 14;

WordCacheEntry* wordCache()
{
    static WordCacheEntry* cache = new WordCacheEntry[kWordCacheSize];
    return cache;
}

std::uint64_t wordKey(const platform::Font* font, std::string_view text)
{
    std::uint64_t h = 1469598103934665603ull ^ reinterpret_cast<std::uintptr_t>(font);
    for (char c : text) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ull;
    }
    h ^= text.size();
    return h | 1;  // 0 means empty
}

}  // namespace

bool smallCapsParts(platform::Font& font, std::string_view text, const ComputedStyle& style,
                    const std::function<void(std::string_view, platform::Font&, float)>& part)
{
    if (!style.smallCaps || !font.smallCaps)
        return false;
    ComputedStyle plain = style;  // (for the letter and word spacing)
    plain.smallCaps = false;
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    std::string capitals;
    for (std::size_t i = 0; i < text.size();) {
        std::size_t end = i + 1;
        while (end < text.size() && lower(text[end]) == lower(text[i]))
            ++end;
        if (lower(text[i])) {
            capitals.assign(text.substr(i, end - i));
            for (char& c : capitals)
                c = toAsciiUpper(c);
            part(capitals, *font.smallCaps, measureText(*font.smallCaps, capitals, plain));
        } else {
            part(text.substr(i, end - i), font, measureText(font, text.substr(i, end - i), plain));
        }
        i = end;
    }
    return true;
}

float measureText(platform::Font& font, std::string_view text, const ComputedStyle& style)
{
    if (text.empty())
        return 0;
    float width = 0;
    if (smallCapsParts(font, text, style, [&](std::string_view, platform::Font&, float w) { width += w; }))
        return width;
    if (text.size() <= 64) {
        const std::uint64_t key = wordKey(&font, text);
        WordCacheEntry& e = wordCache()[key & (kWordCacheSize - 1)];
        if (e.key == key) {
            width = e.width;
        } else {
            width = font.measure(text);
            e.key = key;
            e.width = width;
        }
    } else {
        width = font.measure(text);
    }
    if (style.letterSpacing != 0 || style.wordSpacing != 0) {
        std::size_t points = 0, spaces = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
                ++points;
            // (A no-break space separates words too, as in Safari.)
            if (c == ' ' || (c == '\xA0' && i > 0 && text[i - 1] == '\xC2'))
                ++spaces;
        }
        width += style.letterSpacing * float(points) + style.wordSpacing * float(spaces);
    }
    return width;
}

// -------------------------------------------------------------------------------------------------- floats ---

void FloatContext::available(float top, float height, float left, float right, float& outLeft, float& outRight) const
{
    outLeft = left;
    outRight = right;
    const float bottom = top + std::max(height, 0.01f);
    for (const FloatBox& f : floats) {
        if (f.top >= bottom || f.bottom <= top)
            continue;
        if (f.isLeft)
            outLeft = std::max(outLeft, f.right);
        else
            outRight = std::min(outRight, f.left);
    }
}

float FloatContext::clearance(Clear clear) const
{
    float y = -1e9f;
    for (const FloatBox& f : floats)
        if (clear == Clear::Both || (clear == Clear::Left && f.isLeft) || (clear == Clear::Right && !f.isLeft))
            y = std::max(y, f.bottom);
    return y;
}

void FloatContext::place(bool isLeft, float w, float h, float top, float left, float right, float& outX, float& outY)
{
    // Not above an earlier float.
    for (const FloatBox& f : floats)
        top = std::max(top, f.top);
    float y = top;
    for (int guard = 0; guard < 1000; ++guard) {
        float l, r;
        available(y, h, left, right, l, r);
        bool overlaps = false;
        float nextY = 1e9f;
        for (const FloatBox& f : floats) {
            if (f.top < y + std::max(h, 0.01f) && f.bottom > y) {
                overlaps = true;
                nextY = std::min(nextY, f.bottom);
            }
        }
        if (r - l >= w - 0.01f || !overlaps) {
            outX = isLeft ? l : r - w;
            outY = y;
            floats.push_back(FloatBox{outX, y, outX + w, y + h, isLeft});
            return;
        }
        y = nextY;
    }
    outX = isLeft ? left : right - w;
    outY = y;
    floats.push_back(FloatBox{outX, y, outX + w, y + h, isLeft});
}

// ----------------------------------------------------------------------------------------------- box model ---

float horizontalExtras(const LayoutBox* b) { return b->border[1] + b->border[3] + b->padding[1] + b->padding[3]; }
float verticalExtras(const LayoutBox* b) { return b->border[0] + b->border[2] + b->padding[0] + b->padding[2]; }
float widthExtras(const LayoutBox* b) { return b->style->boxSizing == BoxSizing::BorderBox ? 0 : horizontalExtras(b) - b->barRight; }
float heightExtras(const LayoutBox* b) { return b->style->boxSizing == BoxSizing::BorderBox ? 0 : verticalExtras(b) - b->barBottom; }

void resolveBoxModel(LayoutContext& ctx, LayoutBox* b, float cw)
{
    const ComputedStyle& s = *b->style;
    b->barRight = b->barBottom = 0;
    if (b->kind == BoxKind::Text || b->anonymous) {
        for (int i = 0; i < 4; ++i)
            b->margin[i] = b->border[i] = b->padding[i] = 0;
        return;
    }
    const bool cellish = b->kind == BoxKind::TableRow || b->kind == BoxKind::TableRowGroup;
    for (int i = 0; i < 4; ++i) {
        b->margin[i] = cellish || b->kind == BoxKind::TableCell ? 0 : s.margin[i].resolve(cw, 0);
        b->border[i] = cellish ? 0 : s.usedBorder(i);
        b->padding[i] = cellish ? 0 : std::max(0.f, s.padding[i].resolve(cw, 0));
    }
    // Scroll bars that take room (the viewport has those of the root). overflow: scroll always has them; overflow:
    // auto has those that the layout before found necessary.
    if (b->parent && b->element && b->scrolls() && !s.scrollbarsNone) {
        const float bw = s.scrollbarWidth >= 0 ? s.scrollbarWidth : ctx.systemBar;
        const float bh = s.scrollbarHeight >= 0 ? s.scrollbarHeight : ctx.systemBar;
        if (bw > 0 || bh > 0) {
            const ElementRare* rare = b->element->rareIfExists();
            const std::uint8_t found = rare ? rare->barRoom : 0;
            ctx.barBoxes = ctx.barBoxes || s.overflowX == Overflow::Auto || s.overflowY == Overflow::Auto;
            if (s.overflowY == Overflow::Scroll || (s.overflowY == Overflow::Auto && (found & 1)))
                b->barRight = bw;
            if (s.overflowX == Overflow::Scroll || (s.overflowX == Overflow::Auto && (found & 2)))
                b->barBottom = bh;
            b->padding[1] += b->barRight;
            b->padding[2] += b->barBottom;
        }
    }
}

namespace {
void contentWidths(LayoutContext& ctx, LayoutBox* b, float& mn, float& mx);
}

/// A whole number above 0 in an attribute (size, cols, rows); else `fallback`.
static long countAttribute(const Element& e, const Atom& name, long fallback)
{
    long v = 0;
    for (const char ch : trimSpace(e.attribute(name))) {
        if (!isAsciiDigit(ch))
            return fallback;
        v = std::min(v * 10 + (ch - '0'), 100000L);
    }
    return v > 0 ? v : fallback;
}

float textControlWidth(LayoutContext& ctx, const LayoutBox* b)
{
    if (b->control == Control::Select && b->element) {
        // The widest option gives the width of the menu button.
        platform::Font* font = fontFor(*b->style, ctx.platform);
        float w = 0;
        for (Node* n = b->element->firstChild(); n; n = n->traverseNext(b->element)) {
            const Element* o = toElement(n);
            if (!o || !o->hasTag(names::option))
                continue;
            const std::string label = o->hasAttribute(names::label_attr) ? std::string(o->attribute(names::label_attr))
                                                                         : std::string(trimSpace(o->textContent()));
            w = std::max(w, font ? measureText(*font, label, *b->style) : 0);
        }
        // (A list box: 2px on the sides of each row, and the room of a scroll bar.)
        return std::ceil(w) + (b->style->listRows ? 19 : 0);
    }
    if (b->control == Control::None && b->element && b->kind == BoxKind::Block && b->element->hasTag(names::input) &&
        equalsIgnoringCase(b->element->attribute(names::type), "file")) {
        // A file field has the room of 34 digits.
        platform::Font* font = fontFor(*b->style, ctx.platform);
        return std::ceil(34 * (font ? measureText(*font, "0", *b->style) : b->style->fontSize * 0.5f));
    }
    if ((b->control != Control::TextField && b->control != Control::TextArea) || !b->element)
        return -1;
    const Element& e = *b->element;
    platform::Font* font = fontFor(*b->style, ctx.platform);
    if (const std::string_view type = e.attribute(names::type);
        b->control == Control::TextField && font &&
        (equalsIgnoringCase(type, "date") || equalsIgnoringCase(type, "time") || equalsIgnoringCase(type, "datetime-local"))) {
        // A date or time field: the room of its parts (digits, AM or PM), each with 1px on its sides, of the text
        // between them, and 2px at the end. The values are those of Safari.
        auto w = [&](std::string_view t) { return measureText(*font, t, *b->style); };
        // (A digit has the room of the widest one.)
        float digit = 0;
        for (char ch = '0'; ch <= '9'; ++ch)
            digit = std::max(digit, w(std::string_view(&ch, 1)));
        // (Text between parts: a space at its end takes 1px less, and text of spaces only 2px less.)
        auto between = [&](const std::string& t) {
            if (t.empty())
                return 0.f;
            return w(t) - (t.find_first_not_of(' ') == std::string::npos ? 2 : t.back() == ' ' ? 1 : 0);
        };
        // (The formats of the user's region: the separators of the date, 12 or 24 hours.)
        const platform::DateFormat& format = ctx.platform.dateFormat;
        const bool hasDate = !equalsIgnoringCase(type, "time"), hasTime = !equalsIgnoringCase(type, "date");
        float width = 2;
        std::string text;  // the text after the last part
        if (hasDate) {
            width += 8 * digit + 6;
            for (std::size_t i = 0; i < format.date.size(); ++i) {
                const char ch = format.date[i];
                if (ch != 'd' && ch != 'M' && ch != 'y') {
                    if (ch != '\'')
                        text += ch;
                } else if (!text.empty()) {
                    width += between(text);
                    text.clear();
                }
            }
        }
        if (hasDate && hasTime)
            text += format.comma ? ", " : " ";
        width += between(text);
        if (hasTime) {
            width += 4 * digit + 4 + w(":");
            if (format.hour12)
                width += between(format.wordSpace) + std::max(w(format.am), w(format.pm)) + 2;
            // (With seconds, "08:08:08 AM": the text has two colons.)
            if (b->first && b->first->kind == BoxKind::Text) {
                const std::string_view shown(b->first->text, b->first->textLength);
                if (std::count(shown.begin(), shown.end(), ':') == 2)
                    width += w(":") + 2 * digit + 2;
            }
        }
        return width;
    }
    const float avg = font ? font->metrics.avgCharWidth : b->style->fontSize * 0.5f;
    if (b->control == Control::TextArea)
        return std::ceil(avg * float(countAttribute(e, names::cols, 20)));
    // (2px: the room of the caret.)
    // (A number field has no size attribute: the room of 20 characters.)
    const bool number = equalsIgnoringCase(e.attribute(names::type), "number");
    return avg * float(number ? 20 : countAttribute(e, names::size, 20)) + 2 +
           (font && font->metrics.maxCharWidth > 0 ? font->metrics.maxCharWidth - avg : 0) + b->style->fieldWidthAdjust;
}

float textAreaHeight(LayoutContext& ctx, const LayoutBox* b)
{
    platform::Font* font = fontFor(*b->style, ctx.platform);
    if (b->control == Control::Select)  // (a list box: its rows, each with 1px after it but the last)
        return float(b->style->listRows) * (std::floor(font ? font->metrics.lineSpacing() : b->style->fontSize * 1.2f) + 1) - 1;
    const float line = std::floor(b->style->usedLineHeight(font ? font->metrics.lineSpacing() : b->style->fontSize * 1.2f));
    return float(countAttribute(*b->element, names::rows, 2)) * line;
}

/// min-width and max-width that are a content size: the box's content gives it, not its own width.
static float intrinsicLimit(LayoutContext& ctx, LayoutBox* b, Length::Kind kind, float cw)
{
    float mn = 0, mx = 0;
    if (b->kind == BoxKind::Replaced) {
        intrinsicWidths(ctx, b);
        mn = b->minContent, mx = b->maxContent;
    } else {
        contentWidths(ctx, b, mn, mx);
        mx = std::max(mn, mx);
    }
    if (kind == Length::MinContent)
        return mn;
    if (kind == Length::MaxContent)
        return mx;
    // fit-content: the space the container has, between the two.
    return std::min(std::max(mn, cw - b->margin[1] - b->margin[3]), mx);
}

static bool intrinsicKind(const Length& l)
{
    return l.kind == Length::MinContent || l.kind == Length::MaxContent || l.kind == Length::FitContent;
}

static float minWidthOf(LayoutContext& ctx, LayoutBox* b, float cw)
{
    const Length& l = b->style->minWidth;
    if (intrinsicKind(l))
        return intrinsicLimit(ctx, b, l.kind, cw);
    if (!l.isSpecified())
        return 0;
    float v = l.resolve(cw, 0);
    return v + widthExtras(b);
}

static float maxWidthOf(LayoutContext& ctx, LayoutBox* b, float cw)
{
    const Length& l = b->style->maxWidth;
    if (intrinsicKind(l))
        return intrinsicLimit(ctx, b, l.kind, cw);
    if (!l.isSpecified())
        return 1e9f;
    float v = l.resolve(cw, 0);
    return v + widthExtras(b);
}

void computeWidth(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    resolveBoxModel(ctx, b, space.width);
    const ComputedStyle& s = *b->style;
    const float extras = horizontalExtras(b);
    if (space.forcedWidth >= 0) {
        b->w = std::max(space.forcedWidth, extras);
        return;
    }
    const Length& wl = s.width;
    const bool autoLeft = s.margin[3].isAuto(), autoRight = s.margin[1].isAuto();
    float w;
    if (wl.isSpecified() && !b->anonymous) {
        w = wl.resolve(space.width, 0);
        w += widthExtras(b);
    } else if (wl.kind == Length::MinContent && !b->anonymous) {
        intrinsicWidths(ctx, b);
        w = b->minContent;
    } else if (wl.kind == Length::MaxContent && !b->anonymous) {
        intrinsicWidths(ctx, b);
        w = b->maxContent;
    } else if (const float control = textControlWidth(ctx, b); control >= 0) {
        w = control + extras;
    } else if (space.shrinkToFit || (wl.kind == Length::FitContent && !b->anonymous)) {
        intrinsicWidths(ctx, b);
        const float avail = space.width - b->margin[1] - b->margin[3];
        w = std::min(std::max(b->minContent, avail), b->maxContent);
    } else {
        w = space.width - b->margin[1] - b->margin[3];
    }
    if (!b->anonymous) {
        w = std::min(w, maxWidthOf(ctx, b, space.width));
        w = std::max(w, minWidthOf(ctx, b, space.width));
    }
    w = std::max(w, extras);
    b->w = w;
    // Auto margins center a block in its container.
    if (!space.shrinkToFit && !b->anonymous && (autoLeft || autoRight) && b->inFlow()) {
        const float free = space.width - w - (autoLeft ? 0 : b->margin[3]) - (autoRight ? 0 : b->margin[1]);
        if (autoLeft && autoRight) {
            b->margin[3] = b->margin[1] = std::max(0.f, free / 2);
        } else if (autoLeft) {
            b->margin[3] = std::max(0.f, free);
        } else {
            b->margin[1] = std::max(0.f, free);
        }
    } else if (!space.shrinkToFit && b->kind != BoxKind::Table) {
        centerInAlignedParent(b, space.width);  // (a table does it once its width is known)
    }
}

void centerInAlignedParent(LayoutBox* b, float available)
{
    // In a box with text-align: -webkit-center, a block whose margins are not auto is centered with its margins.
    const ComputedStyle& s = *b->style;
    if (b->anonymous || !b->inFlow() || !b->parent || !b->parent->style || !b->parent->style->alignBlocks ||
        s.margin[1].isAuto() || s.margin[3].isAuto())
        return;
    const float free = available - b->w - b->margin[1] - b->margin[3];
    if (free > 0) {
        b->margin[3] += free / 2;
        b->margin[1] += free / 2;
    }
}

float aspectRatioHeight(const LayoutBox* b)
{
    // (A percent height that resolves makes a fixed height, which callers take first.)
    if (b->anonymous || !b->style || !(b->style->aspectRatio > 0) || (b->style->height.isSpecified() && !b->style->height.hasPercent()))
        return -1;
    return b->style->boxSizing == BoxSizing::BorderBox ? b->w / b->style->aspectRatio
                                                       : b->contentWidth() / b->style->aspectRatio + verticalExtras(b);
}

float specifiedHeight(const LayoutBox* b, float ch)
{
    const Length& hl = b->style->height;
    if (b->anonymous || !hl.isSpecified() || (hl.hasPercent() && ch < 0))
        return -1;
    float h = hl.resolve(ch, 0);
    return h + heightExtras(b);
}

float clampHeight(const LayoutBox* b, float h, float ch)
{
    if (!b->anonymous) {
        const ComputedStyle& s = *b->style;
        const float extras = heightExtras(b);
        if (s.maxHeight.isSpecified() && !(s.maxHeight.hasPercent() && ch < 0))
            h = std::min(h, s.maxHeight.resolve(ch, 0) + extras);
        if (s.minHeight.isSpecified() && !(s.minHeight.hasPercent() && ch < 0))
            h = std::max(h, s.minHeight.resolve(ch, 0) + extras);
    }
    return std::max(h, verticalExtras(b));
}

// ------------------------------------------------------------------------------------------------ replaced ---

void layoutReplaced(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    b->itemFlags = 0;
    // A space width below 0 is indefinite (the max-content pass): percentage widths act as auto there.
    const bool widthIndefinite = space.width < 0;
    resolveBoxModel(ctx, b, std::max(0.f, space.width));
    const ComputedStyle& s = *b->style;
    const float hx = horizontalExtras(b), vx = verticalExtras(b);
    const bool contentBox = s.boxSizing == BoxSizing::ContentBox;
    float iw = b->hasIntrinsicSize ? b->intrinsicWidth : 0;
    float ih = b->hasIntrinsicSize ? b->intrinsicHeight : 0;
    float ratio = s.aspectRatio > 0 ? s.aspectRatio : (iw > 0 && ih > 0 ? iw / ih : 0);
    // The content size from the style; auto from the other side and the ratio, then the intrinsic size.
    float w = -1, h = -1;
    if (space.forcedWidth >= 0)
        w = space.forcedWidth - hx;
    else if (s.width.isSpecified() && !(s.width.hasPercent() && widthIndefinite))
        w = s.width.resolve(space.width, 0) - (contentBox ? 0 : hx);
    if (space.forcedHeight >= 0)
        h = space.forcedHeight - vx;
    else if (s.height.isSpecified() && !(s.height.hasPercent() && space.height < 0))
        h = s.height.resolve(space.height, 0) - (contentBox ? 0 : vx);
    if (w < 0 && h < 0 && b->ratioOnly) {
        // A ratio and no size: the width of the space (CSS 2.1 10.3.2). It asks for no width of its own: a box that is
        // as wide as its content (a float, an inline block, a table cell) gets none from it, as in Safari.
        // (A percentage width that has nothing to be a part of gives the 300px of an object without a size.)
        w = widthIndefinite ? (s.width.isSpecified() ? 300 : 0) : std::max(0.f, space.width - hx - b->margin[1] - b->margin[3]);
        h = w / ratio;
    } else if (w < 0 && h < 0) {
        w = iw;
        h = ih;
        if (!b->hasIntrinsicSize && b->control == Control::None && b->element && b->element->hasTag(names::img)) {
            // An image that has not come yet: nothing, or the space its alt text would need.
            w = h = 0;
        }
    } else if (w < 0) {
        w = ratio > 0 ? h * ratio : (iw > 0 ? iw : 300);
    } else if (h < 0) {
        h = ratio > 0 ? w / ratio : (ih > 0 ? ih : 150);
    }
    // max-width: 100% and friends, keeping the ratio when only one side was given.
    const float minW = s.minWidth.isSpecified() && !(s.minWidth.hasPercent() && widthIndefinite)
                           ? s.minWidth.resolve(space.width, 0) - (contentBox ? 0 : hx) : 0;
    const float maxW = s.maxWidth.isSpecified() && !(s.maxWidth.hasPercent() && widthIndefinite)
                           ? s.maxWidth.resolve(space.width, 0) - (contentBox ? 0 : hx) : 1e9f;
    const float minH = s.minHeight.isSpecified() && !(s.minHeight.hasPercent() && space.height < 0)
                           ? s.minHeight.resolve(space.height, 0) - (contentBox ? 0 : vx) : 0;
    const float maxH = s.maxHeight.isSpecified() && !(s.maxHeight.hasPercent() && space.height < 0)
                           ? s.maxHeight.resolve(space.height, 0) - (contentBox ? 0 : vx) : 1e9f;
    const bool heightAuto = !s.height.isSpecified() && space.forcedHeight < 0;
    const bool widthAuto = (!s.width.isSpecified() || (s.width.hasPercent() && widthIndefinite)) && space.forcedWidth < 0;
    if (w > maxW) {
        if (heightAuto && ratio > 0)
            h = maxW / ratio;
        w = maxW;
    }
    if (h > maxH) {
        if (widthAuto && ratio > 0)
            w = maxH * ratio;
        h = maxH;
    }
    w = std::max(w, minW);
    h = std::max(h, minH);
    b->w = std::max(0.f, w) + hx;
    b->h = std::max(0.f, h) + vx;
    b->baseline = b->h;  // the bottom margin edge, from the border box: margins are added by the line
    b->lastBaseline = b->h;
}

// --------------------------------------------------------------------------------------- intrinsic widths ---

namespace {

/// The min-content and max-content widths of the content of `b` (not a replaced box) with its padding and border: not
/// its own width, min-width and max-width.
void contentWidths(LayoutContext& ctx, LayoutBox* b, float& mn, float& mx)
{
    const ComputedStyle& s = *b->style;
    if (const float control = textControlWidth(ctx, b); control >= 0) {
        mn = mx = control + horizontalExtras(b);
        return;
    }
    switch (b->kind) {
    case BoxKind::Flex: flexIntrinsicWidths(ctx, b, mn, mx); break;
    case BoxKind::Grid: gridIntrinsicWidths(ctx, b, mn, mx); break;
    case BoxKind::Table: tableIntrinsicWidths(ctx, b, mn, mx); break;
    default:
        if (b->childrenInline) {
            inlineIntrinsicWidths(ctx, b, mn, mx);
        } else {
            float floatsMax = 0;
            for (LayoutBox* c = b->first; c; c = c->next) {
                if (c->isOutOfFlow())
                    continue;
                intrinsicWidths(ctx, c);
                const float margins = (c->style->margin[1].isFixed() ? c->style->margin[1].px : 0) +
                                      (c->style->margin[3].isFixed() ? c->style->margin[3].px : 0);
                mn = std::max(mn, c->minContent + margins);
                if (c->isFloating())
                    floatsMax += c->maxContent + margins;
                else
                    mx = std::max(mx, c->maxContent + margins);
            }
            mx = std::max(mx, floatsMax);
        }
        break;
    }
    // A query container has inline-size containment: its content gives it no intrinsic width.
    if (!b->anonymous && s.containerType != ContainerType::Normal)
        mn = mx = 0;
    const float extras = horizontalExtras(b);
    mn += extras;
    mx += extras;
}

}  // namespace

float contentMinWidth(LayoutContext& ctx, LayoutBox* b)
{
    intrinsicWidths(ctx, b);
    if (b->anonymous || b->style->width.kind != Length::Fixed || b->kind == BoxKind::TableCell || b->kind == BoxKind::Replaced)
        return b->minContent;
    float mn = 0, mx = 0;
    contentWidths(ctx, b, mn, mx);
    return mn;
}

void intrinsicWidths(LayoutContext& ctx, LayoutBox* b)
{
    if (b->minContent >= 0)
        return;
    resolveBoxModel(ctx, b, 0);
    const ComputedStyle& s = *b->style;
    const float extras = horizontalExtras(b);
    float mn = 0, mx = 0;
    if (!b->anonymous && s.width.kind == Length::Fixed && b->kind != BoxKind::TableCell) {
        // (A border box is not narrower than its padding and borders.)
        mn = mx = s.boxSizing == BoxSizing::ContentBox ? s.width.px + widthExtras(b) : std::max(s.width.px, extras);
    } else switch (b->kind) {
    case BoxKind::Replaced: {
        // The max-content width: percentages act as auto (CSS Sizing 3, 5.2.2).
        Space space;
        space.width = -1;
        layoutReplaced(ctx, b, space);
        // A percentage width makes the minimum 0 (images with max-width: 100% shrink).
        mn = s.width.hasPercent() || s.maxWidth.hasPercent() ? 0 : b->w;
        mx = b->w;
        b->minContent = mn;
        b->maxContent = mx;
        return;
    }
    default: contentWidths(ctx, b, mn, mx); break;
    }
    if (!b->anonymous && b->kind != BoxKind::TableCell) {
        // min-width and max-width of the style (fixed values).
        const auto outer = [&](float px) { return s.boxSizing == BoxSizing::ContentBox ? px + widthExtras(b) : std::max(px, extras); };
        if (s.maxWidth.kind == Length::Fixed) {
            mn = std::min(mn, outer(s.maxWidth.px));
            mx = std::min(mx, outer(s.maxWidth.px));
        }
        if (s.minWidth.kind == Length::Fixed) {
            mn = std::max(mn, outer(s.minWidth.px));
            mx = std::max(mx, outer(s.minWidth.px));
        }
    }
    b->minContent = mn;
    b->maxContent = std::max(mn, mx);
}

// ------------------------------------------------------------------------------------------------- dispatch ---

void layoutItem(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    const float key[4] = {space.width, space.height, space.forcedWidth, space.forcedHeight};
    const std::uint8_t flags = std::uint8_t(1 | (space.shrinkToFit ? 2 : 0) | (space.forcedHeightIndefinite ? 4 : 0));
    if (b->itemFlags == flags && std::equal(key, key + 4, b->itemSpace))
        return;
    layoutBox(ctx, b, space);
    std::copy(key, key + 4, b->itemSpace);
    b->itemFlags = flags;
}

float measureItem(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    const float key[4] = {space.width, space.height, space.forcedWidth, space.forcedHeight};
    const std::uint8_t flags = std::uint8_t(1 | (space.shrinkToFit ? 2 : 0) | (space.forcedHeightIndefinite ? 4 : 0));
    if (b->measureFlags == flags && std::equal(key, key + 4, b->measureSpace))
        return b->measuredHeight;
    layoutItem(ctx, b, space);
    std::copy(key, key + 4, b->measureSpace);
    b->measureFlags = flags;
    b->measuredHeight = b->h;
    return b->h;
}

void layoutBox(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    ++ctx.boxLayouts;
    b->itemFlags = 0;
    switch (b->kind) {
    case BoxKind::Replaced:
        layoutReplaced(ctx, b, space);
        break;
    case BoxKind::Table:
        layoutTable(ctx, b, space);
        break;
    case BoxKind::Flex:
    case BoxKind::Grid: {
        computeWidth(ctx, b, space);
        float content = 0;
        const float fixedHeight = space.forcedHeight >= 0 ? space.forcedHeight : specifiedHeight(b, space.height);
        // (A height from aspect-ratio is definite, also when a column of auto height forces it.)
        const float ratioHeight = aspectRatioHeight(b);
        const float fromRatio = fixedHeight < 0 ? ratioHeight : -1;
        Space inner;
        inner.width = b->contentWidth();
        inner.height = fixedHeight >= 0 && (!space.forcedHeightIndefinite || ratioHeight >= 0) ? std::max(0.f, fixedHeight - verticalExtras(b))
                       : fromRatio >= 0                                                     ? std::max(0.f, fromRatio - verticalExtras(b))
                                                                                            : -1;
        if (inner.height < 0 && fixedHeight >= 0)
            inner.forcedHeight = std::max(0.f, fixedHeight - verticalExtras(b));  // (the height to flex in, not definite)
        if (b->kind == BoxKind::Flex)
            layoutFlex(ctx, b, inner, content);
        else
            layoutGrid(ctx, b, inner, content);
        b->h = fixedHeight >= 0 ? fixedHeight : clampHeight(b, content + verticalExtras(b), space.height);
        if (fixedHeight >= 0)
            b->h = clampHeight(b, b->h, space.height);
        if (fromRatio >= 0)  // (content that does not fit makes the box taller, unless it scrolls or clips)
            b->h = clampHeight(b, b->style->overflowY == Overflow::Visible ? std::max(fromRatio, content + verticalExtras(b)) : fromRatio,
                               space.height);
        break;
    }
    case BoxKind::Inline:
    case BoxKind::Text:
    case BoxKind::LineBreak:
    case BoxKind::TableColumn:
        break;
    default:
        layoutBlock(ctx, b, space);
        break;
    }
    if (b->style && !b->anonymous && b->style->isPositioned() && b != ctx.root)
        layoutPositionedChildren(ctx, b);
}

// ----------------------------------------------------------------------------------------------- positioned ---

void addPositioned(LayoutContext& ctx, LayoutBox* box)
{
    LayoutBox* cb = ctx.root;
    if (box->style->position == Position::Absolute) {
        for (LayoutBox* p = box->parent; p; p = p->parent) {
            if (p->style && !p->anonymous && (p->style->isPositioned() || p->style->transformed()) && p->kind != BoxKind::Inline) {
                cb = p;
                break;
            }
        }
    }
    // Append, to keep tree order. A box that is laid out again (flex, grid and tables do that) is in the list already.
    LayoutBox** tail = &cb->positioned;
    for (; *tail; tail = &(*tail)->nextPositioned)
        if (*tail == box)
            return;
    box->nextPositioned = nullptr;
    *tail = box;
}

void layoutPositionedChildren(LayoutContext& ctx, LayoutBox* cb)
{
    const bool isRoot = cb == ctx.root;
    for (LayoutBox* p = cb->positioned; p; p = p->nextPositioned) {
        const ComputedStyle& s = *p->style;
        const bool fixed = s.position == Position::Fixed;
        // The containing block: the padding box of cb, or the viewport.
        float cbX, cbY, cbW, cbH;
        if (fixed || isRoot) {
            cbW = ctx.viewportWidth;
            cbH = ctx.viewportHeight;
            cbX = isRoot ? -ctx.root->x : 0;
            cbY = isRoot ? -ctx.root->y : 0;
        } else {
            cbX = cb->border[3];
            cbY = cb->border[0];
            cbW = cb->portWidth();
            cbH = cb->portHeight();
        }
        // The parent's offset in cb's frame.
        float px = 0, py = 0;
        for (LayoutBox* a = p->parent; a && a != cb; a = a->parent) {
            px += a->x;
            py += a->y;
        }
        resolveBoxModel(ctx, p, cbW);
        const bool hasLeft = s.left.isSpecified(), hasRight = s.right.isSpecified();
        const bool hasTop = s.top.isSpecified(), hasBottom = s.bottom.isSpecified();
        const float left = s.left.resolve(cbW, 0), right = s.right.resolve(cbW, 0);
        const float top = s.top.resolve(cbH, 0), bottom = s.bottom.resolve(cbH, 0);
        Space space;
        space.width = cbW;
        space.height = cbH;
        FloatContext floats;
        space.floats = &floats;
        space.shrinkToFit = true;
        if (hasLeft && hasRight && !s.width.isSpecified() && p->kind != BoxKind::Replaced) {
            const float ml = s.margin[3].isAuto() ? 0 : p->margin[3], mr = s.margin[1].isAuto() ? 0 : p->margin[1];
            space.forcedWidth = std::max(0.f, cbW - left - right - ml - mr);
        }
        if (hasTop && hasBottom && !s.height.isSpecified() && p->kind != BoxKind::Replaced) {
            const float mt = s.margin[0].isAuto() ? 0 : p->margin[0], mb = s.margin[2].isAuto() ? 0 : p->margin[2];
            space.forcedHeight = std::max(0.f, cbH - top - bottom - mt - mb);
        }
        // Width first (for the auto margins), then the layout.
        layoutBox(ctx, p, space);
        resolveBoxModel(ctx, p, cbW);
        // The static position in a flex or grid parent: the box is alone in the content box of the parent, where the
        // alignment of the parent (and its own align-self, justify-self) puts it.
        float staticX = p->staticX, staticY = p->staticY;
        if (const LayoutBox* parent = p->parent; parent && parent->style && !parent->anonymous &&
                                                 (parent->kind == BoxKind::Flex || parent->kind == BoxKind::Grid)) {
            const ComputedStyle& ps = *parent->style;
            auto share = [](Align a) {
                return a == Align::Center || a == Align::SpaceAround || a == Align::SpaceEvenly ? 0.5f
                       : a == Align::End || a == Align::Right                                 ? 1.f
                                                                                              : 0.f;
            };
            float fx, fy;
            if (parent->kind == BoxKind::Grid) {
                fx = share(s.justifySelf == Align::Auto ? ps.justifyItems : s.justifySelf);
                fy = share(s.alignSelf == Align::Auto ? ps.alignItems : s.alignSelf);
            } else {
                const bool row = ps.flexDirection == FlexDirection::Row || ps.flexDirection == FlexDirection::RowReverse;
                const bool reverse = ps.flexDirection == FlexDirection::RowReverse || ps.flexDirection == FlexDirection::ColumnReverse;
                const float main = reverse ? 1 - share(ps.justifyContent) : share(ps.justifyContent);
                const Align self = s.alignSelf == Align::Auto ? ps.alignItems : s.alignSelf;
                const float cross = self == Align::SpaceAround || self == Align::SpaceEvenly ? 0 : share(self);
                fx = row ? main : cross;
                fy = row ? cross : main;
            }
            staticX += fx * (parent->contentWidth() - p->w - p->margin[1] - p->margin[3]);
            staticY += fy * (parent->contentHeight() - p->h - p->margin[0] - p->margin[2]);
        }
        float x, y;
        if (hasLeft && hasRight && s.margin[3].isAuto() && s.margin[1].isAuto()) {
            const float free = cbW - left - right - p->w;
            p->margin[3] = p->margin[1] = std::max(0.f, free / 2);
        }
        if (hasTop && hasBottom && s.margin[0].isAuto() && s.margin[2].isAuto()) {
            const float free = cbH - top - bottom - p->h;
            p->margin[0] = p->margin[2] = std::max(0.f, free / 2);
        }
        if (hasLeft)
            x = cbX + left + p->margin[3];
        else if (hasRight)
            x = cbX + cbW - right - p->w - p->margin[1];
        else
            x = staticX + px + p->margin[3];
        if (hasTop)
            y = cbY + top + p->margin[0];
        else if (hasBottom)
            y = cbY + cbH - bottom - p->h - p->margin[2];
        else
            y = staticY + py + p->margin[0];
        if (fixed && !isRoot) {
            // In the viewport: the root's frame, relative to the parent through the chain to the root.
            float rx = 0, ry = 0;
            for (LayoutBox* a = p->parent; a; a = a->parent) {
                rx += a->x;
                ry += a->y;
            }
            p->x = x - rx;
            p->y = y - ry;
            if (!hasLeft && !hasRight)
                p->x = staticX + p->margin[3];
            if (!hasTop && !hasBottom)
                p->y = staticY + p->margin[0];
            continue;
        }
        p->x = x - px;
        p->y = y - py;
    }
}

// ----------------------------------------------------------------------------------------------- post passes ---

namespace {

bool anySticky(const LayoutBox* b)
{
    for (; b; b = b->next)
        if ((b->style && !b->anonymous && (b->style->position == Position::Sticky || b->style->position == Position::Fixed)) || anySticky(b->first))
            return true;
    return false;
}

void relativeOffsets(LayoutBox* b, float cbWidth, float cbHeight)
{
    for (; b; b = b->next) {
        // (A text box has the style of its element, which moves with its own box.)
        if (b->style && !b->anonymous && b->kind != BoxKind::Text && b->style->position == Position::Relative) {
            const ComputedStyle& s = *b->style;
            if (s.left.isSpecified())
                b->x += s.left.resolve(cbWidth, 0);
            else if (s.right.isSpecified())
                b->x -= s.right.resolve(cbWidth, 0);
            if (s.top.isSpecified() && !(s.top.hasPercent() && cbHeight < 0))
                b->y += s.top.resolve(cbHeight, 0);
            else if (s.bottom.isSpecified() && !(s.bottom.hasPercent() && cbHeight < 0))
                b->y -= s.bottom.resolve(cbHeight, 0);
        }
        if (b->first)
            relativeOffsets(b->first, b->kind == BoxKind::Inline ? cbWidth : b->contentWidth(),
                            b->kind == BoxKind::Inline ? cbHeight : b->contentHeight());
    }
}

// The extent of a box's content in its own frame; scroll containers keep it and report their own box.
void extents(LayoutBox* b, float& right, float& bottom)
{
    float r = b->w - b->barRight, bt = b->h - b->barBottom;
    for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
        r = std::max(r, b->fragments[i].x + b->fragments[i].w);
        bt = std::max(bt, b->fragments[i].y + b->fragments[i].h);
    }
    for (LayoutBox* c = b->first; c; c = c->next) {
        float cr, cb;
        extents(c, cr, cb);
        if (c->style && c->style->position == Position::Fixed && !c->anonymous)
            continue;
        if (c->style && c->style->transformed() && !c->anonymous) {
            // The box as it is painted: transformed about its transform-origin.
            float m[6];
            c->style->transformMatrix(c->w, c->h, m);
            float mr = -1e30f, mb = -1e30f;
            for (const float px : {0.f, cr})
                for (const float py : {0.f, cb}) {
                    mr = std::max(mr, m[0] * px + m[2] * py + m[4]);
                    mb = std::max(mb, m[1] * px + m[3] * py + m[5]);
                }
            cr = mr;
            cb = mb;
        }
        r = std::max(r, c->x + cr);
        bt = std::max(bt, c->y + cb);
    }
    if (b->scrolls() || (b->style && b->style->overflowX == Overflow::Clip)) {
        // (The extent is in the padding box: content past the border box counts from the padding edge.)
        b->scrollWidth = r > b->w - b->barRight ? r - b->border[3] : b->portWidth();
        b->scrollHeight = bt > b->h - b->barBottom ? bt - b->border[0] : b->portHeight();
        right = b->w;
        bottom = b->h;
        return;
    }
    right = r;
    bottom = bt;
}

// Finds the scroll bars that the boxes with overflow: auto have to get or to lose, and keeps the new state in
// ElementRare::barRoom. True: a state changed.
bool findBars(const LayoutContext& ctx, const LayoutBox* b, bool onlyAdd)
{
    bool changed = false;
    for (; b; b = b->next) {
        if (b->first && findBars(ctx, b->first, onlyAdd))
            changed = true;
        if (!b->parent || !b->element || b->anonymous || !b->scrolls() || b->style->scrollbarsNone)
            continue;
        const ComputedStyle& s = *b->style;
        const float bw = s.scrollbarWidth >= 0 ? s.scrollbarWidth : ctx.systemBar;
        const float bh = s.scrollbarHeight >= 0 ? s.scrollbarHeight : ctx.systemBar;
        const ElementRare* rare = b->element->rareIfExists();
        const std::uint8_t found = rare ? rare->barRoom : 0;
        std::uint8_t now = onlyAdd ? found : 0;
        if (s.overflowY == Overflow::Auto && bw > 0 && b->scrollHeight > b->portHeight() + 0.5f)
            now |= 1;
        if (s.overflowX == Overflow::Auto && bh > 0 && b->scrollWidth > b->portWidth() + 0.5f)
            now |= 2;
        if (now != found) {
            b->element->rare().barRoom = now;
            changed = true;
        }
    }
    return changed;
}

}  // namespace

LayoutResult layoutDocument(Document& doc, mem::Arena& arena, platform::Platform& platform, float width, float height, bool barsOnlyAdd,
                            int scrollbarsAlways)
{
    LayoutResult result;
    LayoutContext ctx{arena, platform, doc, width, height};
    ctx.systemBar = (scrollbarsAlways < 0 ? platform.scrollbarsAlwaysShow() : scrollbarsAlways != 0) ? kSystemScrollbar : 0;
    LayoutBox* root = buildBoxTree(ctx, doc);
    if (!root)
        return result;
    ctx.root = root;
    FloatContext floats;
    Space space;
    space.width = width;
    space.height = height;
    space.floats = &floats;
    root->bfcRoot = true;
    layoutBox(ctx, root, space);
    root->x = root->margin[3];
    root->y = root->margin[0];
    layoutPositionedChildren(ctx, root);
    relativeOffsets(root, width, height);
    result.root = root;
    result.boxLayouts = ctx.boxLayouts;
    result.hasSticky = anySticky(root);
    updateScrollExtents(result, width, height);
    result.barsChanged = ctx.barBoxes && findBars(ctx, root, barsOnlyAdd);
    return result;
}

void updateScrollExtents(LayoutResult& result, float width, float height)
{
    LayoutBox* root = result.root;
    float r, b;
    extents(root, r, b);
    const bool clipX = root->style->overflowX == Overflow::Hidden || root->style->overflowX == Overflow::Clip;
    // A root that scrolls itself reports its box; the page scrolls by its content.
    if (root->scrolls()) {
        r = root->scrollWidth;
        b = root->scrollHeight;
    }
    result.documentWidth = clipX ? width : std::max(width, root->x + r + root->margin[1]);
    result.documentHeight = std::max(height, root->y + b + root->margin[2]);
}

// --------------------------------------------------------------------------------------------- geometry ---

namespace {

void scrollOf(const LayoutBox* b, float& sx, float& sy)
{
    sx = sy = 0;
    if (b->scrolls() && b->element && b->parent) {
        if (const ElementRare* r = b->element->rareIfExists()) {
            sx = r->scrollLeft;
            sy = r->scrollTop;
        }
    }
}

}  // namespace

namespace {

// A rectangle by its edges, in the frame of the content of a scroll port.
struct Edges
{
    float left, top, right, bottom;
};

// Places the sticky boxes among the children of `parent`, whose border box is at (ox, oy). port: the part of the
// content that shows. block: the content box of the containing block. (fx, fy): how far a fixed box here goes from
// its place in the layout to stay in the viewport (the scroll of the page; 0 in a box that stays itself, and in a
// transformed box, which holds its fixed boxes).
void placeStickyIn(LayoutBox* parent, float ox, float oy, const Edges& port, const Edges& block, float fx, float fy)
{
    for (LayoutBox* c = parent->first; c; c = c->next) {
        c->x -= c->stickyX;
        c->y -= c->stickyY;
        c->stickyX = c->stickyY = 0;
        if (!c->style)
            continue;
        const ComputedStyle& s = *c->style;
        const bool own = !c->anonymous && c->kind != BoxKind::Text;
        if (own && s.position == Position::Sticky) {
            // The box stays in the port by its insets, as far as its containing block lets it go.
            const float x = ox + c->x, y = oy + c->y;
            float dx = 0, dy = 0;
            if (s.top.isSpecified())
                dy = std::max(0.f, port.top + s.top.resolve(port.bottom - port.top, 0) - y);
            else if (s.bottom.isSpecified())
                dy = std::min(0.f, port.bottom - s.bottom.resolve(port.bottom - port.top, 0) - (y + c->h));
            dy = std::clamp(dy, std::min(0.f, block.top - (y - c->margin[0])), std::max(0.f, block.bottom - (y + c->h + c->margin[2])));
            if (s.left.isSpecified())
                dx = std::max(0.f, port.left + s.left.resolve(port.right - port.left, 0) - x);
            else if (s.right.isSpecified())
                dx = std::min(0.f, port.right - s.right.resolve(port.right - port.left, 0) - (x + c->w));
            dx = std::clamp(dx, std::min(0.f, block.left - (x - c->margin[3])), std::max(0.f, block.right - (x + c->w + c->margin[1])));
            c->stickyX = dx;
            c->stickyY = dy;
            c->x += dx;
            c->y += dy;
        } else if (own && s.position == Position::Fixed) {
            c->stickyX = fx;
            c->stickyY = fy;
            c->x += fx;
            c->y += fy;
        }
        if (!c->first)
            continue;
        const bool holds = own && s.transformed();
        const float kx = holds ? 0 : fx, ky = holds ? 0 : fy;
        const float cx = ox + c->x, cy = oy + c->y;
        if (own && s.position == Position::Fixed) {
            // (The content of a fixed box does not scroll: nothing sticks in it.)
            const Edges all{-1e30f, -1e30f, 1e30f, 1e30f};
            placeStickyIn(c, cx, cy, all, all, 0, 0);
        } else if (own && c->scrolls()) {
            float sx, sy;
            scrollOf(c, sx, sy);
            const Edges inner{c->border[3] + sx, c->border[0] + sy, c->w - c->border[1] + sx, c->h - c->border[2] + sy};
            placeStickyIn(c, 0, 0, inner, Edges{c->contentX(), c->contentY(), c->contentX() + c->contentWidth(), c->contentY() + c->contentHeight()}, kx, ky);
        } else if (own && c->kind != BoxKind::Inline) {
            placeStickyIn(c, cx, cy, port, Edges{cx + c->contentX(), cy + c->contentY(), cx + c->contentX() + c->contentWidth(), cy + c->contentY() + c->contentHeight()}, kx, ky);
        } else {
            placeStickyIn(c, cx, cy, port, block, kx, ky);
        }
    }
}

}  // namespace

void placeSticky(LayoutBox* root, float scrollX, float scrollY, float viewportWidth, float viewportHeight)
{
    const Edges port{scrollX, scrollY, scrollX + viewportWidth, scrollY + viewportHeight};
    placeStickyIn(root, root->x, root->y, port,
                  Edges{root->x + root->contentX(), root->y + root->contentY(), root->x + root->contentX() + root->contentWidth(),
                        root->y + root->contentY() + root->contentHeight()},
                  scrollX, scrollY);
}

void boxOrigin(const LayoutBox* box, float& x, float& y)
{
    x = box->x;
    y = box->y;
    for (const LayoutBox* p = box->parent; p; p = p->parent) {
        float sx, sy;
        scrollOf(p, sx, sy);
        x += p->x - sx;
        y += p->y - sy;
    }
}

static void fragmentRects(const LayoutBox* b, float ox, float oy, std::vector<Rect>& out)
{
    ox += b->x;
    oy += b->y;
    if (b->kind == BoxKind::Inline || b->kind == BoxKind::Text) {
        for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
            const Fragment& f = b->fragments[i];
            out.push_back(Rect{ox + f.x, oy + f.y, f.w, f.h});
        }
        if (b->kind == BoxKind::Inline && b->fragmentCount == 0)
            for (const LayoutBox* c = b->first; c; c = c->next)
                fragmentRects(c, ox, oy, out);
        return;
    }
    out.push_back(Rect{ox, oy, b->w, b->h});
}

static void applyTransforms(const LayoutBox* b, std::vector<Rect>& rects);

void elementRects(const Element& element, std::vector<Rect>& out, bool transformed)
{
    out.clear();
    const LayoutBox* b = element.box;
    if (!b)
        return;
    float ox = 0, oy = 0;
    if (b->parent) {
        boxOrigin(b->parent, ox, oy);
        float sx, sy;
        scrollOf(b->parent, sx, sy);  // (a child of a scroll container moves with its content)
        ox -= sx;
        oy -= sy;
    }
    fragmentRects(b, ox, oy, out);
    if (transformed)
        applyTransforms(b, out);
}

static bool hasTransform(const LayoutBox* b)
{
    return !b->anonymous && b->style && b->style->transformed() && b->kind != BoxKind::Inline && b->kind != BoxKind::Text;
}

const LayoutBox* holderOf(const LayoutBox* box)
{
    const LayoutBox* a = box->parent;
    while (a && (a->anonymous || !a->style))
        a = a->parent;
    return a;
}

bool inSpaceOfHolder([[maybe_unused]] const LayoutBox* box)
{
#if WEBKIT_WITH_TRANSFORMS_3D
    const LayoutBox* holder = holderOf(box);
    return holder && holder->style->keeps3d() && holder->kind != BoxKind::Inline;
#else
    return false;
#endif
}

Matrix4 placedMatrix(const LayoutBox* box, float x, float y)
{
    const Matrix4 own = Matrix4::translation(x, y) * box->style->transformMatrix4(box->w, box->h) * Matrix4::translation(-x, -y);
#if WEBKIT_WITH_TRANSFORMS_3D
    const LayoutBox* holder = holderOf(box);
    if (holder && holder->style->perspective >= 0) {
        // The place of the holder, from that of the box.
        for (const LayoutBox* a = box; a != holder; a = a->parent) {
            float sx, sy;
            scrollOf(a->parent, sx, sy);
            x += sx - a->x;
            y += sy - a->y;
        }
        x += holder->style->perspectiveOriginX.resolve(holder->w, 0);
        y += holder->style->perspectiveOriginY.resolve(holder->h, 0);
        Matrix4 eye;
        eye.m[11] = -1 / std::max(1.f, holder->style->perspective);
        return Matrix4::translation(x, y) * eye * Matrix4::translation(-x, -y) * own;
    }
#endif
    return own;
}

/// The transforms of `b` and of the boxes around it, for points where layout placed them. (ox, oy): the place of b.
static Matrix4 pageMatrix(const LayoutBox* b, float& ox, float& oy)
{
    Matrix4 outer;
    ox = b->x, oy = b->y;
    if (b->parent) {
        outer = pageMatrix(b->parent, ox, oy);
        float sx, sy;
        scrollOf(b->parent, sx, sy);
        ox += b->x - sx;
        oy += b->y - sy;
        if (!b->anonymous && !inSpaceOfHolder(b))
            outer = outer.flattened();
    }
    return hasTransform(b) ? outer * placedMatrix(b, ox, oy) : outer;
}

static bool anyTransform(const LayoutBox* b)
{
    for (; b; b = b->parent)
        if (hasTransform(b))
            return true;
    return false;
}

bool localPoint(const LayoutBox* box, float& x, float& y)
{
    float ox, oy;
    return !anyTransform(box) || pageMatrix(box, ox, oy).unmap(x, y, x, y);
}

/// The rectangles, which are on the page as layout placed them, as the transforms of `b` and of the boxes around it
/// show them: the box around each turned rectangle.
static void applyTransforms(const LayoutBox* b, std::vector<Rect>& rects)
{
    if (rects.empty() || !anyTransform(b))
        return;
    float ox, oy;
    const Matrix4 m = pageMatrix(b, ox, oy);
    for (Rect& r : rects) {
        float l = 1e30f, t = 1e30f, rt = -1e30f, bt = -1e30f;
        for (const float px : {r.x, r.x + r.w})
            for (const float py : {r.y, r.y + r.h}) {
                float x, y;
                m.map(px, py, x, y);
                l = std::min(l, x), t = std::min(t, y), rt = std::max(rt, x), bt = std::max(bt, y);
            }
        r = Rect{l, t, rt - l, bt - t};
    }
}

void applyElementTransforms(const Element& element, Rect& rect)
{
    if (!element.box)
        return;
    std::vector<Rect> rects{rect};
    applyTransforms(element.box, rects);
    rect = rects[0];
}

static const LayoutBox* textBoxOf(const LayoutBox* b, const Node& text)
{
    for (const LayoutBox* c = b->first; c; c = c->next) {
        if (c->kind == BoxKind::Text && c->node == &text)
            return c;
        // (Boxes of other elements have their own text.)
        if (c->anonymous || !c->element)
            if (const LayoutBox* found = textBoxOf(c, text))
                return found;
    }
    return nullptr;
}

void textRects(const Node& text, const Element& parent, std::size_t start, std::size_t end, platform::Platform& platform,
               std::vector<Rect>& out)
{
    const LayoutBox* b = parent.box ? textBoxOf(parent.box, text) : nullptr;
    if (!b)
        return;
    float ox = 0, oy = 0;
    boxOrigin(b->parent, ox, oy);
    float sx, sy;
    scrollOf(b->parent, sx, sy);
    ox += b->x - sx;
    oy += b->y - sy;
    platform::Font* font = fontFor(*b->style, platform);
    for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
        const Fragment& f = b->fragments[i];
        const std::size_t from = std::max<std::size_t>(start, f.start), to = std::min<std::size_t>(end, f.start + f.length);
        if (from > to || (from == to && start != end))
            continue;
        const float before = font && from > f.start ? measureText(*font, std::string_view(b->text + f.start, from - f.start), *b->style) : 0;
        const float width = to == f.start + f.length ? f.w - before
                            : font ? measureText(*font, std::string_view(b->text + from, to - from), *b->style) : 0;
        out.push_back(Rect{ox + f.x + before, oy + f.y, std::max(0.f, width), f.h});
    }
    applyTransforms(b, out);
}

bool elementRect(const Element& element, Rect& out, bool transformed)
{
    std::vector<Rect> rects;
    elementRects(element, rects, transformed);
    if (rects.empty())
        return false;
    float l = rects[0].x, t = rects[0].y, r = l + rects[0].w, bt = t + rects[0].h;
    for (const Rect& x : rects) {
        l = std::min(l, x.x);
        t = std::min(t, x.y);
        r = std::max(r, x.x + x.w);
        bt = std::max(bt, x.y + x.h);
    }
    out = Rect{l, t, r - l, bt - t};
    return true;
}

// -------------------------------------------------------------------------------------------- hit testing ---

namespace {

// The stacking order, as the painter has it. A box that makes a stacking context is painted after the flow of the
// context that holds it, by its z-index. A positioned box with z-index auto is "flat": its descendants with a z-index
// other than 0 are in the order of the context that holds it.
bool stacks(const LayoutBox* c)
{
    if (!c->style || c->anonymous || c->kind == BoxKind::Text)
        return false;
    const ComputedStyle& s = *c->style;
    const bool item = c->parent && (c->parent->kind == BoxKind::Flex || c->parent->kind == BoxKind::Grid);
    return c->isOutOfFlow() || s.position == Position::Relative || s.position == Position::Sticky || s.opacity < 1 ||
#if WEBKIT_WITH_TRANSFORMS_3D
           s.backfaceHidden ||
#endif
           s.transformed() || s.hasFilterOrClip || s.masked || (!s.zIndexAuto && item);
}

bool flatContext(const LayoutBox* b)
{
    const ComputedStyle& s = *b->style;
#if WEBKIT_WITH_TRANSFORMS_3D
    if (s.backfaceHidden)
        return false;
#endif
    return b->parent && !b->topLayer && s.zIndexAuto && (s.position == Position::Absolute || s.position == Position::Relative) &&
           !(s.opacity < 1 || s.transformed() || s.hasFilterOrClip || s.masked || s.clipEmpty);
}

int zOf(const LayoutBox* c) { return c->topLayer ? INT_MAX : c->style->zIndexAuto ? 0 : c->style->zIndex; }

struct Stacked
{
    LayoutBox* box;
    float ox, oy;  // the frame of its parent
    int z;
};

// The boxes under b (whose frame is at ox, oy) that are in the stacking order of the context that holds b, in paint
// order: with `hoisting`, b is in a flat context, and only those with a z-index other than 0 count.
void collectStacked(LayoutBox* b, float ox, float oy, float x, float y, bool hoisting, std::vector<Stacked>& out)
{
    ox += b->x;
    oy += b->y;
    const bool inlineish = b->kind == BoxKind::Inline || b->kind == BoxKind::Text;
    // (Outside the clip of a scroll container nothing inside counts.)
    if (!inlineish && b->scrolls() && b->parent && (x < ox || y < oy || x >= ox + b->w || y >= oy + b->h))
        return;
    float sx, sy;
    scrollOf(b, sx, sy);
    const float cx = inlineish ? ox : ox - sx, cy = inlineish ? oy : oy - sy;
    for (LayoutBox* c = b->first; c; c = c->next) {
        if (!c->style)
            continue;
        if (!stacks(c)) {
            collectStacked(c, cx, cy, x, y, hoisting, out);
            continue;
        }
        const int z = zOf(c);
        if (!hoisting || z != 0)
            out.push_back(Stacked{c, cx, cy, z});
        if (z == 0 && flatContext(c))
            collectStacked(c, cx, cy, x, y, true, out);
    }
}

#if WEBKIT_WITH_TRANSFORMS_3D
/// A box of a space (transform-style: preserve-3d), without the boxes in it that have their own place in the space.
struct SpacePlane
{
    LayoutBox* box;
    float ox, oy;  // the frame of its parent
    Matrix4 m;
    float z;       // at the point
};

// The planes of the space of b that have the point (x, y), in the order of the paint when they are at one depth.
void collectPlanes(LayoutBox* b, float ox, float oy, const Matrix4& outer, float x, float y, std::vector<SpacePlane>& out)
{
    const Matrix4 m = outer * placedMatrix(b, ox + b->x, oy + b->y);
    std::vector<Stacked> stacked;
    if (b->style->keeps3d())
        collectStacked(b, ox, oy, x, y, false, stacked);
    stacked.erase(std::remove_if(stacked.begin(), stacked.end(), [&](const Stacked& s) { return holderOf(s.box) != b; }), stacked.end());
    std::stable_sort(stacked.begin(), stacked.end(), [](const Stacked& p, const Stacked& q) { return p.z < q.z; });
    for (const Stacked& s : stacked)
        if (s.z < 0)
            collectPlanes(s.box, s.ox, s.oy, m, x, y, out);
    float lx, ly, px, py, z;
    if (!(b->style->backfaceHidden && m.facesAway()) && m.unmap(x, y, lx, ly)) {
        m.map(lx, ly, px, py, &z);
        out.push_back(SpacePlane{b, ox, oy, m, z});
    }
    for (const Stacked& s : stacked)
        if (s.z >= 0)
            collectPlanes(s.box, s.ox, s.oy, m, x, y, out);
}
#endif

// `flow`: b is in the flow of a stacking context, which tests the boxes of its stacking order itself. `placed`: b is a
// plane of a space, with this matrix.
bool hitBox(LayoutBox* b, float ox, float oy, float x, float y, HitResult& out, platform::Platform& platform, bool flow = false,
            const Matrix4* placed = nullptr)
{
    if (!b->style || b->style->display == Display::None || (b->style->clipEmpty && b->isOutOfFlow()))
        return false;
#if WEBKIT_WITH_TRANSFORMS_3D
    const bool space = b->style->keeps3d() && hasTransform(b);
    if (space && !placed) {
        std::vector<SpacePlane> planes;
        collectPlanes(b, ox, oy, Matrix4(), x, y, planes);
        std::reverse(planes.begin(), planes.end());
        std::stable_sort(planes.begin(), planes.end(), [](const SpacePlane& p, const SpacePlane& q) { return p.z > q.z + 1e-3f; });
        for (const SpacePlane& p : planes)
            if (hitBox(p.box, p.ox, p.oy, x, y, out, platform, false, &p.m))
                return true;
        return false;
    }
#endif
    if (placed || hasTransform(b)) {
        const Matrix4 m = placed ? *placed : placedMatrix(b, ox + b->x, oy + b->y);
#if WEBKIT_WITH_TRANSFORMS_3D
        if (b->style->backfaceHidden && m.facesAway())
            return false;
#endif
        if (!m.unmap(x, y, x, y))
            return false;
    }
#if WEBKIT_WITH_CLIP_PATH
    if (b->style->clipPath) {
        DisplayList list;
        if (clipPathOf(b, ox + b->x, oy + b->y, list) && !svg::clipPathHas(list, x, y))
            return false;
    }
#endif
    std::vector<Stacked> stacked;
    if (!flow) {
        collectStacked(b, ox, oy, x, y, false, stacked);
        // (Those with a z-index other than 0 under a flat context are in the order of the context that holds it.)
        if (flatContext(b))
            stacked.erase(std::remove_if(stacked.begin(), stacked.end(), [](const Stacked& s) { return s.z != 0; }), stacked.end());
#if WEBKIT_WITH_TRANSFORMS_3D
        if (space)  // (they are planes themselves)
            stacked.erase(std::remove_if(stacked.begin(), stacked.end(), [&](const Stacked& s) { return holderOf(s.box) == b; }), stacked.end());
#endif
        std::stable_sort(stacked.begin(), stacked.end(), [](const Stacked& p, const Stacked& q) { return p.z < q.z; });
    }
    ox += b->x;
    oy += b->y;
    const bool inlineish = b->kind == BoxKind::Inline || b->kind == BoxKind::Text;
    if (!inlineish && b->scrolls()) {
        // Outside the clip: nothing inside counts.
        if (x < ox || y < oy || x >= ox + b->w || y >= oy + b->h)
            return false;
    }
    float sx, sy;
    scrollOf(b, sx, sy);
    // The last painted first: the stacking order from the highest z-index down to 0, then the flow, then the boxes
    // with a negative z-index.
    for (auto it = stacked.rbegin(); it != stacked.rend(); ++it)
        if (it->z >= 0 && hitBox(it->box, it->ox, it->oy, x, y, out, platform))
            return true;
    for (LayoutBox* c = b->last; c; c = c->prev)
        if (!stacks(c) && hitBox(c, inlineish ? ox : ox - sx, inlineish ? oy : oy - sy, x, y, out, platform, true))
            return true;
    for (auto it = stacked.rbegin(); it != stacked.rend(); ++it)
        if (it->z < 0 && hitBox(it->box, it->ox, it->oy, x, y, out, platform))
            return true;
    const bool visible = b->style->visibility == Visibility::Visible && !b->style->pointerEventsNone;
    if (inlineish) {
        for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
            const Fragment& f = b->fragments[i];
            if (x >= ox + f.x && x < ox + f.x + f.w && y >= oy + f.y && y < oy + f.y + f.h && visible) {
                out.box = b;
                out.x = x, out.y = y;
                out.localX = x - ox - f.x;
                out.localY = y - oy - f.y;
                if (b->kind == BoxKind::Text) {
                    out.textNode = b->node;
                    platform::Font* font = fontFor(*b->style, platform);
                    out.textOffset = f.start + std::uint32_t(font ? font->offsetForX(std::string_view(b->text + f.start, f.length), out.localX) : 0);
                }
                return true;
            }
        }
        return false;
    }
    if (visible && x >= ox && y >= oy && x < ox + b->w && y < oy + b->h) {
        out.box = b;
        out.x = x, out.y = y;
        out.localX = x - ox;
        out.localY = y - oy;
        return true;
    }
    return false;
}

}  // namespace

#if WEBKIT_WITH_CLIP_PATH
bool clipPathOf(const LayoutBox* b, float x, float y, DisplayList& out)
{
    const ClipShape* shape = b->style->clipPath;
    // (The parts of the text of an element have its style too: only its box clips.)
    if (!shape || b->anonymous || b->kind == BoxKind::Text)
        return false;
    float box[4] = {x, y, b->w, b->h};
    if (b->kind == BoxKind::Inline) {
        // The box around its parts on the lines.
        float l = 1e9f, t = 1e9f, r = -1e9f, e = -1e9f;
        for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
            const Fragment& f = b->fragments[i];
            l = std::min(l, f.x), t = std::min(t, f.y), r = std::max(r, f.x + f.w), e = std::max(e, f.y + f.h);
        }
        if (r < l)
            return false;
        box[0] = x + l, box[1] = y + t, box[2] = r - l, box[3] = e - t;
    }
    float side[4];
    for (int i = 0; i < 4; ++i)
        side[i] = shape->area == ClipShape::MarginBox    ? -b->margin[i]
                  : shape->area == ClipShape::PaddingBox ? b->border[i]
                  : shape->area == ClipShape::ContentBox ? b->border[i] + b->padding[i]
                                                         : 0;
    const float area[4] = {box[0] + side[3], box[1] + side[0], std::max(0.f, box[2] - side[1] - side[3]), std::max(0.f, box[3] - side[0] - side[2])};
    return svg::clipPath(*shape, b->element, box, area, out);
}
#endif

HitResult hitTest(LayoutBox* root, float x, float y, platform::Platform& platform)
{
    HitResult result;
    if (!root)
        return result;
    if (!hitBox(root, 0, 0, x, y, result, platform)) {
        result.box = root;
        result.x = x, result.y = y;
        result.localX = x - root->x;
        result.localY = y - root->y;
    }
    // The element: the box's own, or the nearest one above.
    for (LayoutBox* b = result.box; b; b = b->parent) {
        if (b->element) {
            result.element = b->element;
            break;
        }
    }
    // In an <svg>: the shape or the text at the point.
    if (const LayoutBox* b = result.box; b && b->element && b->element == result.element && b->element->ns() == Namespace::Svg &&
                                         b->element->localName() == names::svg) {
        const float cx = result.x - result.localX + b->contentX(), cy = result.y - result.localY + b->contentY();
        if (const Element* shape = svg::hitTest(*b->element, cx, cy, b->contentWidth(), b->contentHeight(), result.x, result.y, platform))
            result.element = const_cast<Element*>(shape);
    }
    return result;
}

}  // namespace webkit
