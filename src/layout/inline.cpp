// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Inline flow. The inline content of a block container becomes a list of items (words, spaces, the starts and ends
// of inline boxes, atomic boxes, forced breaks, floats). Lines take items while they fit beside the floats; each line
// then gets its height from the fonts and vertical-align of its items, its alignment from text-align, and the boxes
// get their fragments.

#include <algorithm>
#include <cmath>
#include <vector>

#include "base/string.hpp"
#include "layout/layout.hpp"
#include "dom/document.hpp"

namespace webkit {

namespace {

struct Item
{
    enum Type : std::uint8_t
    {
        Text,
        Start,
        End,
        Atomic,
        Break,
        Float,
        OutOfFlow,
    };
    Type type;
    bool space = false;       ///< a collapsible space
    bool breakAfter = false;  ///< a line may end after this item
    LayoutBox* box;
    std::uint32_t start = 0, length = 0;
    float width = 0;
};

bool isCjk(std::uint32_t cp)
{
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF) || (cp >= 0x3000 && cp <= 0x303F);
}

class ItemBuilder
{
public:
    ItemBuilder(LayoutContext& ctx, std::vector<Item>& items, float containerWidth, bool layoutAtomics, float containerHeight = -1)
        : ctx_(ctx), items_(items), width_(containerWidth), height_(containerHeight), layoutAtomics_(layoutAtomics)
    {
    }

    void walk(LayoutBox* parent)
    {
        for (LayoutBox* c = parent->first; c; c = c->next) {
            if (c->isOutOfFlow()) {
                items_.push_back(Item{Item::OutOfFlow, false, false, c});
                continue;
            }
            if (c->isFloating()) {
                items_.push_back(Item{Item::Float, false, false, c});
                continue;
            }
            switch (c->kind) {
            case BoxKind::Text:
                text(c);
                break;
            case BoxKind::LineBreak:
                items_.push_back(Item{Item::Break, false, true, c});
                lastSpace_ = true;
                break;
            case BoxKind::Inline: {
                resolveBoxModel(ctx_, c, width_);
                c->fragmentCount = 0;
                Item start{Item::Start, false, false, c};
                start.width = c->margin[3] + c->border[3] + c->padding[3];
                items_.push_back(start);
                walk(c);
                Item end{Item::End, false, false, c};
                end.width = c->margin[1] + c->border[1] + c->padding[1];
                items_.push_back(end);
                break;
            }
            default: {
                // An atomic inline: one piece.
                Item a{Item::Atomic, false, true, c};
                if (layoutAtomics_) {
                    Space space;
                    space.width = width_;
                    space.height = height_;  // (a percentage height of an inline-block)
                    space.shrinkToFit = true;
                    FloatContext floats;
                    space.floats = &floats;
                    layoutBox(ctx_, c, space);
                    a.width = c->w + c->margin[1] + c->margin[3];
                } else {
                    intrinsicWidths(ctx_, c);
                    resolveBoxModel(ctx_, c, 0);
                    a.width = c->maxContent + c->margin[1] + c->margin[3];
                    a.start = 0;
                    a.length = 0;
                    minWidths_.push_back(c->minContent + c->margin[1] + c->margin[3]);
                }
                // A break is allowed before and after an atomic box.
                if (!items_.empty())
                    markBreakBefore();
                items_.push_back(a);
                lastSpace_ = false;
                break;
            }
            }
        }
    }

    std::vector<float> minWidths_;

private:
    void markBreakBefore()
    {
        for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
            if (it->type == Item::Start || it->type == Item::End)
                continue;
            it->breakAfter = true;
            return;
        }
    }

    void push(LayoutBox* box, std::uint32_t start, std::uint32_t length, bool space, bool breakAfter, platform::Font* font)
    {
        Item it{Item::Text, space, breakAfter, box, start, length};
        it.width = font ? measureText(*font, std::string_view(box->text + start, length), *box->style) : 0;
        items_.push_back(it);
    }

