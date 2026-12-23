// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// From the styled DOM to boxes: one box per rendered element and text node, generated content, form controls as
// boxes with their text, list markers, and the anonymous boxes that the formatting rules need (inline runs among
// blocks, items of flex and grid containers, the missing parts of tables).

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>

#include "base/string.hpp"
#include "dom/document.hpp"
#include "dom/flat_tree.hpp"
#include "dom/rare.hpp"
#include "layout/layout.hpp"
#include "page/image_resource.hpp"
#include "style/resolver.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

namespace {

const char* copyText(LayoutContext& ctx, std::string_view s)
{
    char* p = ctx.arena.allocateArray<char>(s.size() + 1);
    if (!s.empty())
        std::memcpy(p, s.data(), s.size());
    p[s.size()] = 0;
    return p;
}

LayoutBox* newBox(LayoutContext& ctx, BoxKind kind, const ComputedStyle* style, Element* element)
{
    LayoutBox* b = ctx.arena.create<LayoutBox>();
    b->kind = kind;
    b->style = style;
    b->element = element;
    return b;
}

void appendUtf8Upper(std::string& out, std::string_view s, TextTransform t)
{
    bool wordStart = true;
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (t == TextTransform::Uppercase)
            c = toAsciiUpper(c);
        else if (t == TextTransform::Lowercase)
            c = toAsciiLower(c);
        else if (t == TextTransform::Capitalize && wordStart)
            c = toAsciiUpper(c);
        wordStart = c == ' ' || c == '\n' || c == '\t' || c == '-';
        out += c;
    }
}

/// The text of a text box after the white-space rules that need no context: runs of spaces collapse to one space
/// (normal, nowrap, pre-line); tabs and newlines become spaces (normal, nowrap); tabs expand (pre, pre-wrap).
/// `from`: the byte of `data` that each byte of the result comes from.
std::string processText(std::string_view data, const ComputedStyle& style, std::vector<std::uint32_t>* from = nullptr)
{
    std::string out;
    out.reserve(data.size());
    const bool collapse = !style.preservesSpaces();
    const bool keepNewlines = style.preservesNewlines();
    bool lastSpace = false;
    std::uint32_t column = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (from)
            from->resize(out.size(), std::uint32_t(i ? i - 1 : 0));  // (what the last character gave)
        char c = data[i];
        if (c == '\r')
            continue;
        if (c == '\n' && keepNewlines) {
            if (collapse) {
                while (!out.empty() && out.back() == ' ')
                    out.pop_back();
                if (from)
                    from->resize(out.size());
            }
            out += '\n';
            lastSpace = collapse;  // spaces after a newline go too
            column = 0;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f') {
            if (collapse) {
                if (!lastSpace)
                    out += ' ';
                lastSpace = true;
                continue;
            }
            if (c == '\t') {
                std::uint32_t tab = std::uint32_t(style.tabSize < 1 ? 1 : style.tabSize);
                do {
                    out += ' ';
                    ++column;
                } while (column % tab);
                continue;
            }
            out += ' ';
            ++column;
            continue;
        }
        lastSpace = false;
        out += c;
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++column;
    }
    if (from)
        from->resize(out.size(), std::uint32_t(data.empty() ? 0 : data.size() - 1));
    if (style.textTransform != TextTransform::None) {
        std::string t;
        appendUtf8Upper(t, out, style.textTransform);
        return t;
    }
    return out;
}

long integerOr(std::string_view text, long fallback)
{
    long v;
    return parseHtmlInteger(text, v) ? v : fallback;
}

bool isCollapsibleWhitespace(const LayoutBox* b)
{
    if (b->kind != BoxKind::Text || b->style->preservesSpaces() || b->placeholder)
        return false;
    for (std::uint32_t i = 0; i < b->textLength; ++i)
        if (b->text[i] != ' ' && !(b->text[i] == '\n' && !b->style->preservesNewlines()))
            return false;
    return true;
}

std::string_view inputType(const Element& e)
{
    std::string_view t = e.attribute(names::type);
    return t.empty() ? std::string_view("text") : t;
}

std::string controlValue(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->valueDirty)
        return r->value.str();
    if (e.hasTag(names::textarea))
        return e.textContent();
    return std::string(e.attribute(names::value));
}