    void text(LayoutBox* b)
    {
        b->fragmentCount = 0;
        const ComputedStyle& s = *b->style;
        platform::Font* font = fontFor(s, ctx_.platform);
        const std::string_view t(b->text, b->textLength);
        const bool collapse = !s.preservesSpaces();
        const bool wraps = s.wraps();
        const bool breakAll = s.wordBreak == WordBreak::BreakAll;
        std::size_t i = 0;
        while (i < t.size()) {
            const char c = t[i];
            if (c == '\n') {
                items_.push_back(Item{Item::Break, false, true, b, std::uint32_t(i), 1});
                lastSpace_ = true;
                ++i;
                continue;
            }
            if (c == ' ') {
                std::size_t j = i;
                while (j < t.size() && t[j] == ' ')
                    ++j;
                if (collapse) {
                    if (!lastSpace_)
                        push(b, std::uint32_t(i), 1, true, wraps, font);
                    lastSpace_ = true;
                } else {
                    // Preserved spaces: one item each, so pre-wrap can break between them.
                    for (std::size_t k = i; k < j; ++k)
                        push(b, std::uint32_t(k), 1, false, wraps, font);
                    lastSpace_ = false;
                }
                i = j;
                continue;
            }
            // A word: up to a space, a newline, a hyphen (a break after it), or a CJK character (each one alone).
            std::size_t j = i;
            bool cjk = false;
            while (j < t.size() && t[j] != ' ' && t[j] != '\n') {
                std::size_t k = j;
                const std::uint32_t cp = nextCodePoint(t, k);
                if (isCjk(cp) || breakAll) {
                    if (j == i) {
                        j = k;
                        cjk = true;
                    }
                    break;
                }
                j = k;
                if (cp == '-' && j < t.size() && t[j] != ' ')
                    break;
            }
            const bool hyphenBreak = j > i && t[j - 1] == '-';
            push(b, std::uint32_t(i), std::uint32_t(j - i), false, wraps && (cjk || hyphenBreak), font);
            lastSpace_ = false;
            i = j;
        }
    }

    LayoutContext& ctx_;
    std::vector<Item>& items_;
    float width_;
    float height_;
    bool layoutAtomics_;
    bool lastSpace_ = true;  // at the start, a space collapses away
};

void addFragment(LayoutContext& ctx, LayoutBox* b, const Fragment& f)
{
    if (b->fragmentCount == b->fragmentCapacity) {
        const std::uint32_t cap = b->fragmentCapacity ? b->fragmentCapacity * 2 : 4;
        Fragment* n = ctx.arena.allocateArray<Fragment>(cap);
        for (std::uint32_t i = 0; i < b->fragmentCount; ++i)
            n[i] = b->fragments[i];
        b->fragments = n;
        b->fragmentCapacity = cap;
    }
    b->fragments[b->fragmentCount++] = f;
}

struct Metrics
{
    float ascent, descent;  ///< of the font
    float over, under;      ///< the half-leading above the ascent and below the descent
};

Metrics metricsOf(LayoutContext& ctx, const ComputedStyle& s)
{
    platform::Font* font = fontFor(s, ctx.platform);
    Metrics m{s.fontSize * 0.8f, s.fontSize * 0.2f, 0, 0};
    if (font) {
        m.ascent = font->metrics.ascent;
        m.descent = font->metrics.descent;
    }
    float lh = s.usedLineHeight(font ? font->metrics.lineSpacing() : s.fontSize * 1.2f);
    // A line height that the style gives is cut to whole px, as Safari does (19.5px and 19.9px are 19px high lines).
    // (A number is a percentage there: 1.30769231 of 13px is 16.999998px, a 16px line.)
    if (s.lineHeightFactor > 0)
        lh = float(std::floor(double(float(double(s.lineHeightFactor) * 100)) * s.fontSize / 100));
    else if (s.lineHeight >= 0)
        lh = std::floor(lh);
    // An odd leading: the part above is the smaller one, as Safari has it (the ascent with it is a whole number).
    m.over = std::floor((lh - (m.ascent + m.descent)) / 2 + 0.001f);
    m.under = lh - (m.ascent + m.descent) - m.over;
    return m;
}

/// How far down a box moves from its parent's baseline (vertical-align). Negative is up.
float baselineShift(LayoutContext& ctx, const ComputedStyle& s, const ComputedStyle& parent)
{
    switch (s.verticalAlign) {
    // (The offsets of Safari.)
    case VerticalAlign::Sub: return parent.fontSize / 5 + 1;
    case VerticalAlign::Super: return -(parent.fontSize / 3 + 1);
    case VerticalAlign::Length: {
        const Metrics m = metricsOf(ctx, s);
        return -s.verticalAlignLength.resolve(m.ascent + m.descent + m.over + m.under, 0);
    }
    default: return 0;
    }
}

struct Placed
{
    std::size_t item;
    float x;
    float shift;  ///< baseline shift
    float extra;  ///< justification added after this item
};

}  // namespace

/// text-box-trim of a block container: bit 1 the start, bit 2 the end. A block has the trim of its parent block too
/// when it is the first box (the start) or the last box (the end) of the parent's flow.
int textBoxTrimOf(const LayoutBox* b)
{
    int trim = b->anonymous ? 0 : b->style->textBoxTrim;
    const LayoutBox* p = b->parent;
    auto inFlow = [](const LayoutBox* c) { return !c->style->isFloating() && !c->style->isOutOfFlow(); };
    if (trim == 3 || !p || p->kind != BoxKind::Block || p->childrenInline || b->kind != BoxKind::Block || !inFlow(b))
        return trim;
    const int up = textBoxTrimOf(p);
    const LayoutBox* first = nullptr;
    const LayoutBox* last = nullptr;
    for (const LayoutBox* c = p->first; c && up; c = c->next) {
        if (!inFlow(c))
            continue;
        if (!first)
            first = c;
        last = c;
    }
    return trim | (first == b ? up & 1 : 0) | (last == b ? up & 2 : 0);
}