// What a date or time field shows for `value` ("2026-03-09", "14:05", "2026-03-09T14:05"): the date and the time in
// the formats of the user's region (month/day/year and AM or PM in the United States). An empty field shows today and
// 12:30 as a placeholder. A value of another form: as it is.
static std::string dateTimeLabel(std::string_view type, const std::string& value, bool& placeholder, const platform::DateFormat& format)
{
    auto digits = [&](std::size_t at, std::size_t n) {
        if (at + n > value.size())
            return -1;
        int v = 0;
        for (std::size_t i = at; i < at + n; ++i) {
            if (value[i] < '0' || value[i] > '9')
                return -1;
            v = v * 10 + (value[i] - '0');
        }
        return v;
    };
    auto two = [](int v) { return std::string(1, char('0' + v / 10)) + char('0' + v % 10); };
    // The parts of the date in the order and with the separators of the format ("dd.MM.yyyy").
    auto dateText = [&](int y, int m, int d) {
        std::string out;
        for (std::size_t i = 0; i < format.date.size(); ++i) {
            const char ch = format.date[i];
            if (ch == 'd' || ch == 'M' || ch == 'y') {
                if (i == 0 || format.date[i - 1] != ch)
                    out += ch == 'd' ? two(d) : ch == 'M' ? two(m) : two(y / 100) + two(y % 100);
            } else if (ch != '\'') {
                out += ch;
            }
        }
        return out;
    };
    auto timeText = [&](int h, int m) {
        return format.hour12 ? two(h % 12 ? h % 12 : 12) + ":" + two(m) : two(h) + ":" + two(m);
    };
    // The time with the word for its half of the day ("02:05 PM"), when the format has 12 hours.
    auto withWord = [&](const std::string& time, bool am) {
        if (!format.hour12)
            return time;
        const std::string& word = am ? format.am : format.pm;
        return format.wordFirst ? word + format.wordSpace + time : time + format.wordSpace + word;
    };
    // The date at 0 and the time at `at`, or an empty string.
    auto date = [&]() {
        const int y = digits(0, 4), m = digits(5, 2), d = digits(8, 2);
        if (y < 0 || m < 1 || m > 12 || d < 1 || d > 31 || value[4] != '-' || value[7] != '-')
            return std::string();
        return dateText(y, m, d);
    };
    auto time = [&](std::size_t at) {
        const int h = digits(at, 2), m = digits(at + 3, 2);
        if (h < 0 || h > 23 || m < 0 || m > 59 || value[at + 2] != ':')
            return std::string();
        std::string out = timeText(h, m);
        if (const int s = digits(at + 6, 2); s >= 0 && s <= 59 && value[at + 5] == ':')
            out += ":" + two(s);
        return withWord(out, h < 12);
    };
    const bool hasDate = type != "time", hasTime = type != "date";
    if (value.empty()) {
        placeholder = true;
        std::string out;
        if (hasDate) {
            const std::time_t now = std::time(nullptr);
            const std::tm* t = std::localtime(&now);
            out = dateText(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
        }
        if (hasTime)
            out += std::string(hasDate ? (format.comma ? ", " : " ") : "") + withWord("12:30", false);
        return out;
    }
    const std::string d = hasDate ? date() : std::string();
    const std::string t = hasTime ? time(hasDate ? 11 : 0) : std::string();
    if ((hasDate && d.empty()) || (hasTime && t.empty()) || (hasDate && hasTime && value[10] != 'T'))
        return value;
    return hasDate && hasTime ? d + (format.comma ? ", " : " ") + t : d + t;
}

std::string ordinalText(int ordinal, ListStyleType type);

std::string markerText(const LayoutBox* li, const Element* e)
{
    const ComputedStyle& s = *li->style;
    if (s.listStyleType == ListStyleType::None)
        return std::string();
    if (s.listStyleType == ListStyleType::String)
        return s.listStyleString ? s.listStyleString : "";
    switch (s.listStyleType) {
    case ListStyleType::Disc: return "\xE2\x80\xA2";
    case ListStyleType::Circle: return "\xE2\x97\xA6";
    case ListStyleType::Square: return "\xE2\x96\xAA";
    case ListStyleType::DisclosureOpen: return "\xE2\x96\xBE";
    case ListStyleType::DisclosureClosed: return "\xE2\x96\xB8";
    default: break;
    }
    // The ordinal: from the list's start, counting the items before this one.
    int ordinal = 1;
    bool reversed = false;
    const Element* list = e ? e->parentElement() : nullptr;
    int count = 0;
    if (list && list->hasTag(names::ol)) {
        reversed = list->hasAttribute(names::reversed);
        if (list->hasAttribute(names::start))
            ordinal = int(integerOr(list->attribute(names::start), 1));
        else if (reversed) {
            for (Node* n = list->firstChild(); n; n = n->nextSibling())
                if (const Element* c = toElement(n); c && c->hasTag(names::li))
                    ++count;
            ordinal = count;
        }
    }
    if (e && list) {
        for (Node* n = list->firstChild(); n && n != e; n = n->nextSibling()) {
            if (const Element* c = toElement(n); c && c->hasTag(names::li)) {
                if (c->hasAttribute(names::value))
                    ordinal = int(integerOr(c->attribute(names::value), ordinal));
                ordinal += reversed ? -1 : 1;
            }
        }
        if (e->hasAttribute(names::value))
            ordinal = int(integerOr(e->attribute(names::value), ordinal));
    }
    return ordinalText(ordinal, s.listStyleType) + ".";
}

std::string ordinalText(int ordinal, ListStyleType type)
{
    std::string n;
    switch (type) {
    case ListStyleType::DecimalLeadingZero:
        n = (ordinal < 10 && ordinal >= 0 ? "0" : "") + std::to_string(ordinal);
        break;
    case ListStyleType::LowerAlpha:
    case ListStyleType::UpperAlpha: {
        int v = ordinal;
        while (v > 0) {
            --v;
            n.insert(n.begin(), char((type == ListStyleType::LowerAlpha ? 'a' : 'A') + v % 26));
            v /= 26;
        }
        break;
    }
    case ListStyleType::LowerRoman:
    case ListStyleType::UpperRoman: {
        static const std::pair<int, const char*> table[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"},
                                                            {90, "xc"},  {50, "l"},   {40, "xl"},  {10, "x"},   {9, "ix"},
                                                            {5, "v"},    {4, "iv"},   {1, "i"}};
        int v = ordinal;
        for (const auto& [value, text] : table)
            while (v >= value) {
                n += text;
                v -= value;
            }
        if (type == ListStyleType::UpperRoman)
            n = asciiUpper(n);
        break;
    }
    case ListStyleType::LowerGreek: {
        int v = ordinal - 1;
        if (v >= 0 && v < 24) {
            unsigned cp = 0x3B1 + unsigned(v) + (v >= 17 ? 1 : 0);
            appendUtf8(n, cp);
        } else {
            n = std::to_string(ordinal);
        }
        break;
    }
    default: n = std::to_string(ordinal); break;
    }
    // (A value that the system cannot write is a decimal number.)
    return n.empty() ? std::to_string(ordinal) : n;
}

/// The text of a counter value in a counter style of content: counter().
std::string counterText(int value, std::string_view style)
{
    static const std::pair<const char*, ListStyleType> styles[] = {
        {"decimal-leading-zero", ListStyleType::DecimalLeadingZero}, {"lower-alpha", ListStyleType::LowerAlpha},
        {"lower-latin", ListStyleType::LowerAlpha},                  {"upper-alpha", ListStyleType::UpperAlpha},
        {"upper-latin", ListStyleType::UpperAlpha},                  {"lower-roman", ListStyleType::LowerRoman},
        {"upper-roman", ListStyleType::UpperRoman},                  {"lower-greek", ListStyleType::LowerGreek}};
    if (style == "none")
        return std::string();
    if (style == "disc")
        return "\xE2\x80\xA2";
    if (style == "circle")
        return "\xE2\x97\xA6";
    if (style == "square")
        return "\xE2\x96\xAA";
    for (const auto& [name, type] : styles)
        if (style == name)
            return ordinalText(value, type);
    return std::to_string(value);
}

class Builder
{
public:
    explicit Builder(LayoutContext& ctx) : ctx_(ctx) {}

    LayoutBox* build(Document& doc)
    {
        Element* root = doc.documentElement();
        if (!root || !root->style || root->style->display == Display::None)
            return nullptr;
        LayoutBox* box = boxFor(*root);
        if (!box)
            return nullptr;
        children(*root, box);
        // The top layer: its boxes are the last children of the root, so that no box of the page clips or covers them.
        // (An element of the top layer can hold another one: the list grows here.)
        for (std::size_t i = 0; i < topLayer_.size(); ++i) {
            Element& e = *topLayer_[i];
            if (LayoutBox* b = boxFor(e)) {
                b->topLayer = true;
                e.box = b;
                box->append(b);
                children(e, b);
            }
        }
        fixup(box);
        return box;
    }

private:
    LayoutBox* boxFor(Element& e)
    {
        const ComputedStyle* s = e.style;
        LayoutBox* b = nullptr;
        if (Control c = controlOf(e); c != Control::None) {
            b = controlBox(e, c);
        } else if (isReplaced(e)) {
            b = newBox(ctx_, BoxKind::Replaced, s, &e);
            replaced(e, b);
        } else {
            switch (s->display) {
            case Display::Inline: b = newBox(ctx_, BoxKind::Inline, s, &e); break;
            case Display::LineBreak: b = newBox(ctx_, BoxKind::LineBreak, s, &e); break;
            case Display::Flex:
            case Display::InlineFlex: b = newBox(ctx_, BoxKind::Flex, s, &e); break;
            case Display::Grid:
            case Display::InlineGrid: b = newBox(ctx_, BoxKind::Grid, s, &e); break;
            case Display::Table:
            case Display::InlineTable: b = newBox(ctx_, BoxKind::Table, s, &e); break;
            case Display::TableRowGroup:
            case Display::TableHeaderGroup:
            case Display::TableFooterGroup: b = newBox(ctx_, BoxKind::TableRowGroup, s, &e); break;
            case Display::TableRow: b = newBox(ctx_, BoxKind::TableRow, s, &e); break;
            case Display::TableCell: b = newBox(ctx_, BoxKind::TableCell, s, &e); break;
            case Display::TableColumn:
            case Display::TableColumnGroup: b = newBox(ctx_, BoxKind::TableColumn, s, &e); break;
            case Display::WordBreakOpportunity: return nullptr;
            default: b = newBox(ctx_, BoxKind::Block, s, &e); break;
            }
        }
        const Display d = s->display;
        b->atomicInline = b->atomicInline || d == Display::InlineBlock || d == Display::InlineFlex ||
                          d == Display::InlineGrid || d == Display::InlineTable ||
                          ((b->kind == BoxKind::Replaced || b->control != Control::None) && d == Display::Inline);
        if (b->kind == BoxKind::TableCell) {
            b->colspan = std::uint16_t(std::clamp<long>(integerOr(e.attribute(names::colspan), 1), 1, 1000));
            b->rowspan = std::uint16_t(std::clamp<long>(integerOr(e.attribute(names::rowspan), 1), 0, 65534));
            if (b->rowspan == 0)
                b->rowspan = 1;
        }
        if (d == Display::ListItem) {
            std::string m = markerText(b, &e);
            if (s->listStyleImage) {
                // The image is not drawn; a disc stands in.
                m = "\xE2\x80\xA2";
            }
            if (!m.empty()) {
                if (s->listStyleInside) {
                    LayoutBox* t = newBox(ctx_, BoxKind::Text, s, nullptr);
                    t->anonymous = true;
                    m += ' ';
                    t->text = copyText(ctx_, m);
                    t->textLength = std::uint32_t(m.size());
                    b->append(t);
                } else {
                    b->marker = copyText(ctx_, m);
                    b->markerLength = std::uint32_t(m.size());
                    b->listMarkerOutside = true;
                }
            }
        }
        return b;
    }

    static bool isReplaced(const Element& e)
    {
        if (!e.isHtml())
            return e.ns() == Namespace::Svg && e.localName() == names::svg;
        return e.hasTag(names::img) || e.hasTag(names::video) || e.hasTag(names::canvas) || e.hasTag(names::iframe) ||
               e.hasTag(names::embed) || e.hasTag(names::object) || e.hasTag(names::audio) ||
               e.hasTag(names::progress) || e.hasTag(names::meter);
    }

    static Control controlOf(const Element& e)
    {
        if (!e.isHtml())
            return Control::None;
        if (e.hasTag(names::input)) {
            std::string type = asciiLower(inputType(e));
            if (type == "checkbox")
                return Control::Checkbox;
            if (type == "radio")
                return Control::Radio;
            if (type == "submit" || type == "button" || type == "reset" || type == "file")
                return Control::Button;
            if (type == "range")
                return Control::Range;
            if (type == "hidden" || type == "image" || type == "color")
                return Control::None;
            return Control::TextField;
        }
        if (e.hasTag(names::select))
            return Control::Select;
        if (e.hasTag(names::textarea))
            return Control::TextArea;
        if (e.hasTag(names::button))
            return Control::Button;
        return Control::None;
    }

    void replaced(Element& e, LayoutBox* b)
    {
        if (e.hasTag(names::img) || (e.hasTag(names::input))) {
            if (const ElementRare* r = e.rareIfExists(); r && r->image && r->image->image) {
                b->image = r->image->image.get();
                b->intrinsicWidth = float(b->image->width) / r->imageDensity;
                b->intrinsicHeight = float(b->image->height) / r->imageDensity;
                b->hasIntrinsicSize = true;
            }
            return;
        }
        if (e.hasTag(names::video)) {
            // The size of the video when it is known, else that of its poster. (The painter takes the frame or the poster.)
            const ElementRare* r = e.rareIfExists();
            if (r && r->image && r->image->image)
                b->image = r->image->image.get();
            if (r && r->videoWidth > 0) {
                b->intrinsicWidth = float(r->videoWidth);
                b->intrinsicHeight = float(r->videoHeight);
                b->hasIntrinsicSize = true;
                return;
            }
            if (b->image) {
                b->intrinsicWidth = float(b->image->width);
                b->intrinsicHeight = float(b->image->height);
                b->hasIntrinsicSize = true;
                return;
            }
        }
        float w = 300, h = 150;
        if (e.ns() == Namespace::Svg && e.localName() == names::svg) {
            // The viewBox gives the ratio when the size is not set.
            w = 300;
            h = 150;
            std::string_view vb = e.attribute(names::viewBox);
            float values[4];
            int count = 0;
            std::size_t k = 0;
            while (k < vb.size() && count < 4) {
                while (k < vb.size() && (vb[k] == ' ' || vb[k] == ','))
                    ++k;
                std::size_t start = k;
                while (k < vb.size() && vb[k] != ' ' && vb[k] != ',')
                    ++k;
                if (k > start)
                    {
                    double v = 0;
                    parseHtmlFloat(vb.substr(start, k - start), v);
                    values[count++] = float(v);
                }
            }
            if (count == 4 && values[2] > 0 && values[3] > 0) {
                w = values[2];
                h = values[3];
                b->ratioOnly = !e.hasAttribute(names::width) && !e.hasAttribute(names::height);
            }
        } else if (e.hasTag(names::progress) || e.hasTag(names::meter)) {
            w = 160;
            h = 16;
        } else if (e.hasTag(names::audio)) {
            w = 250;
            h = 31;
        } else if (e.hasTag(names::canvas)) {
            // The size of its bitmap.
            long cw = 300, ch = 150;
            if (!parseHtmlInteger(e.attribute(names::width), cw) || cw < 0)
                cw = 300;
            if (!parseHtmlInteger(e.attribute(names::height), ch) || ch < 0)
                ch = 150;
            w = float(cw);
            h = float(ch);
        }
        b->intrinsicWidth = w;
        b->intrinsicHeight = h;
        b->hasIntrinsicSize = true;
    }

    LayoutBox* controlBox(Element& e, Control c)
    {
        const ComputedStyle* s = e.style;
        LayoutBox* b;
        if (c == Control::Checkbox || c == Control::Radio || c == Control::Range) {
            b = newBox(ctx_, BoxKind::Replaced, s, &e);
            b->intrinsicWidth = c == Control::Range ? 129 : 13;
            b->intrinsicHeight = c == Control::Range ? 16 : 13;
            b->hasIntrinsicSize = true;
            b->control = c;
            return b;
        }
        // A <button> lays out its children as its display says (flex, grid), other controls as a block.
        const Display d = s->display;
        const bool button = c == Control::Button && e.hasTag(names::button);
        const BoxKind kind = !button                                             ? BoxKind::Block
                             : d == Display::Flex || d == Display::InlineFlex ? BoxKind::Flex
                             : d == Display::Grid || d == Display::InlineGrid ? BoxKind::Grid
                                                                              : BoxKind::Block;
        b = newBox(ctx_, kind, s, &e);
        b->control = c;
        b->bfcRoot = true;
        if (button)
            return b;  // its children are its content
        if (c == Control::Button && asciiLower(inputType(e)) == "file") {
            // A file field: a button, then the name of the chosen file, or the count of the files.
            const ElementRare* chosen = e.rareIfExists();
            const std::size_t count = chosen && chosen->files ? chosen->files->size() : 0;
            const std::string files = count == 0 ? "no file selected" : count == 1 ? chosen->files->front().name : std::to_string(count) + " files";
            b->control = Control::None;
            ComputedStyle* bs = anonymousStyle(ctx_, *s, Display::InlineBlock);
            bs->whiteSpace = WhiteSpace::Pre;
            const float pad[4] = {0, 6, 1, 6};
            for (int i = 0; i < 4; ++i) {
                bs->borderWidth[i] = 2;
                bs->borderStyle[i] = BorderStyle::Solid;
                bs->padding[i] = Length::fixed(pad[i]);
            }
            bs->margin[1] = Length::fixed(4);
            LayoutBox* inner = newBox(ctx_, BoxKind::Block, bs, nullptr);
            inner->anonymous = false;  // (a box with a style of its own, as the box of a pseudo-element)
            inner->control = Control::Button;
            inner->atomicInline = true;
            inner->bfcRoot = true;
            ComputedStyle* ts = anonymousStyle(ctx_, *bs, Display::Inline);
            for (LayoutBox* parent : {inner, b}) {
                const std::string_view label = parent != inner ? std::string_view(files) : e.hasAttribute(names::multiple) ? "Choose Files" : "Choose File";
                LayoutBox* t = newBox(ctx_, BoxKind::Text, ts, nullptr);
                t->anonymous = true;
                t->text = copyText(ctx_, label);
                t->textLength = std::uint32_t(label.size());
                parent->append(t);
                if (parent == inner)
                    b->append(inner);
            }
            return b;
        }
        std::string text;
        bool placeholder = false;
        if (c == Control::Button) {
            text = controlValue(e);
            if (text.empty() && !e.hasAttribute(names::value)) {
                std::string type = asciiLower(inputType(e));
                text = type == "reset" ? "Reset" : type == "submit" ? "Submit" : type == "file" ? "Choose File" : "";
            }
        } else if (c == Control::Select && s->listRows) {
            // A list box: a row for each option and for the label of each group.
            platform::Font* font = fontFor(*s, ctx_.platform);
            const float line = std::floor(font ? font->metrics.lineSpacing() : s->fontSize * 1.2f) + 1;
            const ElementRare* r = e.rareIfExists();
            const bool multiple = e.hasAttribute(names::multiple);
            int index = 0;
            for (Node* n = e.firstChild(); n; n = n->traverseNext(&e)) {
                const Element* o = toElement(n);
                const bool group = o && o->hasTag(names::optgroup);
                if (!o || (!group && !o->hasTag(names::option)))
                    continue;
                ComputedStyle* rs = anonymousStyle(ctx_, *s, Display::Block);
                rs->whiteSpace = WhiteSpace::Pre;
                rs->lineHeight = line;
                rs->lineHeightFactor = 0;
                rs->padding[1] = rs->padding[3] = Length::fixed(2);
                if (group) {
                    rs->fontWeight = 700;
                    rs->font = nullptr;  // (not the font of the list)
                } else if (multiple ? optionSelected(*o) : r && r->selectedIndex >= 0 ? r->selectedIndex == index : o->hasAttribute(names::selected))
                    rs->backgroundColor = Color::rgb(212, 212, 212);
                if (!group)
                    ++index;
                LayoutBox* row = newBox(ctx_, BoxKind::Block, rs, nullptr);
                row->anonymous = false;  // (a box with a style of its own)
                const std::string label = o->hasAttribute(names::label_attr) ? std::string(o->attribute(names::label_attr))
                                                                             : std::string(trimSpace(o->textContent()));
                LayoutBox* t = newBox(ctx_, BoxKind::Text, anonymousStyle(ctx_, *rs, Display::Inline), nullptr);
                t->anonymous = true;
                t->text = copyText(ctx_, label.empty() ? std::string("\xE2\x80\x8B") : label);
                t->textLength = std::uint32_t(label.empty() ? 3 : label.size());
                row->append(t);
                b->append(row);
            }
            return b;
        } else if (c == Control::Select) {
            // The label of the selected option (or the first one).
            const Element* chosen = nullptr;
            const Element* firstOption = nullptr;
            int index = 0;
            const ElementRare* r = e.rareIfExists();
            for (Node* n = e.firstChild(); n; n = n->traverseNext(&e)) {
                const Element* o = toElement(n);
                if (!o || !o->hasTag(names::option))
                    continue;
                if (!firstOption)
                    firstOption = o;
                if ((r && r->selectedIndex == index) || (!(r && r->selectedIndex >= 0) && o->hasAttribute(names::selected)))
                    chosen = o;
                ++index;
            }
            if (!chosen)
                chosen = firstOption;
            if (chosen)
                text = chosen->hasAttribute(names::label_attr) ? std::string(chosen->attribute(names::label_attr))
                                                                : std::string(trimSpace(chosen->textContent()));
        } else {
            text = controlValue(e);
            std::string type = asciiLower(inputType(e));
            if (type == "password") {
                std::string dots;
                std::size_t n = 0;
                for (std::size_t i = 0; i < text.size(); ++i)
                    if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80)
                        ++n;
                for (std::size_t i = 0; i < n; ++i)
                    dots += "\xE2\x80\xA2";
                text = dots;
            }
            if (text.empty() && e.hasAttribute(names::placeholder)) {
                text = std::string(e.attribute(names::placeholder));
                placeholder = true;
            }
            if (type == "date" || type == "time" || type == "datetime-local")
                text = dateTimeLabel(type, text, placeholder, ctx_.platform.dateFormat);
        }
        // (An empty field still has its line: a zero-width space holds it.)
        if (text.empty())
            text = "\xE2\x80\x8B";
        LayoutBox* t = newBox(ctx_, BoxKind::Text, s, nullptr);
        t->anonymous = true;
        t->placeholder = placeholder;
        if (c != Control::TextArea) {
            for (char& ch : text)
                if (ch == '\n' || ch == '\r' || ch == '\t')
                    ch = ' ';
        }
        // A field shows its value on one line, as written.
        ComputedStyle* ts = anonymousStyle(ctx_, *s, Display::Inline);
        ts->whiteSpace = c == Control::TextArea ? WhiteSpace::PreWrap : WhiteSpace::Pre;
        if (placeholder) {
            // The ::placeholder color, faded by its opacity.
            const ElementRare* r = e.rareIfExists();
            const ComputedStyle* ps = r ? r->placeholderStyle : nullptr;
            ts->color = ps ? ps->color : Color::rgb(117, 117, 117);
            if (ps)
                ts->color.a = std::uint8_t(std::lround(ts->color.a * std::clamp(ps->opacity, 0.f, 1.f)));
        }
        if (c == Control::TextField && e.hasTag(names::input)) {
            // The parts of a date or time field have 2px above and below.
            const std::string type = asciiLower(inputType(e));
            if (type == "date" || type == "time" || type == "datetime-local") {
                platform::Font* font = fontFor(*s, ctx_.platform);
                ts->lineHeight = std::floor(font ? font->metrics.lineSpacing() : s->fontSize * 1.2f) + 4;
                ts->lineHeightFactor = 0;
            }
        }
        t->style = ts;
        t->text = copyText(ctx_, text);
        t->textLength = std::uint32_t(text.size());
        b->append(t);
        return b;
    }

    void pseudo(Element& e, const ComputedStyle* ps, LayoutBox* parent)
    {
        if (!ps || !ps->content)
            return;
        LayoutBox* b;
        if (ps->display == Display::Inline) {
            b = newBox(ctx_, BoxKind::Inline, ps, nullptr);
        } else {
            b = newBox(ctx_, ps->display == Display::Flex ? BoxKind::Flex : BoxKind::Block, ps, nullptr);
            b->atomicInline = ps->display == Display::InlineBlock || ps->display == Display::InlineFlex;
        }
        b->anonymous = false;
        b->element = nullptr;
        count(*ps);
        std::string text = processText(std::strchr(ps->content, '\1') ? withCounters(ps->content) : std::string(ps->content), *ps);
        if (!text.empty()) {
            LayoutBox* t = newBox(ctx_, BoxKind::Text, ps, nullptr);
            t->anonymous = true;
            t->text = copyText(ctx_, text);
            t->textLength = std::uint32_t(text.size());
            b->append(t);
        }
        (void)e;
        parent->append(b);
    }

    // ---------------------------------------------------------------------------------------- counters ---

    /// counter-reset, counter-increment and counter-set of an element or a pseudo-element that the builder comes to.
    /// A counter lives from the element that makes it to the end of the parent of that element (CSS Lists 4.4).
    void count(const ComputedStyle& s)
    {
        if (!s.counterReset && !s.counterIncrement && !s.counterSet)
            return;
        const auto each = [&](const char* list, auto&& apply) {
            std::string_view rest = list ? list : "";
            while (!rest.empty()) {
                const std::string_view name = rest.substr(0, rest.find(' '));
                rest.remove_prefix(name.size() + 1);
                const std::size_t end = std::min(rest.find(' '), rest.size());
                apply(name, int(std::strtol(std::string(rest.substr(0, end)).c_str(), nullptr, 10)));
                rest.remove_prefix(std::min(end + 1, rest.size()));
            }
        };
        const auto innermost = [&](std::string_view name) -> Counter& {
            for (std::size_t i = counters_.size(); i-- > 0;)
                if (counters_[i].name == name)
                    return counters_[i];
            counters_.push_back({name, 0, depth_});
            return counters_.back();
        };
        each(s.counterReset, [&](std::string_view name, int value) {
            // (A counter of an earlier sibling with this name goes: this one takes its place.)
            for (std::size_t i = counters_.size(); i-- > 0 && counters_[i].depth == depth_;)
                if (counters_[i].name == name) {
                    counters_[i].value = value;
                    return;
                }
            counters_.push_back({name, value, depth_});
        });
        each(s.counterIncrement, [&](std::string_view name, int value) { innermost(name).value += value; });
        each(s.counterSet, [&](std::string_view name, int value) { innermost(name).value = value; });
    }

    /// The content of a pseudo-element with the values of its counters (see content() of the style resolver).
    std::string withCounters(std::string_view content) const
    {
        std::string out;
        for (std::size_t i = 0; i < content.size();) {
            const std::size_t end = std::min(content.find('\1', i + 1), content.size());
            if (content[i] != '\1') {
                out += content.substr(i, end - i);
                i = end;
                continue;
            }
            const std::string_view part = content.substr(i + 1, end - i - 1);
            const std::size_t a = part.find('\2'), b = part.find('\2', a + 1);
            const std::string_view name = part.substr(0, a);
            const std::string_view style = part.substr(a + 1, b == std::string_view::npos ? b : b - a - 1);
            if (b == std::string_view::npos) {
                // counter(): the innermost one; 0 when there is none.
                int value = 0;
                for (std::size_t k = counters_.size(); k-- > 0;)
                    if (counters_[k].name == name) {
                        value = counters_[k].value;
                        break;
                    }
                out += counterText(value, style);
            } else {
                // counters(): all of them, from the outermost one.
                bool any = false;
                for (const Counter& c : counters_)
                    if (c.name == name) {
                        out += (any ? std::string(part.substr(b + 1)) : std::string()) + counterText(c.value, style);
                        any = true;
                    }
                if (!any)
                    out += counterText(0, style);
            }
            i = end + 1;
        }
        return out;
    }

    void children(Element& e, LayoutBox* parent)
    {
        if (parent->kind == BoxKind::Replaced || (parent->control != Control::None && parent->control != Control::Button) ||
            (parent->control == Control::Button && !(parent->element && parent->element->hasTag(names::button))))
            return;
        // (The counters that the children make end with this element.)
        ++depth_;
        struct Leave {
            Builder& b;
            ~Leave()
            {
                --b.depth_;
                while (!b.counters_.empty() && b.counters_.back().depth > b.depth_)
                    b.counters_.pop_back();
            }
        } leave{*this};
        pseudo(e, e.beforeStyle, parent);
        if (e.isHtml() && e.hasTag(names::details) && !e.hasAttribute(names::open)) {
            // A closed <details> shows only its first <summary>: the rest is in a slot that is not rendered, whatever
            // display the author gives it.
            for (Node* c = e.firstChild(); c; c = c->nextSibling())
                if (Element* s = toElement(c); s && s->hasTag(names::summary)) {
                    child(*s, parent);
                    break;
                }
        } else if (!e.hasTag(names::template_)) {
            forEachFlatChild(e, [&](Node& n) { child(n, parent); });
        }
        pseudo(e, e.afterStyle, parent);
    }

    void child(Node& n, LayoutBox* parent)
    {
        if (n.nodeType() == NodeType::Text) {
            const ComputedStyle* s = parent->style;
            if (!s || s->visibility == Visibility::Collapse)
                return;
            std::string text = processText(static_cast<CharacterData&>(n).data(), *s);
            if (text.empty())
                return;
            LayoutBox* t = newBox(ctx_, BoxKind::Text, s, nullptr);
            t->node = &n;
            t->text = copyText(ctx_, text);
            t->textLength = std::uint32_t(text.size());
            parent->append(t);
            return;
        }
        Element* e = toElement(&n);
        if (!e || !e->style)
            return;
        const ComputedStyle* s = e->style;
        if (s->display == Display::None)
            return;
        count(*s);
        if (s->display == Display::Contents) {
            children(*e, parent);
            return;
        }
        // An open popover that is out of the flow (as the style of the browser makes it) is in the top layer, and so is
        // the full screen element.
        if ((((e->state() & StatePopoverOpen) && e->hasAttribute(names::popover)) || (e->state() & StateFullscreen)) && s->isOutOfFlow()) {
            topLayer_.push_back(e);
            return;
        }
        LayoutBox* b = boxFor(*e);
        if (!b)
            return;
        e->box = b;
        parent->append(b);
        children(*e, b);
    }

    // ----------------------------------------------------------------------------------------- fix-ups ---

    void fixup(LayoutBox* b)
    {
        for (LayoutBox* c = b->first; c; c = c->next)
            fixup(c);
        switch (b->kind) {
        case BoxKind::Inline:
            // A block inside an inline: the inline becomes a block (the standard splits it in two).
            for (LayoutBox* c = b->first; c; c = c->next) {
                if (!c->isInlineLevel() && c->inFlow() && c->kind != BoxKind::TableColumn) {
                    b->kind = BoxKind::Block;
                    break;
                }
            }
            if (b->kind == BoxKind::Block)
                blockContainer(b);
            break;
        case BoxKind::Block:
        case BoxKind::TableCell:
            blockContainer(b);
            break;
        case BoxKind::Flex:
        case BoxKind::Grid:
            itemsContainer(b);
            break;
        case BoxKind::Table:
            table(b);
            break;
        case BoxKind::TableRowGroup:
            rowGroup(b);
            break;
        case BoxKind::TableRow:
            row(b);
            break;
        default:
            break;
        }
    }

    // A box goes in the inline run when it is inline-level, or a float or positioned box among inline content.
    static bool runsInline(const LayoutBox* c) { return c->isInlineLevel() || !c->inFlow(); }

    void blockContainer(LayoutBox* b)
    {
        bool anyBlock = false, anyInline = false;
        for (LayoutBox* c = b->first; c; c = c->next) {
            if (c->kind == BoxKind::TableColumn)
                continue;
            if (c->isInlineLevel())
                anyInline = true;
            else if (c->inFlow())
                anyBlock = true;
        }
        if (!anyBlock) {
            b->childrenInline = anyInline || b->first;
            return;
        }
        // Wrap each run of inline-level boxes in an anonymous block; drop runs of white space only.
        LayoutBox* c = b->first;
        while (c) {
            if (!runsInline(c)) {
                c = c->next;
                continue;
            }
            LayoutBox* runStart = c;
            LayoutBox* runEnd = c;
            bool content = false;
            while (runEnd && runsInline(runEnd)) {
                if (!isCollapsibleWhitespace(runEnd))
                    content = true;
                runEnd = runEnd->next;
            }
            // [runStart, runEnd) is the run.
            if (!content) {
                // Only white space (floats and positioned boxes stay, as children of the block).
                for (LayoutBox* x = runStart; x != runEnd;) {
                    LayoutBox* next = x->next;
                    if (x->kind == BoxKind::Text)
                        unlink(x);
                    x = next;
                }
                c = runEnd;
                continue;
            }
            LayoutBox* anon = newBox(ctx_, BoxKind::Block, anonymousStyle(ctx_, *b->style, Display::Block), nullptr);
            anon->anonymous = true;
            anon->childrenInline = true;
            // Put it in place of the run.
            anon->parent = b;
            anon->prev = runStart->prev;
            anon->next = runEnd;
            if (runStart->prev)
                runStart->prev->next = anon;
            else
                b->first = anon;
            if (runEnd)
                runEnd->prev = anon;
            else
                b->last = anon;
            LayoutBox* x = runStart;
            while (x != runEnd) {
                LayoutBox* next = x->next;
                x->prev = x->next = nullptr;
                anon->append(x);
                x = next;
            }
            c = runEnd;
        }
    }

    void unlink(LayoutBox* x)
    {
        LayoutBox* p = x->parent;
        if (x->prev)
            x->prev->next = x->next;
        else
            p->first = x->next;
        if (x->next)
            x->next->prev = x->prev;
        else
            p->last = x->prev;
        x->parent = x->prev = x->next = nullptr;
    }

    // Items of flex and grid containers: each in-flow child is one; text becomes an anonymous block.
    void itemsContainer(LayoutBox* b)
    {
        LayoutBox* c = b->first;
        while (c) {
            LayoutBox* next = c->next;
            if (c->kind == BoxKind::Text || c->kind == BoxKind::Inline || c->kind == BoxKind::LineBreak) {
                // A run of inline content.
                LayoutBox* runEnd = c;
                bool content = false;
                while (runEnd && (runEnd->kind == BoxKind::Text || runEnd->kind == BoxKind::Inline ||
                                  runEnd->kind == BoxKind::LineBreak)) {
                    if (!isCollapsibleWhitespace(runEnd))
                        content = true;
                    runEnd = runEnd->next;
                }
                if (!content) {
                    for (LayoutBox* x = c; x != runEnd;) {
                        LayoutBox* n2 = x->next;
                        unlink(x);
                        x = n2;
                    }
                    c = runEnd;
                    continue;
                }
                LayoutBox* anon = newBox(ctx_, BoxKind::Block, anonymousStyle(ctx_, *b->style, Display::Block), nullptr);
                anon->anonymous = true;
                anon->childrenInline = true;
                insertBefore(b, anon, c);
                for (LayoutBox* x = c; x != runEnd;) {
                    LayoutBox* n2 = x->next;
                    unlink(x);
                    anon->append(x);
                    x = n2;
                }
                c = runEnd;
                continue;
            }
            // Items are blocks: an atomic inline is one item.
            c->atomicInline = false;
            c = next;
        }
    }

    void insertBefore(LayoutBox* parent, LayoutBox* box, LayoutBox* before)
    {
        box->parent = parent;
        box->next = before;
        box->prev = before ? before->prev : parent->last;
        if (box->prev)
            box->prev->next = box;
        else
            parent->first = box;
        if (before)
            before->prev = box;
        else
            parent->last = box;
    }

    // Wrap the children from `c` that `accept` rejects in a new box of `kind`.
    template <class Accept>
    void wrapRuns(LayoutBox* b, BoxKind kind, Display display, Accept accept)
    {
        LayoutBox* c = b->first;
        while (c) {
            if (accept(c) || c->kind == BoxKind::TableColumn) {
                c = c->next;
                continue;
            }
            if (!c->inFlow() && c->kind != BoxKind::Text) {
                c = c->next;
                continue;
            }
            LayoutBox* runEnd = c;
            bool content = false;
            while (runEnd && !accept(runEnd) && runEnd->kind != BoxKind::TableColumn) {
                if (!isCollapsibleWhitespace(runEnd))
                    content = true;
                runEnd = runEnd->next;
            }
            if (!content) {
                for (LayoutBox* x = c; x != runEnd;) {
                    LayoutBox* n2 = x->next;
                    unlink(x);
                    x = n2;
                }
                c = runEnd;
                continue;
            }
            LayoutBox* anon = newBox(ctx_, kind, anonymousStyle(ctx_, *b->style, display), nullptr);
            anon->anonymous = true;
            insertBefore(b, anon, c);
            for (LayoutBox* x = c; x != runEnd;) {
                LayoutBox* n2 = x->next;
                unlink(x);
                anon->append(x);
                x = n2;
            }
            fixup(anon);
            c = runEnd;
        }
    }

    void table(LayoutBox* b)
    {
        // Rows directly in the table get a row group; captions stay.
        wrapRuns(b, BoxKind::TableRowGroup, Display::TableRowGroup, [](const LayoutBox* c) {
            return c->kind == BoxKind::TableRowGroup ||
                   (c->style && c->style->display == Display::TableCaption && !c->anonymous);
        });
    }

    void rowGroup(LayoutBox* b)
    {
        wrapRuns(b, BoxKind::TableRow, Display::TableRow, [](const LayoutBox* c) { return c->kind == BoxKind::TableRow; });
    }

    void row(LayoutBox* b)
    {
        wrapRuns(b, BoxKind::TableCell, Display::TableCell, [](const LayoutBox* c) { return c->kind == BoxKind::TableCell; });
    }

    LayoutContext& ctx_;
    std::vector<Element*> topLayer_;
    struct Counter
    {
        std::string_view name;  // (in the text of the style)
        int value;
        int depth;  ///< of the element that made it
    };
    std::vector<Counter> counters_;
    int depth_ = 0;
};

}  // namespace

ComputedStyle* anonymousStyle(LayoutContext& ctx, const ComputedStyle& parent, Display display)
{
    ComputedStyle* s = ctx.arena.create<ComputedStyle>();
    inheritStyle(*s, parent);
    s->display = display;
    s->originalDisplay = display;
    return s;
}

#if WEBKIT_WITH_SELECTION
std::vector<std::uint32_t> textOffsets(std::string_view data, const ComputedStyle& style)
{
    std::vector<std::uint32_t> from;
    processText(data, style, &from);
    return from;
}
#endif

LayoutBox* buildBoxTree(LayoutContext& ctx, Document& doc)
{
    Builder builder(ctx);
    LayoutBox* root = builder.build(doc);
    if (root && doc.documentElement())
        doc.documentElement()->box = root;
    return root;
}

}  // namespace webkit