void layoutInlineContent(LayoutContext& ctx, LayoutBox* b, const Space& inner, float& contentHeight)
{
    std::vector<Item> items;
    items.reserve(64);
    ItemBuilder builder(ctx, items, inner.width, true, inner.height);
    builder.walk(b);
    b->lineCount = 0;
    b->lines = nullptr;
    if (ctx.clampLines == 0) {
        // After the last line of -webkit-line-clamp: no lines.
        contentHeight = 0;
        return;
    }

    const ComputedStyle& cs = *b->style;
    const Metrics strut = metricsOf(ctx, cs);
    const float strutAscent = strut.ascent + strut.over;
    const float strutDescent = strut.descent + strut.under;
    // text-box-trim: the first line starts at the top edge of the text (text-box-edge), the last one ends at its bottom.
    const int trim = textBoxTrimOf(b);
    float trimOver = strut.ascent;
    if (trim && (cs.textBoxEdgeOver == 1 || cs.textBoxEdgeOver == 2)) {
        platform::Font* font = fontFor(cs, ctx.platform);
        const float em = cs.textBoxEdgeOver == 1 ? 0.7f : 0.5f;
        trimOver = std::round(font ? (cs.textBoxEdgeOver == 1 ? font->metrics.capHeight : font->metrics.xHeight) : cs.fontSize * em);
    }
    FloatContext& floats = *inner.floats;
    const float originX = b->contentX(), originY = b->contentY();

    std::vector<LineBox> lines;
    float y = 0;
    std::size_t i = 0;
    bool firstLine = true;
    std::vector<LayoutBox*> open;  // inline boxes open at the start of the line
    std::vector<Placed> placed;
    // The float items before this one are placed. (A line that starts again, below the floats or after an earlier
    // break, comes to them again.)
    std::size_t floatsDone = 0;

    while (i < items.size()) {
        // The space for this line.
        float lineLeft, lineRight;
        {
            float l, r;
            floats.available(inner.bfcY + y, strutAscent + strutDescent, inner.bfcX, inner.bfcX + inner.width, l, r);
            lineLeft = l - inner.bfcX;
            lineRight = r - inner.bfcX;
        }
        float indent = firstLine ? cs.textIndent.resolve(inner.width, 0) : 0;
        // Skip spaces at the start of the line.
        while (i < items.size() && items[i].type == Item::Text && items[i].space)
            ++i;
        if (i >= items.size())
            break;

        const std::size_t lineStart = i;
        float x = 0;
        std::size_t breakAt = std::size_t(-1);  // the last item after which the line may end
        bool forced = false;
        Clear breakClear = Clear::None;  // of the <br> that ends the line: the next line starts below those floats
        bool content = false;
        // As Safari: text that cannot break and has a space in it (white-space: nowrap) stays on the line when it is
        // too wide by no more than that space.
        float slack = 0;
        std::size_t k = i;
        for (; k < items.size(); ++k) {
            Item& it = items[k];
            if (it.type == Item::Float) {
                if (k < floatsDone)
                    continue;
                floatsDone = k + 1;
                LayoutBox* f = it.box;
                Space fs;
                fs.width = inner.width;
                fs.height = inner.height;
                fs.shrinkToFit = true;
                FloatContext floatOwn;
                fs.floats = &floatOwn;
                layoutBox(ctx, f, fs);
                const float mw = f->w + f->margin[1] + f->margin[3];
                // It goes on this line when it fits, else below it.
                const float top = (x + indent + mw <= lineRight - lineLeft || !content) ? y : y + strutAscent + strutDescent;
                float fx, fy;
                placeFloat(ctx, f, floats, inner.bfcX, inner.bfcY, inner.width, top, fx, fy);
                f->x = originX + fx + f->margin[3];
                f->y = originY + fy + f->margin[0];
                float l, r;
                floats.available(inner.bfcY + y, strutAscent + strutDescent, inner.bfcX, inner.bfcX + inner.width, l, r);
                lineLeft = l - inner.bfcX;
                lineRight = r - inner.bfcX;
                continue;
            }
            if (it.type == Item::OutOfFlow)
                continue;
            if (it.type == Item::Break) {
                forced = true;
                if (it.box->kind == BoxKind::LineBreak)
                    breakClear = it.box->style->clear;
                ++k;
                break;
            }
            // A space before the first content of the line (after a float, or at the start of an inline box) collapses.
            if (it.type == Item::Text && it.space && !content) {
                it.width = 0;
                continue;
            }
            const float available = lineRight - lineLeft - indent;
            const bool fits = x + it.width <= available + 0.01f + slack || (it.type == Item::Text && it.space);
            if (!fits && content && breakAt != std::size_t(-1)) {
                k = breakAt + 1;
                break;
            }
            // No break opportunity yet: the item joins the line, which overflows.
            x += it.width;
            if (it.type == Item::Text || it.type == Item::Atomic)
                content = true;
            if (it.type == Item::Text && it.space && !it.breakAfter && !it.box->style->preservesSpaces())
                slack = it.width;
            else if (it.breakAfter)
                slack = 0;
            if (it.breakAfter) {
                // The break goes after any inline ends that follow directly.
                std::size_t e = k;
                while (e + 1 < items.size() && items[e + 1].type == Item::End)
                    ++e;
                breakAt = e;
                if (!fits && content && e > k) {
                    k = e + 1;
                    break;
                }
            }
            if (!fits && breakAt == std::size_t(-1) && it.type == Item::Text && it.box->style->overflowWrapAnywhere &&
                it.box->style->wraps() && it.length > 1) {
                // An unbreakable word that does not fit: split it where it overflows.
                LayoutBox* tb = it.box;
                platform::Font* font = fontFor(*tb->style, ctx.platform);
                const float room = available - (x - it.width);
                const std::string_view word(tb->text + it.start, it.length);
                std::size_t cut = font ? font->offsetForX(word, std::max(0.f, room)) : 1;
                if (cut == 0) {
                    std::size_t one = 0;
                    nextCodePoint(word, one);
                    cut = one;
                }
                if (cut < it.length) {
                    Item rest = it;
                    rest.start = it.start + std::uint32_t(cut);
                    rest.length = it.length - std::uint32_t(cut);
                    rest.width = font ? measureText(*font, word.substr(cut), *tb->style) : 0;
                    it.length = std::uint32_t(cut);
                    it.width = font ? measureText(*font, word.substr(0, cut), *tb->style) : 0;
                    it.breakAfter = true;
                    items.insert(items.begin() + std::ptrdiff_t(k) + 1, rest);
                    if (floatsDone > k + 1)
                        ++floatsDone;
                    k = k + 1;
                    break;
                }
            }
        }
        std::size_t lineEnd = std::min(k, items.size());  // [lineStart, lineEnd)
        if (lineEnd == lineStart && !forced)
            lineEnd = lineStart + 1;

        // A line with nothing that fits beside floats moves below them.
        bool hasContent = false;
        for (std::size_t q = lineStart; q < lineEnd; ++q)
            if (items[q].type == Item::Text || items[q].type == Item::Atomic)
                hasContent = true;
        if (hasContent && lineRight - lineLeft < inner.width && !floats.floats.empty()) {
            // (The space at the end of the line takes no width.)
            float used = 0, sinceContent = 0;
            for (std::size_t q = lineStart; q < lineEnd; ++q) {
                if (items[q].type == Item::Float || items[q].type == Item::OutOfFlow)
                    continue;
                if (items[q].type == Item::Text && items[q].space) {
                    sinceContent += items[q].width;
                    continue;
                }
                used += sinceContent + items[q].width;
                sinceContent = 0;
            }
            if (used > lineRight - lineLeft - indent + 0.01f) {
                float next = 1e9f;
                for (const FloatBox& f : floats.floats)
                    if (f.bottom > inner.bfcY + y + 0.01f)
                        next = std::min(next, f.bottom);
                if (next < 1e9f) {
                    y = next - inner.bfcY;
                    i = lineStart;
                    continue;
                }
            }
        }

        // Trailing spaces hang: they take no width.
        std::size_t last = lineEnd;
        while (last > lineStart && ((items[last - 1].type == Item::Text && items[last - 1].space) ||
                                    items[last - 1].type == Item::End || items[last - 1].type == Item::Break))
            --last;

        // Horizontal positions.
        placed.clear();
        float used = 0;
        int spaces = 0;
        for (std::size_t q = lineStart; q < lineEnd; ++q) {
            const Item& it = items[q];
            if (it.type == Item::Float)
                continue;
            const bool hanging = q >= last && it.type == Item::Text && it.space;
            placed.push_back(Placed{q, used, 0, 0});
            if (!hanging && it.type != Item::OutOfFlow)
                used += it.width;
            if (it.type == Item::Text && it.space && q < last)
                ++spaces;
        }
        const float lineWidth = lineRight - lineLeft - indent;
        float free = lineWidth - used;
        float offset = 0;
        TextAlign align = cs.textAlign;
        if (align == TextAlign::Start)
            align = cs.rtl ? TextAlign::Right : TextAlign::Left;
        else if (align == TextAlign::End)
            align = cs.rtl ? TextAlign::Left : TextAlign::Right;
        const bool lastLine = forced || lineEnd >= items.size();
        if (free > 0) {
            if (align == TextAlign::Right)
                offset = free;
            else if (align == TextAlign::Center)
                offset = free / 2;
            else if (align == TextAlign::Justify && !lastLine && spaces > 0) {
                const float each = free / float(spaces);
                float add = 0;
                for (Placed& p : placed) {
                    p.x += add;
                    if (items[p.item].type == Item::Text && items[p.item].space && p.item < last) {
                        p.extra = each;
                        add += each;
                    }
                }
            }
        }

        // Vertical: the baseline shifts of the open inline boxes, then the extents.
        // Quirks mode: the block's own line height counts only on a line with text or a line break, and an inline box
        // with no text, border, padding or margin adds no height (a line of images is as tall as the images).
        const bool quirk = ctx.doc.quirksMode;
        float ascent = strutAscent, descent = strutDescent;
        if (quirk) {
            // (The marker of a list item is text on its first line.)
            const LayoutBox* item = b->anonymous && b->parent && b->parent->first == b ? b->parent : b;
            bool strut = firstLine && item->listMarkerOutside && item->marker;
            // (A line break counts on a line with no box: an empty line is a line of text.)
            // (Text in an inline box counts for that box, not for the block.)
            bool content = false;
            const Item* lineBreak = nullptr;
            for (std::size_t q = lineStart; q < lineEnd && !strut; ++q) {
                const bool text = items[q].type == Item::Text && !(items[q].space && q >= last);
                strut = text && items[q].box->parent == b;
                content = content || text || items[q].type == Item::Atomic;
                if (items[q].type == Item::Break)
                    lineBreak = &items[q];
            }
            if (!strut && lineBreak && !content && lineBreak->box && lineBreak->box->style) {
                // (An empty line is a line of the text around the break.)
                const Metrics m = metricsOf(ctx, *lineBreak->box->style);
                ascent = m.ascent + m.over;
                descent = m.descent + m.under;
            } else if (!strut) {
                // (No baseline of the block on this line: the line is as tall as its boxes, wherever they sit.)
                ascent = descent = -1e9f;
            }
        }
        bool lineHasContent = hasContent || forced;
        std::vector<std::pair<LayoutBox*, float>> shifts;  // inline box -> its baseline shift
        std::vector<std::pair<bool, float>> edgeAligned;  // atomic boxes with vertical-align: top (true) or bottom: their heights
        auto shiftOf = [&](LayoutBox* box) {
            float s = 0;
            for (LayoutBox* p = box; p && p != b; p = p->parent) {
                if (p->kind != BoxKind::Inline && p != box)
                    continue;
                if (p->kind == BoxKind::Inline || p == box) {
                    if (p->style && p->parent && p->parent->style && !p->anonymous && p->kind != BoxKind::Text)
                        s += baselineShift(ctx, *p->style, *p->parent->style);
                }
            }
            return s;
        };
        for (Placed& p : placed) {
            const Item& it = items[p.item];
            if (it.type == Item::Text) {
                p.shift = shiftOf(it.box->parent);
                const Metrics m = metricsOf(ctx, *it.box->style);
                ascent = std::max(ascent, m.ascent + m.over - p.shift);
                descent = std::max(descent, m.descent + m.under + p.shift);
            } else if (it.type == Item::Start) {
                p.shift = shiftOf(it.box);
                const Metrics m = metricsOf(ctx, *it.box->style);
                const bool edges = it.box->padding[0] + it.box->border[0] + it.box->padding[2] + it.box->border[2] > 0 || it.width > 0;
                if (edges)
                    lineHasContent = true;
                if (quirk && it.box->padding[3] + it.box->border[3] + it.box->padding[1] + it.box->border[1] == 0)
                    continue;
                ascent = std::max(ascent, m.ascent + m.over - p.shift);
                descent = std::max(descent, m.descent + m.under + p.shift);
            } else if (it.type == Item::Atomic) {
                LayoutBox* a = it.box;
                p.shift = shiftOf(a->parent) + (a->style ? baselineShift(ctx, *a->style, *a->parent->style) : 0);
                const float mh = a->h + a->margin[0] + a->margin[2];
                float above;
                if (a->style->verticalAlign == VerticalAlign::Middle) {
                    platform::Font* pf = fontFor(*a->parent->style, ctx.platform);
                    const float xh = pf ? pf->metrics.xHeight : a->parent->style->fontSize * 0.5f;
                    above = mh / 2 + xh / 2;
                } else if (a->control == Control::Select && a->style->listRows) {
                    above = a->margin[0] + a->h - 7;  // (as Safari: the baseline of a list box is 7 px above its bottom)
                } else if (a->lastBaseline >= 0 && a->kind != BoxKind::Replaced && !(a->scrolls() && a->kind == BoxKind::Block)) {
                    // (An inline-block that clips or scrolls has its baseline at its bottom; a flex or grid box not.)
                    above = a->margin[0] + a->lastBaseline;
                } else if (a->control == Control::Checkbox || a->control == Control::Radio) {
                    above = a->margin[0] + a->h - 2;  // (as Safari: the baseline is 2 px above the bottom of the box)
                } else {
                    above = mh;
                }
                p.extra = above;  // kept here until the line's baseline is known
                if (a->style->verticalAlign == VerticalAlign::Top || a->style->verticalAlign == VerticalAlign::Bottom) {
                    edgeAligned.emplace_back(a->style->verticalAlign == VerticalAlign::Top, mh);
                } else {
                    ascent = std::max(ascent, above - p.shift);
                    descent = std::max(descent, mh - above + p.shift);
                }
            }
        }
        if (ascent < -1e8f)
            ascent = descent = 0;
        // A box at the top or the bottom of the line has no place on the baseline: the line is as tall as it needs,
        // with the added room under a box at the top and over a box at the bottom (in the order of the boxes, as Safari).
        for (const auto& [top, height] : edgeAligned) {
            if (top)
                descent = std::max(descent, height - ascent);
            else
                ascent = std::max(ascent, height - descent);
        }
        if (!lineHasContent) {
            // Only floats, positioned boxes and empty inline boxes: no line.
            for (Placed& p : placed) {
                const Item& it = items[p.item];
                if (it.type == Item::OutOfFlow) {
                    it.box->staticX = originX + lineLeft + indent;
                    it.box->staticY = originY + y;
                    // The static position is in the frame of the box's parent, which is an inline box or b.
                    addPositioned(ctx, it.box);
                }
            }
            i = lineEnd;
            continue;
        }
        if (firstLine && (trim & 1))
            y += trimOver - ascent;
        const float baseline = y + ascent;
        const float lineHeight = ascent + descent;

        // Fragments and positions.
        const float left = originX + lineLeft + indent + offset;
        std::vector<std::pair<LayoutBox*, float>> starts;
        for (LayoutBox* o : open)
            starts.emplace_back(o, left);
        // (The fragments of the line, in order, for an ellipsis at its end.)
        std::vector<std::pair<LayoutBox*, std::uint32_t>> lineFragments;
        auto emit = [&](LayoutBox* box, const Fragment& f) {
            addFragment(ctx, box, f);
            lineFragments.emplace_back(box, box->fragmentCount - 1);
        };
        // Merge runs of text items of one box into one fragment (not when justified).
        LayoutBox* runBox = nullptr;
        float runX = 0, runW = 0, runShift = 0;
        std::uint32_t runStart = 0, runEnd = 0;
        auto flushRun = [&]() {
            if (!runBox)
                return;
            const Metrics m = metricsOf(ctx, *runBox->style);
            Fragment f{};
            f.x = runX;
            f.w = runW;
            f.baseline = originY + baseline + runShift;
            f.y = f.baseline - m.ascent;
            f.h = m.ascent + m.descent;
            f.start = runStart;
            f.length = runEnd - runStart;
            emit(runBox, f);
            runBox = nullptr;
        };
        bool seenContent = false;  // text or an atomic box is before this place on the line
        for (std::size_t pi = 0; pi < placed.size(); ++pi) {
            const Placed& p = placed[pi];
            const Item& it = items[p.item];
            const float ix = left + p.x;
            switch (it.type) {
            case Item::Text: {
                seenContent = seenContent || !it.space;
                if (p.item >= last && it.space) {
                    // A hanging space: part of the run but no width.
                    if (runBox == it.box && runEnd == it.start)
                        runEnd = it.start + it.length;
                    break;
                }
                if (runBox == it.box && runEnd == it.start && runShift == p.shift && cs.textAlign != TextAlign::Justify) {
                    runEnd = it.start + it.length;
                    runW = ix + it.width + p.extra - runX;
                } else {
                    flushRun();
                    runBox = it.box;
                    runX = ix;
                    runW = it.width + p.extra;
                    runShift = p.shift;
                    runStart = it.start;
                    runEnd = it.start + it.length;
                }
                break;
            }
            case Item::Start:
                flushRun();
                starts.emplace_back(it.box, ix + it.box->margin[3]);
                break;
            case Item::End: {
                flushRun();
                LayoutBox* ib = it.box;
                float sx = left;
                bool first = false;
                for (auto s = starts.begin(); s != starts.end(); ++s) {
                    if (s->first == ib) {
                        sx = s->second;
                        first = std::find(open.begin(), open.end(), ib) == open.end();
                        starts.erase(s);
                        break;
                    }
                }
                const Metrics m = metricsOf(ctx, *ib->style);
                Fragment f{};
                f.x = sx;
                f.w = std::max(0.f, ix + it.width - ib->margin[1] - sx);
                f.baseline = originY + baseline + shiftOf(ib);
                f.y = f.baseline - m.ascent - ib->padding[0] - ib->border[0];
                f.h = m.ascent + m.descent + ib->padding[0] + ib->border[0] + ib->padding[2] + ib->border[2];
                f.first = first;
                f.last = true;
                emit(ib, f);
                open.erase(std::remove(open.begin(), open.end(), ib), open.end());
                break;
            }
            case Item::Atomic: {
                flushRun();
                seenContent = true;
                LayoutBox* a = it.box;
                // Into the frame of the atomic box's parent: inline boxes share b's frame.
                a->x = ix + a->margin[3];
                a->y = originY + baseline + p.shift - p.extra + a->margin[0];
                if (a->style->verticalAlign == VerticalAlign::Top)
                    a->y = originY + y + a->margin[0];
                else if (a->style->verticalAlign == VerticalAlign::Bottom)
                    a->y = originY + y + lineHeight - a->h - a->margin[2];
                break;
            }
            case Item::OutOfFlow: {
                flushRun();
                // A box that was block-level before it was positioned would start a new block: at the left edge,
                // below the line when the line has content before the box.
                const Display d = it.box->style->originalDisplay;
                const bool inlineLevel = d == Display::Inline || d == Display::InlineBlock || d == Display::InlineFlex ||
                                         d == Display::InlineGrid || d == Display::InlineTable;
                it.box->staticX = inlineLevel ? ix : originX;
                it.box->staticY = originY + y + (inlineLevel || !seenContent ? 0 : lineHeight);
                addPositioned(ctx, it.box);
                break;
            }
            default:
                break;
            }
        }
        flushRun();
        if (lineEnd > 0 && items[lineEnd - 1].type == Item::Break && items[lineEnd - 1].box->kind == BoxKind::LineBreak) {
            // The <br> that ends the line: a box of no width at the end of the content, as tall as its font.
            LayoutBox* br = items[lineEnd - 1].box;
            const Metrics m = metricsOf(ctx, *br->style);
            br->x = left + used;
            br->y = originY + baseline - m.ascent;
            br->w = 0;
            br->h = m.ascent + m.descent;
        }
        // Inline boxes still open at the end of the line: a fragment to the line's end, continued on the next line.
        for (auto& s : starts) {
            LayoutBox* ib = s.first;
            const Metrics m = metricsOf(ctx, *ib->style);
            Fragment f{};
            f.x = s.second;
            f.w = std::max(0.f, left + used - s.second);
            f.baseline = originY + baseline + shiftOf(ib);
            f.y = f.baseline - m.ascent - ib->padding[0] - ib->border[0];
            f.h = m.ascent + m.descent + ib->padding[0] + ib->border[0] + ib->padding[2] + ib->border[2];
            f.first = std::find(open.begin(), open.end(), ib) == open.end();
            f.last = false;
            emit(ib, f);
            if (std::find(open.begin(), open.end(), ib) == open.end())
                open.push_back(ib);
        }
        // An ellipsis at the end of the line: the text does not fit a box with text-overflow: ellipsis, or the line
        // is the last that -webkit-line-clamp lets through and content follows it.
        bool clamped = false;
        if (ctx.clampLines > 0 && --ctx.clampLines == 0) {
            std::size_t rest = lineEnd;
            while (rest < items.size() && (items[rest].type == Item::Break || (items[rest].type == Item::Text && items[rest].space)))
                ++rest;
            clamped = rest < items.size();
        }
        const float limit = originX + lineRight;
        if (!cs.rtl && (clamped || (cs.textOverflow == TextOverflow::Ellipsis && cs.overflowX != Overflow::Visible && left + used > limit + 0.5f))) {
            static const char kEllipsis[] = "\xE2\x80\xA6";
            // The text fragment that gets the ellipsis: the first that crosses the limit, else (a clamp) the last.
            std::size_t target = lineFragments.size();
            for (std::size_t k = 0; k < lineFragments.size(); ++k) {
                const auto& [box, index] = lineFragments[k];
                if (box->kind != BoxKind::Text)
                    continue;
                if (target == lineFragments.size() || clamped)
                    target = k;
                if (box->fragments[index].x + box->fragments[index].w > limit + 0.5f) {
                    target = k;
                    break;
                }
            }
            if (target < lineFragments.size() &&
                (clamped || lineFragments[target].first->fragments[lineFragments[target].second].x +
                                    lineFragments[target].first->fragments[lineFragments[target].second].w > limit + 0.5f)) {
                LayoutBox* box = lineFragments[target].first;
                Fragment& f = box->fragments[lineFragments[target].second];
                platform::Font* font = fontFor(*box->style, ctx.platform);
                const float ellipsisWidth = font ? measureText(*font, kEllipsis, *box->style) : 0;
                // The longest start of the text that fits with the ellipsis (cut between characters, no space at its end).
                const float fullEnd = f.x + f.w;
                std::uint32_t length = f.length;
                float width = f.w;
                while (length > 0 && f.x + width + ellipsisWidth > limit + 0.5f) {
                    --length;
                    while (length > 0 && (static_cast<unsigned char>(box->text[f.start + length]) & 0xC0) == 0x80)
                        --length;
                    width = font ? measureText(*font, std::string_view(box->text + f.start, length), *box->style) : 0;
                }
                while (length > 0 && box->text[f.start + length - 1] == ' ') {
                    --length;
                    width = font ? measureText(*font, std::string_view(box->text + f.start, length), *box->style) : 0;
                }
                f.length = length;
                f.w = width + ellipsisWidth;
                f.ellipsis = true;
                const float end = f.x + f.w;
                // What follows the ellipsis does not show; an inline box ends with it.
                for (std::size_t k = 0; k < lineFragments.size(); ++k) {
                    Fragment& other = lineFragments[k].first->fragments[lineFragments[k].second];
                    if (lineFragments[k].first->kind != BoxKind::Text) {
                        if (other.x + other.w > end)
                            other.w = std::max(0.f, end - other.x);
                    } else if (k > target) {
                        other.length = 0;
                        if (clamped)
                            other.w = 0;
                    }
                }
                // Text that text-overflow cuts still counts for the scroll width: an empty fragment at its end.
                if (!clamped) {
                    Fragment tail = f;
                    tail.x = fullEnd;
                    tail.w = 0;
                    tail.length = 0;
                    tail.ellipsis = false;
                    addFragment(ctx, box, tail);
                }
            }
        }
        if (ctx.clampLines == 0)
            lineEnd = items.size();
        lines.push_back(LineBox{originY + y, lineHeight, originY + baseline, lineLeft, lineRight - lineLeft});
        y += lineHeight;
        if (breakClear != Clear::None)
            y = std::max(y, floats.clearance(breakClear) - inner.bfcY);
        i = lineEnd;
        firstLine = false;
    }

    if (!lines.empty()) {
        b->lines = ctx.arena.allocateArray<LineBox>(lines.size());
        std::copy(lines.begin(), lines.end(), b->lines);
        b->lineCount = std::uint32_t(lines.size());
        b->baseline = lines.front().baseline;
        b->lastBaseline = lines.back().baseline;
        if (trim & 2)
            y = lines.back().baseline - originY + (cs.textBoxEdgeUnder ? 0 : strut.descent);
    }
    contentHeight = y;
}

void inlineIntrinsicWidths(LayoutContext& ctx, LayoutBox* b, float& minContent, float& maxContent)
{
    std::vector<Item> items;
    ItemBuilder builder(ctx, items, 0, false);
    builder.walk(b);
    minContent = maxContent = 0;
    float line = 0, run = 0;
    // A collapsible space at the start of a line (after floats too) and the one at its end do not count.
    bool content = false;
    float trailing = 0;
    std::size_t atomic = 0;
    const float indent = b->style->textIndent.isFixed() ? b->style->textIndent.px : 0;
    line = indent;
    run = indent;
    for (std::size_t k = 0; k < items.size(); ++k) {
        const Item& it = items[k];
        switch (it.type) {
        case Item::Break:
            maxContent = std::max(maxContent, line - trailing);
            minContent = std::max(minContent, run - trailing);
            line = run = trailing = 0;
            content = false;
            continue;
        case Item::Float: {
            intrinsicWidths(ctx, it.box);
            resolveBoxModel(ctx, it.box, 0);
            const float mw = it.box->margin[1] + it.box->margin[3];
            minContent = std::max(minContent, it.box->minContent + mw);
            line += it.box->maxContent + mw;
            continue;
        }
        case Item::OutOfFlow:
            continue;
        case Item::Atomic: {
            const float mn = atomic < builder.minWidths_.size() ? builder.minWidths_[atomic] : it.width;
            ++atomic;
            content = true;
            trailing = 0;
            line += it.width;
            minContent = std::max(minContent, run);
            run = 0;
            minContent = std::max(minContent, mn);
            continue;
        }
        default:
            break;
        }
        const bool space = it.type == Item::Text && it.space;
        if (space && !content)
            continue;
        if (space)
            trailing = it.width;
        else if (it.width > 0)
            trailing = 0;
        content = content || it.type == Item::Text || it.width > 0;
        line += it.width;
        if (it.type == Item::Text && it.space && it.breakAfter) {
            minContent = std::max(minContent, run);
            run = 0;
            continue;
        }
        run += it.width;
        if (it.breakAfter) {
            minContent = std::max(minContent, run);
            run = 0;
        }
    }
    maxContent = std::max(maxContent, line - trailing);
    // (A space that no line can end after, in white-space: nowrap, is in the run.)
    minContent = std::max(minContent, run - trailing);
    maxContent = std::max(maxContent, minContent);
}

}  // namespace webkit
