// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "style/resolver.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "base/string.hpp"
#include "css/values.hpp"
#include "webkit/platform.hpp"
#include "dom/document.hpp"
#include "dom/flat_tree.hpp"
#include "dom/node.hpp"
#include "dom/rare.hpp"

namespace webkit {

using css::PropertyId;
using css::Token;
using css::TokenType;
using css::Unit;

const SvgStyle& SvgStyle::initial()
{
    static const SvgStyle s;
    return s;
}

namespace {

// ------------------------------------------------------------------------------------------------- helpers ---

const char* arenaString(mem::Arena& arena, std::string_view s)
{
    char* p = arena.allocateArray<char>(s.size() + 1);
    if (!s.empty())
        std::memcpy(p, s.data(), s.size());
    p[s.size()] = 0;
    return p;
}

css::LengthExpression* allocateExpression(void* context)
{
    return static_cast<mem::Arena*>(context)->create<css::LengthExpression>();
}

bool isWs(const Token& t) { return t.type == TokenType::Whitespace; }

/// The values of a range at the top level, white space skipped.
struct Part
{
    const Token* t;
    std::size_t n;
};

std::size_t splitValues(const Token* t, std::size_t n, Part* out, std::size_t max)
{
    std::size_t count = 0, k = 0;
    while (k < n) {
        if (isWs(t[k])) {
            ++k;
            continue;
        }
        std::size_t e = css::valueEnd(t, k, n);
        if (count < max)
            out[count] = Part{t + k, e - k};
        ++count;
        k = e;
    }
    return count;
}

/// The index of the keyword when the value is exactly one of them, else -1.
int keyword(const Token* t, std::size_t n, std::initializer_list<const char*> words)
{
    if (n != 1 || t->type != TokenType::Ident)
        return -1;
    int k = 0;
    for (const char* w : words) {
        if (equalsIgnoringCase(t->text, w))
            return k;
        ++k;
    }
    return -1;
}

bool isIdent(const Token& t, const char* word) { return t.type == TokenType::Ident && equalsIgnoringCase(t.text, word); }

/// The ids, classes, tags and attribute names (featureHash, in this order) that an element needs to match the compound.
/// (Those in the arguments of its pseudo-classes do not count.)
std::vector<std::uint32_t> needsOf(const css::Compound& c)
{
    std::vector<std::uint32_t> ids, classes, tags, attributes;
    for (const css::SimpleSelector& s : c.simples) {
        if (s.match == css::Match::Id)
            ids.push_back(css::featureHash('#', s.name.view()));
        else if (s.match == css::Match::Class)
            classes.push_back(css::featureHash('.', s.name.view()));
        else if (s.match == css::Match::Tag)
            tags.push_back(css::featureHash('t', s.name.view()));
        else if (s.match >= css::Match::AttrExists && s.match <= css::Match::AttrSubstring)
            attributes.push_back(css::featureHash('[', s.name.view()));
    }
    for (const auto* list : {&classes, &tags, &attributes})
        ids.insert(ids.end(), list->begin(), list->end());
    return ids;
}

/// The features of an element that needsOf() asks for.
void featuresOf(const Element& e, std::vector<std::uint32_t>& out)
{
    out.clear();
    out.push_back(css::featureHash('t', e.localName().view()));
    if (e.id())
        out.push_back(css::featureHash('#', e.id().view()));
    for (Atom c : e.classes())
        out.push_back(css::featureHash('.', c.view()));
    for (const Attribute& a : e.attributes())
        out.push_back(css::featureHash('[', a.name.view()));
}

bool contains(const std::vector<std::uint32_t>& list, std::uint32_t h) { return std::find(list.begin(), list.end(), h) != list.end(); }

bool meets(const std::vector<std::uint32_t>& features, const std::vector<std::uint32_t>& needs)
{
    return std::all_of(needs.begin(), needs.end(), [&](std::uint32_t h) { return contains(features, h); });
}

/// One argument of one :has(): which elements it can be for, and which changes can give it another result.
struct HasNote
{
    std::vector<std::uint32_t> element;  ///< what the element with the :has() needs
    std::vector<std::uint32_t> above;    ///< what its parent needs, or (not aboveIsParent) an element above it
    bool aboveIsParent = false;
    std::vector<std::uint32_t> subject;  ///< what the last element of the argument needs
    std::vector<std::uint32_t> tested;   ///< the ids, the classes and the attributes that the argument tests
    std::uint8_t reads = 0;              ///< StyleResolver::Structure: the argument reads the place of an element
    bool siblings = false;               ///< the argument starts with + or ~: the element is before the change
    bool state = false;                  ///< the argument reads a state that is not in the tree (:checked, :valid...)
    bool pointer = false;                ///< ... the pointer or the focus (:hover, :focus...)
    bool freshNever = false;             ///< the last element needs the pointer or the focus: no node has it when it comes
};

/// What a pseudo-class reads of the place of its element (StyleResolver::Structure).
std::uint8_t structureOf(css::Pseudo pseudo)
{
    switch (pseudo) {
    case css::Pseudo::Empty: return StyleResolver::ReadsEmpty;
    case css::Pseudo::FirstChild: return StyleResolver::ReadsFirst;
    case css::Pseudo::LastChild: return StyleResolver::ReadsLast;
    case css::Pseudo::OnlyChild: return StyleResolver::ReadsFirst | StyleResolver::ReadsLast;
    case css::Pseudo::NthChild:
    case css::Pseudo::NthOfType:
    case css::Pseudo::FirstOfType: return StyleResolver::ReadsNth;
    case css::Pseudo::NthLastChild:
    case css::Pseudo::NthLastOfType:
    case css::Pseudo::LastOfType: return StyleResolver::ReadsNthLast;
    case css::Pseudo::OnlyOfType: return StyleResolver::ReadsNth | StyleResolver::ReadsNthLast;
    default: return 0;
    }
}

bool readsPointer(css::Pseudo pseudo) { return pseudo >= css::Pseudo::Hover && pseudo <= css::Pseudo::FocusWithin; }

/// Notes what the argument of a :has() reads. `top`: the argument itself, not a selector in one of its pseudo-classes.
void noteHasArgument(const css::Selector& sel, bool top, HasNote& note)
{
    for (std::size_t i = 0; i < sel.compounds.size(); ++i) {
        const css::Compound& c = sel.compounds[i];
        // (:has(~ x) reads no place: an x that comes or goes is in the change.)
        if (c.combinator == css::Combinator::NextSibling)
            note.reads |= StyleResolver::ReadsNext;
        else if (c.combinator == css::Combinator::SubsequentSibling && !(top && i == 1))
            note.reads |= StyleResolver::ReadsLater;
        for (const css::SimpleSelector& s : c.simples) {
            if (s.match == css::Match::Id)
                note.tested.push_back(css::featureHash('#', s.name.view()));
            else if (s.match == css::Match::Class)
                note.tested.push_back(css::featureHash('.', s.name.view()));
            else if (s.match >= css::Match::AttrExists && s.match <= css::Match::AttrSubstring)
                note.tested.push_back(css::featureHash('[', s.name.view()));
            // (A :has() in the argument: any change can count.)
            const std::uint8_t reads = s.pseudo == css::Pseudo::Has ? 0xFF : structureOf(s.pseudo);
            note.reads |= reads;
            if (readsPointer(s.pseudo)) {
                note.pointer = true;
                note.freshNever = note.freshNever || (top && i + 1 == sel.compounds.size());
            } else if (s.match == css::Match::PseudoClass && !reads && s.pseudo != css::Pseudo::Scope && s.pseudo != css::Pseudo::Not &&
                       s.pseudo != css::Pseudo::Is && s.pseudo != css::Pseudo::Where) {
                note.state = true;
            }
            if (s.list)
                for (const css::Selector& inner : *s.list)
                    noteHasArgument(inner, false, note);
        }
    }
    if (top) {
        note.siblings = sel.compounds.size() > 1 && (sel.compounds[1].combinator == css::Combinator::NextSibling ||
                                                     sel.compounds[1].combinator == css::Combinator::SubsequentSibling);
        note.subject = needsOf(sel.compounds.back());
    }
}

/// Adds a note for each argument of each :has() in the selector, or in the arguments of its pseudo-classes. `outer`: what
/// is known of the element that the last compound matches (the compound that holds the selector as an argument).
void noteHas(const css::Selector& sel, const HasNote& outer, std::vector<HasNote>& notes)
{
    for (std::size_t i = 0; i < sel.compounds.size(); ++i) {
        const css::Compound& c = sel.compounds[i];
        if (std::none_of(c.simples.begin(), c.simples.end(), [](const css::SimpleSelector& s) { return bool(s.list); }))
            continue;
        const bool last = i + 1 == sel.compounds.size();
        HasNote note;
        note.element = needsOf(c);
        if (last)
            note.element.insert(note.element.end(), outer.element.begin(), outer.element.end());
        if (c.combinator == css::Combinator::Child || c.combinator == css::Combinator::Descendant) {
            note.above = needsOf(sel.compounds[i - 1]);
            note.aboveIsParent = c.combinator == css::Combinator::Child;
        } else if (last && i == 0) {
            note.above = outer.above;
            note.aboveIsParent = outer.aboveIsParent;
        }
        for (const css::SimpleSelector& s : c.simples) {
            if (!s.list)
                continue;
            for (const css::Selector& inner : *s.list) {
                if (s.pseudo != css::Pseudo::Has) {
                    noteHas(inner, note, notes);
                } else if (!inner.compounds.empty()) {
                    notes.push_back(note);
                    noteHasArgument(inner, true, notes.back());
                }
            }
        }
    }
}

/// What the selectors read of the tree around an element (noteStructure).
struct StructureNotes
{
    std::uint8_t reads = 0;            ///< StyleResolver::Structure, of all compounds
    std::uint8_t unkeyed = 0;          ///< of the compounds that need no tag, class or id
    /// A tag, a class or an id (featureHash) of each other compound that reads some, with what it reads.
    std::unordered_map<std::uint32_t, std::uint8_t> keys;
    std::uint8_t chain = 0;            ///< what the compounds read that have a + or a ~ after them: the result goes on to later siblings
};

/// Notes what the selector reads of the place of an element among its siblings and of the children of an element.
/// `outerKey`: the key of the compound that holds the selector as an argument (its last compound matches the same
/// element). Returns what the selector reads.
std::uint8_t noteStructure(const css::Selector& sel, StructureNotes& notes, std::uint32_t outerKey = 0)
{
    std::uint8_t before = 0;  // (what the compounds to the left read, with their arguments)
    for (const css::Compound& c : sel.compounds) {
        std::uint8_t reads = 0;
        if (c.combinator == css::Combinator::NextSibling || c.combinator == css::Combinator::SubsequentSibling) {
            reads |= c.combinator == css::Combinator::NextSibling ? StyleResolver::ReadsNext : StyleResolver::ReadsLater;
            notes.chain |= before;
        }
        std::uint32_t key = 0;
        const css::SimpleSelector* best = nullptr;  // (an id, else a class, else a tag)
        for (const css::SimpleSelector& s : c.simples)
            if ((s.match == css::Match::Tag && !best) || (s.match == css::Match::Class && (!best || best->match != css::Match::Id)) ||
                s.match == css::Match::Id)
                best = &s;
        for (const css::SimpleSelector& s : c.simples)
            reads |= structureOf(s.pseudo);
        const bool lists = std::any_of(c.simples.begin(), c.simples.end(), [](const css::SimpleSelector& s) { return bool(s.list); });
        if (best && (reads || lists))
            key = css::featureHash(best->match == css::Match::Tag ? 't' : best->match == css::Match::Class ? '.' : '#', best->name.view());
        if (!best && &c == &sel.compounds.back())
            key = outerKey;
        for (const css::SimpleSelector& s : c.simples) {
            if (s.list)
                for (const css::Selector& arg : *s.list) {
                    const std::uint8_t inner = noteStructure(arg, notes, s.pseudo == css::Pseudo::Has ? 0 : key);
                    // (What a :has() reads is not a matter of the place of its element.)
                    if (s.pseudo != css::Pseudo::Has)
                        before |= inner;
                }
        }
        before |= reads;
        notes.reads |= reads;
        if (reads && key) {
            notes.keys[key] |= reads;
        } else {
            notes.unkeyed |= reads;
        }
    }
    return before;
}

/// Adds the attributes that the selector (or one in its arguments) tests to `names` (featureHash).
void noteAttributes(const css::Selector& sel, std::unordered_set<std::uint32_t>& names)
{
    for (const css::Compound& c : sel.compounds)
        for (const css::SimpleSelector& s : c.simples) {
            if (s.match >= css::Match::AttrExists && s.match <= css::Match::AttrSubstring)
                names.insert(css::featureHash('[', s.name.view()));
            if (s.list)
                for (const css::Selector& inner : *s.list)
                    noteAttributes(inner, names);
        }
}

bool isCssWide(const Token* t, std::size_t n)
{
    return keyword(t, n, {"inherit", "initial", "unset", "revert", "revert-layer"}) >= 0;
}

// ------------------------------------------------------------------------------------------- computing ---

/// For the ch and ex units: the font of the style in work, looked up when the first such unit comes.
struct FontUnits
{
    platform::FontBackend* fonts;
    const ComputedStyle* s;
    platform::Font* font = nullptr;
    float ch = -1;

    static float get(void* data, bool ex)
    {
        FontUnits& u = *static_cast<FontUnits*>(data);
        if (!u.font) {
            platform::FontDescription d;
            d.family = u.s->fontFamily ? u.s->fontFamily : "serif";
            d.size = u.s->fontSize;
            d.weight = u.s->fontWeight;
            d.italic = u.s->italic;
            d.features = u.s->fontFeatureText();
            u.font = u.fonts->font(d);
        }
        if (!u.font)
            return u.s->fontSize * 0.5f;
        if (ex)
            return u.font->metrics.xHeight;
        if (u.ch < 0)
            u.ch = u.font->measure("0");
        return u.ch;
    }
};

struct Ctx
{
    ComputedStyle& s;
    const ComputedStyle& parent;
    mem::Arena& arena;
    const Url* base;
    css::LengthContext lc;
    const Element* element;
    bool decorationColorSet = false;
};

bool length(Ctx& c, const Token* t, std::size_t n, Length& out, bool allowNegative = true)
{
    if (!css::parseLength(t, n, c.lc, out, false, allocateExpression, &c.arena))
        return false;
    if (!allowNegative && ((out.kind == Length::Fixed && out.px < 0) || (out.kind == Length::Percent && out.percent < 0)))
        return false;
    return true;
}

bool sizeLength(Ctx& c, const Token* t, std::size_t n, Length& out, bool noneAllowed)
{
    switch (keyword(t, n, {"auto", "none", "min-content", "max-content", "fit-content", "-webkit-fill-available", "stretch",
                           "-webkit-min-content", "-webkit-max-content", "-webkit-fit-content", "-moz-available"})) {
    case 0: out = Length(); return true;
    case 1:
        if (!noneAllowed)
            return false;
        out = Length{Length::None};
        return true;
    case 2:
    case 7: out = Length{Length::MinContent}; return true;
    case 3:
    case 8: out = Length{Length::MaxContent}; return true;
    case 4:
    case 9: out = Length{Length::FitContent}; return true;
    case 5:
    case 6:
    case 10: out = Length(); return true;
    default: break;
    }
    if (n >= 1 && t->type == TokenType::Function && equalsIgnoringCase(t->text, "fit-content")) {
        out = Length{Length::FitContent};
        return true;
    }
    return length(c, t, n, out, false);
}

bool color(Ctx& c, const Token* t, std::size_t n, Color& out, bool* current = nullptr)
{
    bool cur = false;
    if (!css::parseColor(t, n, out, &cur, c.s.dark))
        return false;
    if (cur)
        out = c.s.color;
    if (current)
        *current = cur;
    return true;
}

bool borderWidth(Ctx& c, const Token* t, std::size_t n, float& out)
{
    switch (keyword(t, n, {"thin", "medium", "thick"})) {
    case 0: out = 1; return true;
    case 1: out = 3; return true;
    case 2: out = 5; return true;
    default: break;
    }
    Length l;
    if (!length(c, t, n, l, false) || l.kind != Length::Fixed)
        return false;
    // Widths between 0 and 1 device pixel round up to 1.
    out = l.px > 0 && l.px < 1 ? 1 : std::floor(l.px);
    return true;
}

bool borderStyle(const Token* t, std::size_t n, BorderStyle& out, bool allowAuto = false)
{
    int k = keyword(t, n, {"none", "hidden", "dotted", "dashed", "solid", "double", "groove", "ridge", "inset", "outset", "auto"});
    if (k < 0 || (k == 10 && !allowAuto))
        return false;
    out = BorderStyle(k);
    return true;
}

bool align(const Token* t, std::size_t n, Align& out)
{
    // "safe center", "first baseline": the last word decides.
    Part parts[3];
    std::size_t count = splitValues(t, n, parts, 3);
    if (count == 0 || count > 2)
        return false;
    const Part& p = parts[count - 1];
    int k = keyword(p.t, p.n, {"auto", "normal", "stretch", "start", "end", "center", "baseline", "space-between", "space-around",
                               "space-evenly", "left", "right", "flex-start", "flex-end", "self-start", "self-end", "legacy"});
    if (k < 0)
        return false;
    static const Align map[] = {Align::Auto, Align::Normal, Align::Stretch, Align::Start, Align::End, Align::Center,
                                Align::Baseline, Align::SpaceBetween, Align::SpaceAround, Align::SpaceEvenly, Align::Left,
                                Align::Right, Align::Start, Align::End, Align::Start, Align::End, Align::Normal};
    out = map[k];
    if (out == Align::Baseline && count == 2 && keyword(parts[0].t, parts[0].n, {"last"}) == 0)
        out = Align::LastBaseline;
    return true;
}

bool integer(const Token* t, std::size_t n, int& out)
{
    double v;
    if (!css::parseNumber(t, n, v) || v != std::floor(v))
        return false;
    out = int(v);
    return true;
}

std::string urlText(const Token* t, std::size_t n)
{
    if (n >= 1 && t->type == TokenType::Url)
        return std::string(t->text);
    if (n >= 2 && t->type == TokenType::Function && (equalsIgnoringCase(t->text, "url") || equalsIgnoringCase(t->text, "src"))) {
        for (std::size_t k = 1; k < n; ++k)
            if (t[k].type == TokenType::String)
                return std::string(t[k].text);
    }
    return std::string();
}

bool isUrl(const Token* t, std::size_t n)
{
    return n >= 1 && (t->type == TokenType::Url ||
                      (t->type == TokenType::Function && (equalsIgnoringCase(t->text, "url") || equalsIgnoringCase(t->text, "src"))));
}

/// background-repeat and mask-repeat (the first layer).
bool repeatValue(const Token* t, std::size_t n, BackgroundRepeat& out)
{
    Part parts[2];
    std::size_t count = 0, k2 = 0;
    while (k2 < n && count < 2) {
        if (isWs(t[k2])) {
            ++k2;
            continue;
        }
        if (t[k2].type == TokenType::Comma)
            break;
        parts[count++] = Part{t + k2, 1};
        ++k2;
    }
    if (count == 0)
        return false;
    int a = keyword(parts[0].t, 1, {"repeat", "repeat-x", "repeat-y", "no-repeat", "space", "round"});
    if (a < 0)
        return false;
    if (count == 1) {
        out = a >= 4 ? BackgroundRepeat::Repeat : BackgroundRepeat(a);
        return true;
    }
    int b = keyword(parts[1].t, 1, {"repeat", "repeat-x", "repeat-y", "no-repeat", "space", "round"});
    if (b < 0 || a == 1 || a == 2 || b == 1 || b == 2)
        return false;
    const bool rx = a != 3, ry = b != 3;
    out = rx && ry ? BackgroundRepeat::Repeat : rx ? BackgroundRepeat::RepeatX : ry ? BackgroundRepeat::RepeatY : BackgroundRepeat::NoRepeat;
    return true;
}

/// background-size and mask-size (the first layer).
bool sizeValue(Ctx& c, const Token* t, std::size_t n, BackgroundSizeKind& kind, Length& outW, Length& outH)
{
    const int k = keyword(t, n, {"cover", "contain"});
    if (k >= 0) {
        kind = k == 0 ? BackgroundSizeKind::Cover : BackgroundSizeKind::Contain;
        return true;
    }
    Part parts[3];
    std::size_t count = 0, k2 = 0;
    while (k2 < n && count < 3) {
        if (isWs(t[k2])) {
            ++k2;
            continue;
        }
        if (t[k2].type == TokenType::Comma)
            break;
        std::size_t e = css::valueEnd(t, k2, n);
        parts[count++] = Part{t + k2, e - k2};
        k2 = e;
    }
    if (count == 0 || count > 2)
        return false;
    Length w, h;
    if (keyword(parts[0].t, parts[0].n, {"auto"}) != 0 && !length(c, parts[0].t, parts[0].n, w, false))
        return false;
    if (count == 2 && keyword(parts[1].t, parts[1].n, {"auto"}) != 0 && !length(c, parts[1].t, parts[1].n, h, false))
        return false;
    kind = BackgroundSizeKind::Lengths;
    outW = w;
    outH = h;
    return true;
}

/// The tokens without the white space at their start and end.
void trimSpaces(const Token*& t, std::size_t& n)
{
    while (n > 0 && isWs(t[0]))
        ++t, --n;
    while (n > 0 && isWs(t[n - 1]))
        --n;
}

/// The value of the first layer in the list of a background or mask property (the text before the first comma).
Part firstLayer(const Token* t, std::size_t n)
{
    std::size_t k = 0;
    while (k < n && t[k].type != TokenType::Comma)
        k = isWs(t[k]) ? k + 1 : css::valueEnd(t, k, n);
    return Part{t, k};
}

/// The values of the layers after the first one in the list of a background or mask property: `parse` reads the
/// value of layer `i` (0 is the second layer) into the layers. `count` is the length of the list of the property.
/// False when a value is bad.
template <typename Parse>
bool moreLayers(Ctx& c, const Token* t, std::size_t n, const MoreLayers*& more, std::uint8_t MoreLayers::* count, Parse&& parse)
{
    std::size_t k = firstLayer(t, n).n;
    if (k >= n) {
        // One value: no list.
        if (more && more->*count) {
            auto* m = c.arena.create<MoreLayers>(*more);
            m->*count = 0;
            more = m;
        }
        return true;
    }
    auto* m = c.arena.create<MoreLayers>(more ? *more : MoreLayers());
    int i = 0;
    while (k < n) {
        const Part part = firstLayer(t + k + 1, n - k - 1);
        if (i < MoreLayers::kMax && !parse(*m, i, part.t, part.n))
            return false;
        ++i;
        k += 1 + part.n;
    }
    m->*count = std::uint8_t(std::min(i, int(MoreLayers::kMax)));
    more = m;
    return true;
}

/// The mask of the style, its own copy (made on the first change).
MaskStyle& ownMask(Ctx& c)
{
    if (!c.s.mask || c.s.mask == c.parent.mask)
        c.s.mask = c.s.mask ? c.arena.create<MaskStyle>(*c.s.mask) : c.arena.create<MaskStyle>();
    return const_cast<MaskStyle&>(*c.s.mask);
}

/// The SVG properties of the style, its own copy (made on the first change).
SvgStyle& ownSvg(Ctx& c)
{
    if (c.s.svg == c.parent.svg || c.s.svg == &SvgStyle::initial())
        c.s.svg = c.arena.create<SvgStyle>(*c.s.svg);
    return const_cast<SvgStyle&>(*c.s.svg);
}

/// fill and stroke: none, a color, currentColor, or url(#id) with a fallback.
bool svgPaint(Ctx& c, const Token* t, std::size_t n, SvgPaint& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = SvgPaint();
        return true;
    }
    if (isUrl(t, n)) {
        const std::string text = urlText(t, n);
        const std::size_t hash = text.find('#');
        if (hash == std::string::npos)
            return false;
        out = SvgPaint{SvgPaint::Url, Color(), arenaString(c.arena, text.substr(hash + 1))};
        return true;
    }
    bool current = false;
    Color col;
    if (!css::parseColor(t, n, col, &current, c.s.dark))
        return false;
    out = current ? SvgPaint{SvgPaint::CurrentColor, Color(), nullptr} : SvgPaint{SvgPaint::Solid, col, nullptr};
    return true;
}

bool unitFraction(const Token* t, std::size_t n, float& out)
{
    double v;
    if (n == 1 && t->type == TokenType::Percentage)
        v = t->number / 100;
    else if (!css::parseNumber(t, n, v))
        return false;
    out = float(std::clamp(v, 0.0, 1.0));
    return true;
}

const char* absoluteUrl(Ctx& c, const std::string& text)
{
    if (text.empty())
        return nullptr;
    Url u = c.base ? Url::parse(text, c.base) : Url::parse(text, static_cast<const Url*>(nullptr));
    if (!u.valid)
        return nullptr;
    return arenaString(c.arena, u.href());
}

bool transformOrigin(Ctx& c, const Token* t, std::size_t n, Length& x, Length& y, float* depth = nullptr);

// "linear-gradient(...)", "radial-gradient(...)" and the repeating forms.
const Gradient* gradient(Ctx& c, const Token* t, std::size_t n)
{
    if (n < 2 || t->type != TokenType::Function)
        return nullptr;
    std::string name = asciiLower(t->text);
    if (name.compare(0, 8, "-webkit-") == 0)
        name = name.substr(8);
    Gradient g;
    if (name == "repeating-linear-gradient" || name == "repeating-radial-gradient" || name == "repeating-conic-gradient") {
        g.repeating = true;
        name = name.substr(10);
    }
    if (name == "radial-gradient")
        g.radial = true;
    else if (name == "conic-gradient")
        g.conic = true, g.angle = 0;
    else if (name != "linear-gradient")
        return nullptr;
    // Arguments, split at the top-level commas.
    std::vector<std::pair<std::size_t, std::size_t>> args;
    std::size_t start = 1, depth = 0;
    for (std::size_t k = 1; k + 1 < n; ++k) {
        if (t[k].type == TokenType::Function || t[k].type == TokenType::LeftParen)
            ++depth;
        else if (t[k].type == TokenType::RightParen)
            --depth;
        else if (t[k].type == TokenType::Comma && depth == 0) {
            args.emplace_back(start, k);
            start = k + 1;
        }
    }
    args.emplace_back(start, n - 1);
    std::size_t first = 0;
    if (!args.empty()) {
        const Token* a = t + args[0].first;
        std::size_t an = args[0].second - args[0].first;
        while (an && isWs(*a))
            ++a, --an;
        while (an && isWs(a[an - 1]))
            --an;
        double deg;
        Color probe;
        if (g.conic) {
            // "from <angle> at <position>", both optional.
            std::size_t at = 0;
            while (at < an && !isIdent(a[at], "at"))
                ++at;
            if (isIdent(*a, "from")) {
                std::size_t b = 1, e = at;
                while (b < e && isWs(a[b]))
                    ++b;
                while (e > b && isWs(a[e - 1]))
                    --e;
                if (css::parseAngle(a + b, e - b, deg))
                    g.angle = float(deg);
            }
            if (at < an)
                transformOrigin(c, a + at + 1, an - at - 1, g.centerX, g.centerY);
            if (isIdent(*a, "from") || at < an)
                first = 1;
        } else if (!g.radial && css::parseAngle(a, an, deg)) {
            g.angle = float(deg);
            first = 1;
        } else if (an && isIdent(*a, "to")) {
            bool top = false, bottom = false, left = false, right = false;
            for (std::size_t k = 1; k < an; ++k) {
                top |= isIdent(a[k], "top");
                bottom |= isIdent(a[k], "bottom");
                left |= isIdent(a[k], "left");
                right |= isIdent(a[k], "right");
            }
            float x = right ? 1.f : left ? -1.f : 0.f;
            float y = bottom ? 1.f : top ? -1.f : 0.f;
            g.angle = float(std::atan2(double(x), double(-y)) * 180 / M_PI);
            if (g.angle < 0)
                g.angle += 360;
            g.toCorner = x != 0 && y != 0;
            first = 1;
        } else if (Part p[1]; splitValues(a, an, p, 1) == 0 || !css::parseColor(p[0].t, p[0].n, probe, nullptr, c.s.dark)) {
            first = 1;  // the shape and position of a radial gradient (a stop starts with its color)
            if (g.radial) {
                std::size_t at = 0;
                while (at < an && !isIdent(a[at], "at"))
                    ++at;
                if (at < an)
                    transformOrigin(c, a + at + 1, an - at - 1, g.centerX, g.centerY);
                Part shape[3];
                const std::size_t count = splitValues(a, at, shape, 3);
                int radii = 0;
                for (std::size_t i = 0; i < count; ++i) {
                    const int k = keyword(shape[i].t, shape[i].n, {"farthest-corner", "closest-side", "closest-corner", "farthest-side", "circle", "ellipse"});
                    Length l;
                    if (k >= 4) {
                        g.circle = k == 4;
                    } else if (k >= 0) {
                        g.extent = std::uint8_t(k);
                    } else if (length(c, shape[i].t, shape[i].n, l, false)) {
                        (radii++ ? g.radiusY : g.radiusX) = l;
                        g.extent = 4;
                    }
                }
                if (radii == 1)
                    g.circle = true;
            }
        }
    }
    for (std::size_t k = first; k < args.size() && g.count < 10; ++k) {
        const Token* a = t + args[k].first;
        std::size_t an = args[k].second - args[k].first;
        Part parts[3];
        std::size_t count = splitValues(a, an, parts, 3);
        if (count == 0)
            continue;
        Color col;
        bool current = false;
        if (!css::parseColor(parts[0].t, parts[0].n, col, &current, c.s.dark)) {
            // A hint between stops: skipped.
            continue;
        }
        if (current)
            col = c.s.color;
        // A position: a percentage of the gradient line, a length, or a calc() of both.
        auto position = [&](const Part& part) {
            Length l;
            if (double turn; g.conic && css::parseAngle(part.t, part.n, turn)) {
                g.stops[g.count] = std::max(0.f, float(turn / 360));
                return true;
            }
            if (!length(c, part.t, part.n, l) || l.kind == Length::Expression || !l.isSpecified())
                return false;
            g.stops[g.count] = std::max(0.f, l.percent / 100);
            g.stopPx[g.count] = l.px;
            return true;
        };
        g.colors[g.count] = col;
        g.stops[g.count] = -1;
        if (count >= 2)
            position(parts[1]);
        ++g.count;
        // "red 10% 20%": two stops of one color.
        if (count >= 3 && g.count < 10) {
            g.colors[g.count] = col;
            if (position(parts[2]))
                ++g.count;
        }
    }
    if (g.count < 1)
        return nullptr;
    if (g.count == 1) {
        g.colors[1] = g.colors[0];
        g.stops[1] = -1;
        g.count = 2;
    }
    return c.arena.create<Gradient>(g);
}

bool backgroundImage(Ctx& c, const Token* t, std::size_t n, BackgroundImage& out)
{
    out = BackgroundImage();
    if (keyword(t, n, {"none"}) == 0)
        return true;
    // The first layer that is an image.
    std::size_t k = 0;
    while (k < n) {
        while (k < n && (isWs(t[k]) || t[k].type == TokenType::Comma))
            ++k;
        if (k >= n)
            break;
        std::size_t e = css::valueEnd(t, k, n);
        const Token* v = t + k;
        std::size_t vn = e - k;
        if (isUrl(v, vn)) {
            out.url = absoluteUrl(c, urlText(v, vn));
            return true;
        }
        if (v->type == TokenType::Function && (equalsIgnoringCase(v->text, "image-set") || equalsIgnoringCase(v->text, "-webkit-image-set"))) {
            for (std::size_t j = 1; j < vn; ++j) {
                if (v[j].type == TokenType::String || isUrl(v + j, vn - j)) {
                    out.url = absoluteUrl(c, v[j].type == TokenType::String ? std::string(v[j].text) : urlText(v + j, vn - j));
                    return true;
                }
            }
            return false;
        }
        if (v->type == TokenType::Function) {
            out.gradient = gradient(c, v, vn);
            if (!out.gradient)
                return false;
            // A clear gradient over other layers shows nothing: the next layer, then (as in the old fallback for
            // SVG, linear-gradient(transparent, transparent), url(x.svg)).
            const Gradient& g = *out.gradient;
            if (e < n && std::all_of(g.colors, g.colors + g.count, [](Color col) { return col.a == 0; })) {
                out.gradient = nullptr;
                k = e;
                continue;
            }
            return true;
        }
        if (!isIdent(*v, "none"))
            return false;
        k = e;
    }
    return true;
}

bool position(Ctx& c, const Token* t, std::size_t n, Length& out, bool vertical)
{
    // The first layer: "left", "center", "10px", "right 10px".
    Part parts[3];
    std::size_t count = 0, k = 0;
    while (k < n && count < 3) {
        if (isWs(t[k])) {
            ++k;
            continue;
        }
        if (t[k].type == TokenType::Comma)
            break;
        std::size_t e = css::valueEnd(t, k, n);
        parts[count++] = Part{t + k, e - k};
        k = e;
    }
    if (count == 0)
        return false;
    const char* low = vertical ? "top" : "left";
    const char* high = vertical ? "bottom" : "right";
    const Part& p = parts[0];
    if (keyword(p.t, p.n, {low}) == 0 || keyword(p.t, p.n, {high}) == 0) {
        const bool fromEnd = keyword(p.t, p.n, {high}) == 0;
        Length offset = Length::fixed(0);
        if (count >= 2 && !length(c, parts[1].t, parts[1].n, offset))
            return false;
        if (!fromEnd) {
            out = offset;
        } else if (offset.kind == Length::Fixed) {
            out = Length{Length::Calc, -offset.px, 100, nullptr};
        } else if (offset.kind == Length::Percent) {
            out = Length::pct(100 - offset.percent);
        } else {
            out = Length::pct(100);
        }
        return true;
    }
    if (keyword(p.t, p.n, {"center"}) == 0) {
        out = Length::pct(50);
        return true;
    }
    return count == 1 && length(c, p.t, p.n, out);
}

// transform-origin: one or two of left, center, right, top, bottom and lengths (keywords in either order), then a z
// (into `depth`).
bool transformOrigin(Ctx& c, const Token* t, std::size_t n, Length& x, Length& y, float* depth)
{
    Part parts[3];
    std::size_t count = splitValues(t, n, parts, 3);
    if (count == 0 || count > 3)
        return false;
    Length z;
    if (count == 3 && !length(c, parts[2].t, parts[2].n, z))
        return false;
    if (depth)
        *depth = z.px;
    // Each part: 0 horizontal, 1 vertical, 2 either (center or a length).
    Length values[2];
    int axes[2];
    for (std::size_t i = 0; i < std::min<std::size_t>(count, 2); ++i) {
        const Part& p = parts[i];
        const int k = keyword(p.t, p.n, {"left", "right", "top", "bottom", "center"});
        if (k >= 0) {
            values[i] = Length::pct(k == 4 ? 50 : k % 2 ? 100 : 0);
            axes[i] = k == 4 ? 2 : k / 2;
        } else if (length(c, p.t, p.n, values[i])) {
            axes[i] = 2;
        } else {
            return false;
        }
    }
    if (count == 1) {
        x = axes[0] == 1 ? Length::pct(50) : values[0];
        y = axes[0] == 1 ? values[0] : Length::pct(50);
        return true;
    }
    if (axes[0] == 1 || axes[1] == 0) {
        std::swap(values[0], values[1]);
        std::swap(axes[0], axes[1]);
    }
    if (axes[0] == 1 || axes[1] == 0)
        return false;
    x = values[0];
    y = values[1];
    return true;
}

bool shadow(Ctx& c, const Token* t, std::size_t n, const Shadow*& out, bool allowSpread)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    // The first shadow; those after the comma follow it in the list.
    std::size_t end = 0;
    int depth = 0;
    for (; end < n; ++end) {
        if (t[end].type == TokenType::Function || t[end].type == TokenType::LeftParen)
            ++depth;
        else if (t[end].type == TokenType::RightParen)
            --depth;
        else if (t[end].type == TokenType::Comma && depth == 0)
            break;
    }
    Part parts[8];
    std::size_t count = splitValues(t, end, parts, 8);
    if (count == 0 || count > 7)
        return false;
    Shadow s;
    s.color = c.s.color;
    float lengths[4];
    int nl = 0;
    for (std::size_t k = 0; k < count; ++k) {
        const Part& p = parts[k];
        if (keyword(p.t, p.n, {"inset"}) == 0) {
            if (!allowSpread)
                return false;
            s.inset = true;
            continue;
        }
        Length l;
        if (nl < 4 && length(c, p.t, p.n, l) && l.kind == Length::Fixed) {
            lengths[nl++] = l.px;
            continue;
        }
        if (!color(c, p.t, p.n, s.color))
            return false;
    }
    if (nl < 2 || (nl == 4 && !allowSpread))
        return false;
    s.x = lengths[0];
    s.y = lengths[1];
    s.blur = nl > 2 ? std::max(0.f, lengths[2]) : 0;
    s.spread = nl > 3 ? lengths[3] : 0;
    if (end < n && !shadow(c, t + end + 1, n - end - 1, s.next, allowSpread))
        return false;
    out = c.arena.create<Shadow>(s);
    return true;
}

#if WEBKIT_WITH_CLIP_PATH
/// The radii of inset(), rect() and xywh(): one to four, then "/" and the vertical ones. `out` takes 8 lengths.
bool cornerRadii(Ctx& c, const Token* t, std::size_t n, Length* out)
{
    std::size_t slash = 0;
    while (slash < n && !(t[slash].type == TokenType::Delim && t[slash].delim == '/'))
        ++slash;
    for (int side = 0; side < 2; ++side) {
        if (side == 1 && slash == n) {
            std::copy(out, out + 4, out + 4);
            break;
        }
        Part parts[4];
        const std::size_t count = side ? splitValues(t + slash + 1, n - slash - 1, parts, 4) : splitValues(t, slash, parts, 4);
        if (count == 0 || count > 4)
            return false;
        Length* r = out + 4 * side;
        for (std::size_t i = 0; i < count; ++i)
            if (!length(c, parts[i].t, parts[i].n, r[i], false) || !r[i].isSpecified())
                return false;
        for (std::size_t i = count; i < 4; ++i)
            r[i] = r[i == 3 && count > 1 ? 1 : 0];
    }
    return true;
}

/// clip-path. A shape() is not known: the declaration does not count.
bool clipPath(Ctx& c, const Token* t, std::size_t n, const ClipShape*& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    Part parts[2];
    const std::size_t count = splitValues(t, n, parts, 2);
    if (count == 0 || count > 2)
        return false;
    ClipShape shape;
    const Part* function = nullptr;
    bool area = false;
    for (std::size_t i = 0; i < count; ++i) {
        // (For a box of HTML, the boxes of SVG are these.)
        const int k = keyword(parts[i].t, parts[i].n, {"border-box", "padding-box", "content-box", "margin-box", "stroke-box", "fill-box", "view-box"});
        if (k >= 0 ? area : function != nullptr)
            return false;
        if (k >= 0) {
            area = true;
            shape.area = k < 4 ? ClipShape::Area(k) : k == 5 ? ClipShape::ContentBox : ClipShape::BorderBox;
        } else {
            function = &parts[i];
        }
    }
    std::vector<Length> list;
    if (function) {
        const Part& p = *function;
        if (isUrl(p.t, p.n)) {
            const std::string url = urlText(p.t, p.n);
            if (count > 1)
                return false;
            // (Another file: nothing clips.)
            if (url.empty() || url[0] != '#') {
                out = nullptr;
                return true;
            }
            shape.type = ClipShape::Url;
            shape.text = arenaString(c.arena, url.substr(1));
        } else {
            if (p.t->type != TokenType::Function)
                return false;
            const Token* a = p.t + 1;
            std::size_t an = p.n - 1;
            if (an && a[an - 1].type == TokenType::RightParen)
                --an;
            trimSpaces(a, an);
            const std::string name = asciiLower(p.t->text);
            // The part before a word of its own ("round", "at"), and the part after it.
            const auto split = [&](const char* word, const Token*& rest, std::size_t& restCount) {
                for (std::size_t k = 0, depth = 0; k < an; ++k) {
                    if (a[k].type == TokenType::Function || a[k].type == TokenType::LeftParen)
                        ++depth;
                    else if (a[k].type == TokenType::RightParen)
                        --depth;
                    else if (depth == 0 && a[k].type == TokenType::Ident && equalsIgnoringCase(a[k].text, word)) {
                        rest = a + k + 1, restCount = an - k - 1;
                        an = k;
                        trimSpaces(rest, restCount);
                        trimSpaces(a, an);
                        return true;
                    }
                }
                return false;
            };
            // fill-rule and a comma, before a polygon and a path.
            const auto rule = [&] {
                const Part first = firstLayer(a, an);
                const int k = keyword(first.t, first.n, {"nonzero", "evenodd"});
                if (k < 0)
                    return;
                shape.evenOdd = k == 1;
                const std::size_t used = std::min(an, std::size_t(first.t - a) + first.n);
                a += used, an -= used;
                trimSpaces(a, an);
                if (an && a->type == TokenType::Comma)
                    ++a, --an;
                trimSpaces(a, an);
            };
            const Token* rest = nullptr;
            std::size_t restCount = 0;
            if (name == "inset" || name == "rect" || name == "xywh") {
                shape.type = ClipShape::Inset;
                list.assign(12, Length::fixed(0));
                if (split("round", rest, restCount) && !cornerRadii(c, rest, restCount, &list[4]))
                    return false;
                Part v[4];
                const std::size_t vn = splitValues(a, an, v, 4);
                if (vn == 0 || vn > 4 || (name != "inset" && vn != 4))
                    return false;
                for (std::size_t i = 0; i < vn; ++i) {
                    if (name == "rect" && keyword(v[i].t, v[i].n, {"auto"}) == 0)
                        list[i] = i == 1 || i == 2 ? Length::pct(100) : Length::fixed(0);
                    else if (!length(c, v[i].t, v[i].n, list[i]) || !list[i].isSpecified())
                        return false;
                }
                // 100% less a + b.
                const auto end = [](const Length& a, const Length& b) { return Length{Length::Calc, -a.px - b.px, 100 - a.percent - b.percent, nullptr}; };
                if (name == "inset") {
                    if (vn < 2)
                        list[1] = list[0];
                    if (vn < 3)
                        list[2] = list[0];
                    if (vn < 4)
                        list[3] = list[1];
                } else {
                    if (std::any_of(list.begin(), list.begin() + 4, [](const Length& l) { return l.kind == Length::Expression; }))
                        return false;
                    const Length zero = Length::fixed(0), x = list[0], y = list[1], w = list[2], h = list[3];
                    if (name == "rect")
                        list[1] = end(list[1], zero), list[2] = end(list[2], zero);
                    else
                        list[0] = y, list[1] = end(x, w), list[2] = end(y, h), list[3] = x;
                }
            } else if (name == "circle" || name == "ellipse") {
                const bool circle = name == "circle";
                const std::size_t radii = circle ? 1 : 2;
                shape.type = circle ? ClipShape::Circle : ClipShape::Ellipse;
                list.assign(radii + 2, Length());
                list[radii] = list[radii + 1] = Length::pct(50);
                if (split("at", rest, restCount) && !transformOrigin(c, rest, restCount, list[radii], list[radii + 1]))
                    return false;
                Part v[2];
                const std::size_t vn = splitValues(a, an, v, 2);
                if (vn != 0 && vn != radii)
                    return false;
                for (std::size_t i = 0; i < vn; ++i) {
                    const int k = keyword(v[i].t, v[i].n, {"closest-side", "farthest-side"});
                    if (k == 1)
                        list[i].kind = Length::None;
                    else if (k < 0 && (!length(c, v[i].t, v[i].n, list[i], false) || !list[i].isSpecified()))
                        return false;
                }
            } else if (name == "polygon") {
                shape.type = ClipShape::Polygon;
                rule();
                while (an) {
                    const Part point = firstLayer(a, an);
                    Part v[2];
                    Length x, y;
                    if (splitValues(point.t, point.n, v, 2) != 2 || !length(c, v[0].t, v[0].n, x) || !length(c, v[1].t, v[1].n, y) || !x.isSpecified() || !y.isSpecified())
                        return false;
                    list.push_back(x), list.push_back(y);
                    std::size_t used = std::size_t(point.t - a) + point.n;
                    while (used < an && a[used].type != TokenType::Comma)
                        ++used;
                    used = std::min(an, used + 1);
                    a += used, an -= used;
                }
                if (list.empty())
                    return false;
            } else if (name == "path") {
                shape.type = ClipShape::Path;
                rule();
                if (an != 1 || a->type != TokenType::String)
                    return false;
                shape.text = arenaString(c.arena, a->text);
            } else {
                return false;
            }
        }
    }
    if (!list.empty()) {
        auto* lengths = static_cast<Length*>(c.arena.allocate(sizeof(Length) * list.size(), alignof(Length)));
        std::copy(list.begin(), list.end(), lengths);
        shape.lengths = lengths;
        shape.count = int(list.size());
    }
    out = c.arena.create<ClipShape>(shape);
    return true;
}
#endif

#if WEBKIT_WITH_FILTERS
/// The value of filter and backdrop-filter. A url() is valid, and does nothing.
bool filterList(Ctx& c, const Token* t, std::size_t n, const FilterStyle*& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    Part parts[16];
    const std::size_t count = splitValues(t, n, parts, 16);
    if (count == 0 || count > 16)
        return false;
    FilterFunction list[16];
    int used = 0;
    bool unknown = false;
    for (std::size_t i = 0; i < count; ++i) {
        const Part& p = parts[i];
        if (p.t->type == TokenType::Url || (p.t->type == TokenType::Function && equalsIgnoringCase(p.t->text, "url"))) {
            unknown = true;
            continue;
        }
        if (p.t->type != TokenType::Function)
            return false;
        static const char* const kNames[] = {"blur", "brightness", "contrast", "grayscale", "hue-rotate", "invert", "opacity", "saturate", "sepia", "drop-shadow"};
        std::size_t k = 0;
        while (k < std::size(kNames) && !equalsIgnoringCase(p.t->text, kNames[k]))
            ++k;
        if (k == std::size(kNames))
            return false;
        FilterFunction& f = list[used++];
        f.type = FilterFunction::Type(k);
        const Token* a = p.t + 1;
        std::size_t an = p.n - 1;
        if (an && a[an - 1].type == TokenType::RightParen)
            --an;
        trimSpaces(a, an);
        if (f.type == FilterFunction::DropShadow) {
            const Shadow* s = nullptr;
            if (!shadow(c, a, an, s, false) || !s || s->next)
                return false;
            f.x = s->x, f.y = s->y, f.value = s->blur;
            f.color = s->color;
        } else if (f.type == FilterFunction::Blur) {
            Length l;
            if (an && (!length(c, a, an, l, false) || l.kind != Length::Fixed || l.px < 0))
                return false;
            f.value = an ? l.px : 0;
        } else if (f.type == FilterFunction::HueRotate) {
            double degrees = 0;
            if (an && !css::parseAngle(a, an, degrees) && !(css::parseNumber(a, an, degrees) && degrees == 0))
                return false;
            f.value = float(degrees);
        } else {
            double v = 1;
            if (an == 1 && a->type == TokenType::Percentage)
                v = a->number / 100;
            else if (an && !css::parseNumber(a, an, v))
                return false;
            if (v < 0)
                return false;
            f.value = float(v);
        }
    }
    if (unknown) {
        out = nullptr;
        return true;
    }
    auto* functions = static_cast<FilterFunction*>(c.arena.allocate(sizeof(FilterFunction) * std::size_t(used), alignof(FilterFunction)));
    std::copy(list, list + used, functions);
    auto* style = c.arena.create<FilterStyle>();
    style->functions = functions;
    style->count = used;
    out = style;
    return true;
}
#endif

bool transform(Ctx& c, const Token* t, std::size_t n, const Transform*& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    Transform tr;
    std::size_t k = 0;
    while (k < n) {
        if (isWs(t[k])) {
            ++k;
            continue;
        }
        if (t[k].type != TokenType::Function)
            return false;
        std::size_t e = css::valueEnd(t, k, n);
        std::string fn = asciiLower(t[k].text);
        // Arguments.
        std::vector<Part> args;
        std::size_t start = k + 1;
        for (std::size_t j = k + 1; j < e; ++j) {
            if (j == e - 1 || t[j].type == TokenType::Comma) {
                std::size_t stop = j;
                const Token* a = t + start;
                std::size_t an = stop - start;
                while (an && isWs(*a))
                    ++a, --an;
                while (an && isWs(a[an - 1]))
                    --an;
                if (an)
                    args.push_back(Part{a, an});
                start = j + 1;
            } else if (t[j].type == TokenType::Function) {
                j = css::valueEnd(t, j, e) - 1;
            }
        }
        auto len = [&](std::size_t i, Length& l) { return i < args.size() && length(c, args[i].t, args[i].n, l); };
        auto num = [&](std::size_t i, float& v) {
            double d;
            if (i >= args.size())
                return false;
            if (css::parseNumber(args[i].t, args[i].n, d)) {
                v = float(d);
                return true;
            }
            if (args[i].n == 1 && args[i].t->type == TokenType::Percentage) {
                v = float(args[i].t->number / 100);
                return true;
            }
            return false;
        };
        // Each function multiplies the matrix from the right.
        auto translate = [&](const Length& x, const Length& y, [[maybe_unused]] float z = 0) {
            tr.append(TransformOp{TransformOp::Translate, {x.px, x.percent / 100, y.px, y.percent / 100,
#if WEBKIT_WITH_TRANSFORMS_3D
                                                           z,
#endif
                                                           }});
        };
        auto angle = [&](std::size_t i, double& rad) {
            double deg;
            if (i >= args.size() || !css::parseAngle(args[i].t, args[i].n, deg))
                return false;
            rad = deg * M_PI / 180;
            return true;
        };
        if (fn == "translate" || fn == "translate3d") {
            Length x, y = Length::fixed(0);
            if (!len(0, x))
                return false;
            if (args.size() > 1 && !len(1, y))
                return false;
            Length z = Length::fixed(0);
#if WEBKIT_WITH_TRANSFORMS_3D
            if (fn == "translate3d" && (args.size() != 3 || !len(2, z) || z.hasPercent()))
                return false;
#endif
            translate(x, y, z.px);
        } else if (fn == "translatex") {
            Length x;
            if (!len(0, x))
                return false;
            translate(x, Length::fixed(0));
        } else if (fn == "translatey") {
            Length y;
            if (!len(0, y))
                return false;
            translate(Length::fixed(0), y);
#if WEBKIT_WITH_TRANSFORMS_3D
        } else if (fn == "translatez") {
            Length z;
            if (!len(0, z) || z.hasPercent())
                return false;
            translate(Length::fixed(0), Length::fixed(0), z.px);
        } else if (fn == "perspective") {
            Length d;
            if (args.size() == 1 && keyword(args[0].t, args[0].n, {"none"}) == 0)
                d = Length::fixed(HUGE_VALF);
            else if (!len(0, d) || d.hasPercent() || d.px < 0)
                return false;
            tr.append(TransformOp{TransformOp::Perspective, {1 / std::max(1.f, d.px)}});
        } else if (fn == "rotatex" || fn == "rotatey" || fn == "rotate3d") {
            double r;
            float axis[3] = {fn == "rotatex" ? 1.f : 0.f, fn == "rotatey" ? 1.f : 0.f, 0};
            const bool vector = fn == "rotate3d";
            for (std::size_t i = 0; vector && i < 3; ++i)
                if (!num(i, axis[i]))
                    return false;
            if (args.size() != (vector ? 4u : 1u) || !angle(vector ? 3 : 0, r))
                return false;
            tr.append(TransformOp{TransformOp::Rotate, {float(r), axis[0], axis[1], axis[2]}});
        } else if (fn == "scale3d" || fn == "scalez") {
            float v[3] = {1, 1, 1};
            const bool all = fn == "scale3d";
            for (std::size_t i = 0; i < args.size() && i < 3; ++i)
                if (!num(i, v[all ? i : 2]))
                    return false;
            if (args.size() != (all ? 3u : 1u))
                return false;
            tr.append(TransformOp{TransformOp::Scale, {v[0], v[1], v[2]}});
#else
        } else if (fn == "translatez" || fn == "perspective" || fn == "rotatex" || fn == "rotatey") {
            // No 3D: ignored.
#endif
        } else if (fn == "scale" || fn == "scale3d") {
            float sx, sy;
            if (!num(0, sx))
                return false;
            sy = sx;
            if (args.size() > 1 && !num(1, sy))
                return false;
            tr.append(TransformOp{TransformOp::Scale, {sx, sy, 1}});
        } else if (fn == "scalex") {
            float v;
            if (!num(0, v))
                return false;
            tr.append(TransformOp{TransformOp::Scale, {v, 1, 1}});
        } else if (fn == "scaley") {
            float v;
            if (!num(0, v))
                return false;
            tr.append(TransformOp{TransformOp::Scale, {1, v, 1}});
        } else if (fn == "rotate" || fn == "rotatez") {
            double r;
            if (!angle(0, r))
                return false;
            tr.append(TransformOp{TransformOp::Rotate, {float(r), 0, 0, 1}});
        } else if (fn == "skew" || fn == "skewx" || fn == "skewy") {
            double x = 0, y = 0;
            if (!angle(0, fn == "skewy" ? y : x) || (fn == "skew" && args.size() > 1 && !angle(1, y)))
                return false;
            tr.append(TransformOp{TransformOp::Skew, {float(x), float(y), 0, 0, 0, 0}});
        } else if (fn == "matrix") {
            float m[6];
            for (int i = 0; i < 6; ++i)
                if (!num(std::size_t(i), m[i]))
                    return false;
            tr.append(TransformOp{TransformOp::Matrix, {m[0], m[1], m[2], m[3], m[4], m[5]}});
        } else if (fn == "matrix3d") {
            float m[16];
            for (int i = 0; i < 16; ++i)
                if (!num(std::size_t(i), m[i]))
                    return false;
#if WEBKIT_WITH_TRANSFORMS_3D
            TransformOp op;
            op.kind = TransformOp::Matrix3D;
            std::copy(m, m + 16, op.v);
            tr.append(op);
#else
            // The 2D part.
            tr.append(TransformOp{TransformOp::Matrix, {m[0], m[1], m[4], m[5], m[12], m[13]}});
#endif
        } else {
            return false;
        }
        k = e;
    }
    out = c.arena.create<Transform>(tr);
    return true;
}

/// The translate, rotate or scale property: one matrix. (Without WEBKIT_WITH_TRANSFORMS_3D, a z part and the turns about
/// the x or y axis are left out.)
bool individualTransform(Ctx& c, PropertyId id, const Token* t, std::size_t n, const Transform*& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    Part parts[4];
    const std::size_t count = splitValues(t, n, parts, 4);
    Transform tr;
    if (id == PropertyId::Translate) {
        Length x, y = Length::fixed(0), z;
        if (count < 1 || count > 3 || !length(c, parts[0].t, parts[0].n, x) || (count > 1 && !length(c, parts[1].t, parts[1].n, y)) ||
            (count > 2 && !length(c, parts[2].t, parts[2].n, z)))
            return false;
        TransformOp op{TransformOp::Translate, {x.px, x.percent / 100, y.px, y.percent / 100}};
#if WEBKIT_WITH_TRANSFORMS_3D
        op.v[4] = count > 2 ? z.px : 0;
#endif
        tr.append(op);
    } else if (id == PropertyId::Rotate) {
        double deg;
        if (count == 0 || !css::parseAngle(parts[count - 1].t, parts[count - 1].n, deg))
            return false;
        if (count == 2 && keyword(parts[0].t, parts[0].n, {"z", "x", "y"}) < 0)
            return false;
        if (count != 1 && !(count == 2 && keyword(parts[0].t, parts[0].n, {"z"}) == 0)) {
            if (count != 2 && count != 4)
                return false;
#if WEBKIT_WITH_TRANSFORMS_3D
            const int named = count == 2 ? keyword(parts[0].t, parts[0].n, {"x", "y"}) : -1;
            TransformOp op{TransformOp::Rotate, {float(deg * M_PI / 180), named == 0 ? 1.f : 0.f, named == 1 ? 1.f : 0.f, 0}};
            for (std::size_t i = 0; count == 4 && i < 3; ++i) {
                double v;
                if (!css::parseNumber(parts[i].t, parts[i].n, v))
                    return false;
                op.v[i + 1] = float(v);
            }
            tr.append(op);
            out = c.arena.create<Transform>(tr);
            return true;
#endif
            out = nullptr;  // (about the x or y axis or a vector: 3D)
            return true;
        }
        tr.append(TransformOp{TransformOp::Rotate, {float(deg * M_PI / 180), 0, 0, 1}});
    } else {
        float v[3] = {1, 1, 1};
        if (count < 1 || count > 3)
            return false;
        for (std::size_t i = 0; i < count; ++i) {
            double d;
            if (css::parseNumber(parts[i].t, parts[i].n, d))
                v[i] = float(d);
            else if (parts[i].n == 1 && parts[i].t->type == TokenType::Percentage)
                v[i] = float(parts[i].t->number / 100);
            else
                return false;
        }
        tr.append(TransformOp{TransformOp::Scale, {v[0], count > 1 ? v[1] : v[0], v[2]}});
    }
    out = c.arena.create<Transform>(tr);
    return true;
}

bool track(Ctx& c, const Token* t, std::size_t n, GridTrack& out)
{
    switch (keyword(t, n, {"auto", "min-content", "max-content"})) {
    case 0: out.kind = GridTrack::Auto; return true;
    case 1: out.kind = GridTrack::MinContent; return true;
    case 2: out.kind = GridTrack::MaxContent; return true;
    default: break;
    }
    if (n == 1 && t->type == TokenType::Dimension && t->unit == Unit::Fr) {
        if (t->number < 0)
            return false;
        out.kind = GridTrack::Fr;
        out.value = float(t->number);
        return true;
    }
    if (n >= 1 && t->type == TokenType::Function && equalsIgnoringCase(t->text, "fit-content")) {
        out.kind = GridTrack::Auto;
        return true;
    }
    if (n >= 1 && t->type == TokenType::Function && equalsIgnoringCase(t->text, "minmax")) {
        std::size_t comma = 1;
        while (comma < n && t[comma].type != TokenType::Comma)
            ++comma;
        if (comma >= n)
            return false;
        auto trim = [](const Token*& a, std::size_t& an) {
            while (an && isWs(*a))
                ++a, --an;
            while (an && isWs(a[an - 1]))
                --an;
        };
        const Token* a = t + 1;
        std::size_t an = comma - 1;
        const Token* b = t + comma + 1;
        std::size_t bn = n - comma - 2;
        trim(a, an);
        trim(b, bn);
        GridTrack lo, hi;
        if (!track(c, a, an, lo) || !track(c, b, bn, hi))
            return false;
        out = hi;
        out.hasMin = true;
        out.minKind = lo.kind;
        out.minValue = lo.value;
        return true;
    }
    Length l;
    if (!length(c, t, n, l, false))
        return false;
    if (l.kind == Length::Percent) {
        out.kind = GridTrack::Percent;
        out.value = l.percent;
    } else if (l.kind == Length::Fixed) {
        out.kind = GridTrack::Fixed;
        out.value = l.px;
    } else if (l.kind == Length::Calc || l.kind == Length::Expression) {
        out.kind = GridTrack::Calc;
        out.length = c.arena.create<Length>(l);
    } else {
        out.kind = GridTrack::Auto;
    }
    return true;
}

bool trackList(Ctx& c, const Token* t, std::size_t n, const GridTrackList*& out)
{
    if (keyword(t, n, {"none"}) == 0 || keyword(t, n, {"subgrid"}) == 0 || keyword(t, n, {"masonry"}) == 0) {
        out = nullptr;
        return true;
    }
    GridTrack tracks[64];
    std::uint16_t count = 0, repeatAt = 0xFFFF, repeatCount = 0;
    GridLineName names[64];
    std::uint16_t nameCount = 0;
    // Each name of the [...] group at `k` to `add`; `k` goes past the group.
    auto lineNames = [&](std::size_t& k, std::size_t end, auto add) {
        for (++k; k < end && t[k].type != TokenType::RightBracket; ++k)
            if (t[k].type == TokenType::Ident)
                add(arenaString(c.arena, t[k].text));
        ++k;
    };
    std::size_t k = 0;
    while (k < n) {
        if (isWs(t[k])) {
            ++k;
            continue;
        }
        if (t[k].type == TokenType::LeftBracket) {
            lineNames(k, n, [&](const char* name) {
                if (nameCount < 64)
                    names[nameCount++] = GridLineName{count, name};
            });
            continue;
        }
        std::size_t e = css::valueEnd(t, k, n);
        if (t[k].type == TokenType::Function && equalsIgnoringCase(t[k].text, "repeat")) {
            std::size_t comma = k + 1;
            while (comma < e && t[comma].type != TokenType::Comma)
                ++comma;
            if (comma >= e)
                return false;
            std::size_t ck = k + 1;
            while (ck < comma && isWs(t[ck]))
                ++ck;
            int times = 1;
            bool autoRepeat = false;
            if (ck < comma && (isIdent(t[ck], "auto-fill") || isIdent(t[ck], "auto-fit")))
                autoRepeat = true;
            else if (!(ck < comma && integer(t + ck, 1, times) && times > 0))
                return false;
            // The repeated tracks, and their line names (by the index of the track they come before).
            GridTrack inner[16];
            std::uint16_t innerCount = 0;
            std::pair<int, const char*> innerNames[32];
            int innerNameCount = 0;
            std::size_t j = comma + 1;
            while (j < e - 1) {
                if (isWs(t[j])) {
                    ++j;
                    continue;
                }
                if (t[j].type == TokenType::LeftBracket) {
                    lineNames(j, e, [&](const char* name) {
                        if (innerNameCount < 32)
                            innerNames[innerNameCount++] = {innerCount, name};
                    });
                    continue;
                }
                std::size_t je = css::valueEnd(t, j, e - 1);
                if (innerCount >= 16 || !track(c, t + j, je - j, inner[innerCount++]))
                    return false;
                j = je;
            }
            if (innerCount == 0)
                return false;
            if (autoRepeat) {
                if (repeatAt != 0xFFFF)
                    return false;
                repeatAt = count;
                repeatCount = innerCount;
                times = 1;
            }
            for (int r = 0; r < times; ++r) {
                if (!autoRepeat)
                    for (int i = 0; i < innerNameCount && nameCount < 64; ++i)
                        names[nameCount++] = GridLineName{std::uint16_t(count + innerNames[i].first), innerNames[i].second};
                for (std::uint16_t i = 0; i < innerCount && count < 64; ++i)
                    tracks[count++] = inner[i];
            }
            k = e;
            continue;
        }
        if (count >= 64 || !track(c, t + k, e - k, tracks[count++]))
            return false;
        k = e;
    }
    if (count == 0)
        return false;
    auto* list = static_cast<GridTrackList*>(
        c.arena.allocate(sizeof(GridTrackList) + sizeof(GridTrack) * (count - 1), alignof(GridTrackList)));
    list->count = count;
    list->autoRepeatAt = repeatAt;
    list->autoRepeatCount = repeatCount;
    for (std::uint16_t i = 0; i < count; ++i)
        list->tracks[i] = tracks[i];
    list->nameCount = 0;
    list->names = nullptr;
    if (nameCount) {
        auto* kept = static_cast<GridLineName*>(c.arena.allocate(sizeof(GridLineName) * nameCount, alignof(GridLineName)));
        std::copy(names, names + nameCount, kept);
        list->names = kept;
        list->nameCount = nameCount;
    }
    out = list;
    return true;
}

bool gridLine(Ctx& c, const Token* t, std::size_t n, GridLine& out, const char** name)
{
    out = GridLine();
    if (name)
        *name = nullptr;
    if (keyword(t, n, {"auto"}) == 0)
        return true;
    Part parts[3];
    std::size_t count = splitValues(t, n, parts, 3);
    if (count == 0 || count > 3)
        return false;
    bool span = false;
    for (std::size_t k = 0; k < count; ++k) {
        const Part& p = parts[k];
        int v;
        if (keyword(p.t, p.n, {"span"}) == 0)
            span = true;
        else if (integer(p.t, p.n, v) && v != 0)
            (span ? out.span : out.line) = std::int16_t(v);
        else if (p.n == 1 && p.t->type == TokenType::Ident) {
            if (name)
                *name = arenaString(c.arena, p.t->text);
        } else
            return false;
    }
    if (span && out.span == 0)
        out.span = 1;
    if (out.span < 0)
        return false;
    return true;
}

/// counter-reset, counter-increment and counter-set: names, each with a whole number or `initial` for it.
bool counterList(Ctx& c, const Token* t, std::size_t n, int initial, const char*& out)
{
    if (keyword(t, n, {"none"}) == 0) {
        out = nullptr;
        return true;
    }
    std::string text;
    bool named = false;  // a name without its number yet
    for (std::size_t k = 0; k <= n; ++k) {
        if (k < n && isWs(t[k]))
            continue;
        const bool number = k < n && t[k].type == TokenType::Number && t[k].number == std::floor(t[k].number);
        if (named)
            text += ' ' + std::to_string(number ? int(t[k].number) : initial);
        if (k == n)
            break;
        if (number && !named)
            return false;
        if (!number) {
            if (t[k].type != TokenType::Ident)
                return false;
            text += (text.empty() ? "" : " ") + std::string(t[k].text);
        }
        named = !number;
    }
    if (text.empty())
        return false;
    out = arenaString(c.arena, text);
    return true;
}

bool content(Ctx& c, const Token* t, std::size_t n)
{
    switch (keyword(t, n, {"normal", "none"})) {
    case 0:
    case 1: c.s.content = nullptr; return true;
    default: break;
    }
    std::string text;
    std::size_t k = 0;
    while (k < n) {
        if (isWs(t[k])) {
            ++k;
            continue;
        }
        if (t[k].type == TokenType::Delim && t[k].delim == '/')
            break;  // the alternative text
        std::size_t e = css::valueEnd(t, k, n);
        const Token& tok = t[k];
        if (tok.type == TokenType::String) {
            text += tok.text;
        } else if (isUrl(t + k, e - k)) {
            c.s.contentImage = absoluteUrl(c, urlText(t + k, e - k));
        } else if (tok.type == TokenType::Function && equalsIgnoringCase(tok.text, "attr")) {
            std::size_t j = k + 1;
            while (j < e && isWs(t[j]))
                ++j;
            if (j < e && t[j].type == TokenType::Ident && c.element) {
                Atom a = c.element->document().atoms().find(asciiLower(t[j].text));
                if (a)
                    text += c.element->attribute(a);
            }
        } else if (tok.type == TokenType::Function &&
                   (equalsIgnoringCase(tok.text, "counter") || equalsIgnoringCase(tok.text, "counters"))) {
            // A counter: the box tree builder knows its value. The text holds \1 name \2 style \1 for counter() and
            // \1 name \2 style \2 separator \1 for counters().
            const bool all = equalsIgnoringCase(tok.text, "counters");
            std::string name, style = "decimal", separator;
            int part = 0;
            for (std::size_t j = k + 1; j + 1 < e; ++j) {
                if (t[j].type == TokenType::Comma)
                    ++part;
                else if (t[j].type == TokenType::Ident && part == 0)
                    name = std::string(t[j].text);
                else if (t[j].type == TokenType::String && part == 1 && all)
                    separator = std::string(t[j].text);
                else if (t[j].type == TokenType::Ident && part == (all ? 2 : 1))
                    style = asciiLower(t[j].text);
                else if (!isWs(t[j]))
                    return false;
            }
            if (name.empty())
                return false;
            text += '\1' + name + '\2' + style + (all ? '\2' + separator : std::string()) + '\1';
        } else if (isIdent(tok, "open-quote")) {
            text += "\xE2\x80\x9C";
        } else if (isIdent(tok, "close-quote")) {
            text += "\xE2\x80\x9D";
        } else if (isIdent(tok, "no-open-quote") || isIdent(tok, "no-close-quote")) {
        } else {
            return false;
        }
        k = e;
    }
    c.s.content = arenaString(c.arena, text);
    return true;
}

bool fontFamily(Ctx& c, const Token* t, std::size_t n)
{
    std::string out, current;
    auto flush = [&]() {
        if (current.empty())
            return;
        if (!out.empty())
            out += ", ";
        out += current;
        current.clear();
    };
    for (std::size_t k = 0; k < n; ++k) {
        const Token& tok = t[k];
        if (tok.type == TokenType::Comma) {
            flush();
        } else if (tok.type == TokenType::String) {
            current = std::string(tok.text);
            // A generic name in quotes is the name of a font: it keeps the quotes, so that it is not the generic family.
            for (const char* generic : {"serif", "sans-serif", "monospace", "cursive", "fantasy"})
                if (equalsIgnoringCase(tok.text, generic))
                    current = "\"" + current + "\"";
        } else if (tok.type == TokenType::Ident) {
            if (!current.empty())
                current += ' ';
            current += tok.text;
        } else if (!isWs(tok)) {
            return false;
        }
    }
    flush();
    if (out.empty())
        return false;
    c.s.fontFamily = arenaString(c.arena, out);
    return true;
}

bool fontSize(Ctx& c, const Token* t, std::size_t n)
{
    static const float sizes[] = {9, 10, 13, 16, 18, 24, 32, 48};
    int k = keyword(t, n, {"xx-small", "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large", "larger",
                           "smaller", "-webkit-xxx-large"});
    if (k >= 0 && k < 8) {
        c.s.fontSize = sizes[k];
        return true;
    }
    if (k == 8) {
        c.s.fontSize = c.parent.fontSize * 1.2f;
        return true;
    }
    if (k == 9) {
        c.s.fontSize = c.parent.fontSize / 1.2f;
        return true;
    }
    if (k == 10) {
        c.s.fontSize = 48;
        return true;
    }
    Length l;
    if (!length(c, t, n, l, false))
        return false;
    c.s.fontSize = l.resolve(c.parent.fontSize, c.parent.fontSize);
    return true;
}

bool fontWeight(Ctx& c, const Token* t, std::size_t n)
{
    const int p = c.parent.fontWeight;
    switch (keyword(t, n, {"normal", "bold", "bolder", "lighter"})) {
    case 0: c.s.fontWeight = 400; return true;
    case 1: c.s.fontWeight = 700; return true;
    case 2: c.s.fontWeight = std::uint16_t(p < 350 ? 400 : p < 550 ? 700 : 900); return true;
    case 3: c.s.fontWeight = std::uint16_t(p < 550 ? 100 : p < 750 ? 400 : 700); return true;
    default: break;
    }
    double v;
    if (!css::parseNumber(t, n, v) || v < 1 || v > 1000)
        return false;
    c.s.fontWeight = std::uint16_t(v);
    return true;
}

bool lineHeight(Ctx& c, const Token* t, std::size_t n)
{
    if (keyword(t, n, {"normal"}) == 0) {
        c.s.lineHeight = -1;
        c.s.lineHeightFactor = 0;
        return true;
    }
    double v;
    if (n == 1 && t->type == TokenType::Number) {
        if (t->number < 0)
            return false;
        c.s.lineHeightFactor = float(t->number);
        c.s.lineHeight = t->number == 0 ? 0.0f : -1.0f;  // (a factor of 0 is "no factor": 0 is the length 0 then)
        return true;
    }
    if (n >= 1 && t->type == TokenType::Function && css::parseNumber(t, n, v)) {
        c.s.lineHeightFactor = float(v);
        c.s.lineHeight = v == 0 ? 0.0f : -1.0f;
        return true;
    }
    Length l;
    if (!length(c, t, n, l, false))
        return false;
    c.s.lineHeight = l.resolve(c.s.fontSize, 0);
    c.s.lineHeightFactor = 0;
    return true;
}

bool display(Ctx& c, const Token* t, std::size_t n)
{
    Part parts[3];
    std::size_t count = splitValues(t, n, parts, 3);
    if (count == 2) {
        // "inline flex", "block flow-root", "inline flow-root", "list-item block".
        const bool inl = keyword(parts[0].t, parts[0].n, {"inline"}) == 0;
        const bool block = keyword(parts[0].t, parts[0].n, {"block"}) == 0;
        if (!inl && !block)
            return keyword(parts[0].t, parts[0].n, {"list-item"}) == 0 ? (c.s.display = Display::ListItem, true) : false;
        switch (keyword(parts[1].t, parts[1].n, {"flow", "flow-root", "flex", "grid", "table"})) {
        case 0: c.s.display = inl ? Display::Inline : Display::Block; return true;
        case 1: c.s.display = inl ? Display::InlineBlock : Display::FlowRoot; return true;
        case 2: c.s.display = inl ? Display::InlineFlex : Display::Flex; return true;
        case 3: c.s.display = inl ? Display::InlineGrid : Display::Grid; return true;
        case 4: c.s.display = inl ? Display::InlineTable : Display::Table; return true;
        default: return false;
        }
    }
    static const Display map[] = {Display::None, Display::Inline, Display::Block, Display::InlineBlock, Display::ListItem,
                                  Display::Flex, Display::InlineFlex, Display::Grid, Display::InlineGrid, Display::Table,
                                  Display::InlineTable, Display::TableRowGroup, Display::TableHeaderGroup,
                                  Display::TableFooterGroup, Display::TableRow, Display::TableCell, Display::TableColumn,
                                  Display::TableColumnGroup, Display::TableCaption, Display::Contents, Display::FlowRoot,
                                  Display::LineBreak, Display::WordBreakOpportunity, Display::Flex, Display::InlineFlex,
                                  Display::Inline, Display::Inline, Display::Inline, Display::Inline};
    int k = keyword(t, n, {"none", "inline", "block", "inline-block", "list-item", "flex", "inline-flex", "grid",
                           "inline-grid", "table", "inline-table", "table-row-group", "table-header-group",
                           "table-footer-group", "table-row", "table-cell", "table-column", "table-column-group",
                           "table-caption", "contents", "flow-root", "-internal-br", "-internal-wbr", "-webkit-box",
                           "-webkit-inline-box", "ruby", "ruby-text", "ruby-base", "run-in"});
    if (k < 0)
        return false;
    c.s.display = map[k];
    c.s.webkitBox = k == 23 || k == 24;
    return true;
}

ListStyleType listStyleTypeOf(const Token* t, std::size_t n, bool& ok)
{
    ok = true;
    int k = keyword(t, n, {"none", "disc", "circle", "square", "decimal", "decimal-leading-zero", "lower-alpha", "upper-alpha",
                           "lower-roman", "upper-roman", "lower-greek", "disclosure-open", "disclosure-closed",
                           "lower-latin", "upper-latin"});
    if (k == 13)
        return ListStyleType::LowerAlpha;
    if (k == 14)
        return ListStyleType::UpperAlpha;
    if (k >= 0)
        return ListStyleType(k);
    if (n == 1 && t->type == TokenType::Ident)
        return ListStyleType::Decimal;  // the other counter styles
    ok = false;
    return ListStyleType::Disc;
}

/// Apply one longhand. False when the value is not valid for it.
bool apply(PropertyId id, const Token* t, std::size_t n, Ctx& c)
{
    using P = PropertyId;
    ComputedStyle& s = c.s;
    int k;
    switch (id) {
    case P::Display:
        return display(c, t, n);
    case P::Position:
        k = keyword(t, n, {"static", "relative", "absolute", "fixed", "sticky", "-webkit-sticky"});
        if (k < 0)
            return false;
        s.position = k == 5 ? Position::Sticky : Position(k);
        return true;
    case P::Float:
        k = keyword(t, n, {"none", "left", "right", "inline-start", "inline-end"});
        if (k < 0)
            return false;
        s.floating = k == 3 ? FloatType::Left : k == 4 ? FloatType::Right : FloatType(k);
        return true;
    case P::Clear:
        k = keyword(t, n, {"none", "left", "right", "both", "inline-start", "inline-end"});
        if (k < 0)
            return false;
        s.clear = k == 4 ? Clear::Left : k == 5 ? Clear::Right : Clear(k);
        return true;
    case P::BoxSizing:
        k = keyword(t, n, {"content-box", "border-box"});
        if (k < 0)
            return false;
        s.boxSizing = BoxSizing(k);
        return true;
    case P::Visibility:
        k = keyword(t, n, {"visible", "hidden", "collapse"});
        if (k < 0)
            return false;
        s.visibility = Visibility(k);
        return true;
    case P::OverflowX:
    case P::OverflowY:
        k = keyword(t, n, {"visible", "hidden", "clip", "scroll", "auto", "overlay", "-webkit-paged-x", "-webkit-paged-y"});
        if (k < 0)
            return false;
        (id == P::OverflowX ? s.overflowX : s.overflowY) = k >= 5 ? Overflow::Auto : Overflow(k);
        return true;
    case P::ZIndex:
        if (keyword(t, n, {"auto"}) == 0) {
            s.zIndexAuto = true;
            s.zIndex = 0;
            return true;
        }
        if (!integer(t, n, k))
            return false;
        s.zIndexAuto = false;
        s.zIndex = k;
        return true;
    case P::Opacity: {
        double v;
        if (n == 1 && t->type == TokenType::Percentage)
            v = t->number / 100;
        else if (!css::parseNumber(t, n, v))
            return false;
        s.opacity = float(std::clamp(v, 0.0, 1.0));
        return true;
    }
    case P::Top:
    case P::Right:
    case P::Bottom:
    case P::Left: {
        Length l;
        if (keyword(t, n, {"auto"}) != 0 && !length(c, t, n, l))
            return false;
        (id == P::Top ? s.top : id == P::Right ? s.right : id == P::Bottom ? s.bottom : s.left) = l;
        return true;
    }
    case P::Width:
        return sizeLength(c, t, n, s.width, false);
    case P::Height:
        return sizeLength(c, t, n, s.height, false);
    case P::MinWidth:
        return sizeLength(c, t, n, s.minWidth, false);
    case P::MinHeight:
        return sizeLength(c, t, n, s.minHeight, false);
    case P::MaxWidth:
        return sizeLength(c, t, n, s.maxWidth, true) && !(s.maxWidth.isAuto() && keyword(t, n, {"auto"}) == 0);
    case P::MaxHeight:
        return sizeLength(c, t, n, s.maxHeight, true) && !(s.maxHeight.isAuto() && keyword(t, n, {"auto"}) == 0);
    case P::MarginTop:
    case P::MarginRight:
    case P::MarginBottom:
    case P::MarginLeft: {
        Length l;
        if (keyword(t, n, {"auto"}) != 0 && !length(c, t, n, l))
            return false;
        s.margin[int(id) - int(P::MarginTop)] = l;
        return true;
    }
    case P::PaddingTop:
    case P::PaddingRight:
    case P::PaddingBottom:
    case P::PaddingLeft:
        return length(c, t, n, s.padding[int(id) - int(P::PaddingTop)], false);
    case P::BorderTopWidth:
    case P::BorderRightWidth:
    case P::BorderBottomWidth:
    case P::BorderLeftWidth:
        return borderWidth(c, t, n, s.borderWidth[int(id) - int(P::BorderTopWidth)]);
    case P::BorderTopStyle:
    case P::BorderRightStyle:
    case P::BorderBottomStyle:
    case P::BorderLeftStyle:
        return borderStyle(t, n, s.borderStyle[int(id) - int(P::BorderTopStyle)]);
    case P::BorderTopColor:
    case P::BorderRightColor:
    case P::BorderBottomColor:
    case P::BorderLeftColor:
        return color(c, t, n, s.borderColor[int(id) - int(P::BorderTopColor)]);
    case P::BorderTopLeftRadius:
    case P::BorderTopRightRadius:
    case P::BorderBottomRightRadius:
    case P::BorderBottomLeftRadius: {
        Part parts[2];
        std::size_t count = splitValues(t, n, parts, 2);
        if (count < 1 || count > 2)
            return false;
        return length(c, parts[0].t, parts[0].n, s.radius[int(id) - int(P::BorderTopLeftRadius)], false);
    }
    case P::OutlineWidth:
        return borderWidth(c, t, n, s.outlineWidth);
    case P::OutlineStyle:
        return borderStyle(t, n, s.outlineStyle, true);
    case P::OutlineColor:
        if (keyword(t, n, {"invert"}) == 0) {
            s.outlineColor = s.color;
            return true;
        }
        return color(c, t, n, s.outlineColor);
    case P::OutlineOffset: {
        Length l;
        if (!length(c, t, n, l) || l.kind != Length::Fixed)
            return false;
        s.outlineOffset = l.px;
        return true;
    }
    case P::Color: {
        bool current = false;
        Color col;
        if (!css::parseColor(t, n, col, &current, s.dark))
            return false;
        s.color = current ? c.parent.color : col;
        return true;
    }
    case P::BackgroundColor:
        return color(c, t, n, s.backgroundColor);
    case P::BackgroundImage:
        return backgroundImage(c, t, firstLayer(t, n).n, s.backgroundImage) &&
               moreLayers(c, t, n, s.backgroundMore, &MoreLayers::images,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return backgroundImage(c, v, vn, m.image[i]); });
    case P::BackgroundRepeat:
        return repeatValue(t, firstLayer(t, n).n, s.backgroundRepeat) &&
               moreLayers(c, t, n, s.backgroundMore, &MoreLayers::repeats,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return repeatValue(v, vn, m.repeat[i]); });
    case P::BackgroundPositionX:
        return position(c, t, firstLayer(t, n).n, s.backgroundPositionX, false) &&
               moreLayers(c, t, n, s.backgroundMore, &MoreLayers::xs,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return position(c, v, vn, m.x[i], false); });
    case P::BackgroundPositionY:
        return position(c, t, firstLayer(t, n).n, s.backgroundPositionY, true) &&
               moreLayers(c, t, n, s.backgroundMore, &MoreLayers::ys,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return position(c, v, vn, m.y[i], true); });
    case P::BackgroundSize:
        return sizeValue(c, t, firstLayer(t, n).n, s.backgroundSizeKind, s.backgroundSizeW, s.backgroundSizeH) &&
               moreLayers(c, t, n, s.backgroundMore, &MoreLayers::sizes, [&](MoreLayers& m, int i, const Token* v, std::size_t vn) {
                   return sizeValue(c, v, vn, m.sizeKind[i], m.sizeW[i], m.sizeH[i]);
               });
    case P::BackgroundClip:
        k = keyword(t, n, {"border-box", "padding-box", "content-box", "text"});
        if (k < 0)
            return false;
        s.backgroundClip = BackgroundClip(k);
        return true;
    case P::FontFamily:
        return fontFamily(c, t, n);
    case P::FontSize:
        return fontSize(c, t, n);
    case P::FontWeight:
        return fontWeight(c, t, n);
    case P::FontStyle: {
        Part parts[2];
        std::size_t count = splitValues(t, n, parts, 2);
        if (count < 1)
            return false;
        k = keyword(parts[0].t, parts[0].n, {"normal", "italic", "oblique"});
        if (k < 0)
            return false;
        s.italic = k > 0;
        return true;
    }
    case P::FontVariant:
        k = keyword(t, n, {"normal", "small-caps", "none"});
        if (k < 0) {
            // The other variants (numeric, ligatures) are accepted and not kept.
            for (std::size_t i = 0; i < n; ++i)
                if (!isWs(t[i]) && t[i].type != TokenType::Ident)
                    return false;
            return true;
        }
        s.smallCaps = k == 1;
        return true;
    case P::LineHeight:
        return lineHeight(c, t, n);
    case P::TextAlign:
        k = keyword(t, n, {"start", "left", "right", "center", "justify", "end", "-webkit-center", "-internal-center",
                           "-webkit-left", "-webkit-right", "match-parent", "-webkit-auto", "-moz-center"});
        if (k < 0)
            return false;
        s.alignBlocks = k == 6 || k == 7 || k == 12 || (k == 10 && c.parent.alignBlocks);
        if (k <= 5)
            s.textAlign = TextAlign(k);
        else if (k == 6 || k == 7 || k == 12)
            s.textAlign = TextAlign::Center;
        else if (k == 8)
            s.textAlign = TextAlign::Left;
        else if (k == 9)
            s.textAlign = TextAlign::Right;
        else if (k == 10)
            s.textAlign = c.parent.textAlign;
        else
            s.textAlign = TextAlign::Start;
        return true;
    case P::TextDecorationLine: {
        if (keyword(t, n, {"none"}) == 0) {
            s.textDecorationLine = DecorationNone;
            return true;
        }
        std::uint8_t lines = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            int w = keyword(t + i, 1, {"underline", "overline", "line-through", "blink", "spelling-error", "grammar-error"});
            if (w < 0)
                return false;
            if (w <= 2)
                lines |= std::uint8_t(1 << w);
        }
        s.textDecorationLine = lines;
        return true;
    }
    case P::TextDecorationColor: {
        bool current = false;
        if (!color(c, t, n, s.textDecorationColor, &current))
            return false;
        s.textDecorationColorCurrent = current;
        c.decorationColorSet = true;
        return true;
    }
    case P::TextDecorationStyle:
        return keyword(t, n, {"solid", "double", "dotted", "dashed", "wavy"}) >= 0;
    case P::FontSmoothing:
        k = keyword(t, n, {"auto", "subpixel-antialiased", "antialiased", "none"});
        if (k < 0)
            return false;
        s.fontSmoothing = k < 2;
        return true;
    case P::TextTransform:
        k = keyword(t, n, {"none", "uppercase", "lowercase", "capitalize", "full-width"});
        if (k < 0)
            return false;
        s.textTransform = k == 4 ? TextTransform::None : TextTransform(k);
        return true;
    case P::TextIndent: {
        Part parts[3];
        std::size_t count = splitValues(t, n, parts, 3);
        if (count < 1)
            return false;
        return length(c, parts[0].t, parts[0].n, s.textIndent);
    }
    case P::TextOverflow:
        k = keyword(t, n, {"clip", "ellipsis"});
        if (k < 0)
            return false;
        s.textOverflow = TextOverflow(k);
        return true;
    case P::WhiteSpace:
        k = keyword(t, n, {"normal", "pre", "nowrap", "pre-wrap", "pre-line", "break-spaces", "-webkit-nowrap"});
        if (k < 0)
            return false;
        s.whiteSpace = k == 6 ? WhiteSpace::Nowrap : WhiteSpace(k);
        return true;
    case P::WordBreak:
        k = keyword(t, n, {"normal", "break-all", "keep-all", "break-word", "auto-phrase"});
        if (k < 0)
            return false;
        s.wordBreak = k == 3 || k == 4 ? WordBreak::Normal : WordBreak(k);
        if (k == 3)
            s.overflowWrapAnywhere = true;
        return true;
    case P::OverflowWrap:
        k = keyword(t, n, {"normal", "break-word", "anywhere"});
        if (k < 0)
            return false;
        s.overflowWrapAnywhere = k > 0;
        return true;
    case P::LetterSpacing:
    case P::WordSpacing: {
        float& f = id == P::LetterSpacing ? s.letterSpacing : s.wordSpacing;
        if (keyword(t, n, {"normal"}) == 0) {
            f = 0;
            return true;
        }
        Length l;
        if (!length(c, t, n, l))
            return false;
        f = l.resolve(s.fontSize, 0);
        return true;
    }
    case P::VerticalAlign:
        k = keyword(t, n, {"baseline", "sub", "super", "top", "text-top", "middle", "bottom", "text-bottom"});
        if (k >= 0) {
            s.verticalAlign = VerticalAlign(k);
            return true;
        }
        if (!length(c, t, n, s.verticalAlignLength))
            return false;
        s.verticalAlign = VerticalAlign::Length;
        return true;
    case P::ListStyleType: {
        if (n == 1 && t->type == TokenType::String) {
            s.listStyleType = ListStyleType::String;
            s.listStyleString = arenaString(c.arena, t->text);
            return true;
        }
        bool ok;
        s.listStyleType = listStyleTypeOf(t, n, ok);
        return ok;
    }
    case P::ListStylePosition:
        k = keyword(t, n, {"outside", "inside"});
        if (k < 0)
            return false;
        s.listStyleInside = k == 1;
        return true;
    case P::ListStyleImage:
        if (keyword(t, n, {"none"}) == 0) {
            s.listStyleImage = nullptr;
            return true;
        }
        if (!isUrl(t, n))
            return false;
        s.listStyleImage = absoluteUrl(c, urlText(t, n));
        return true;
    case P::FlexDirection:
        k = keyword(t, n, {"row", "row-reverse", "column", "column-reverse"});
        if (k < 0)
            return false;
        s.flexDirection = FlexDirection(k);
        return true;
    case P::FlexWrap:
        k = keyword(t, n, {"nowrap", "wrap", "wrap-reverse"});
        if (k < 0)
            return false;
        s.flexWrap = FlexWrap(k);
        return true;
    case P::FlexGrow:
    case P::FlexShrink: {
        double v;
        if (!css::parseNumber(t, n, v) || v < 0)
            return false;
        (id == P::FlexGrow ? s.flexGrow : s.flexShrink) = float(v);
        return true;
    }
    case P::FlexBasis:
        s.flexBasisContent = false;
        if (keyword(t, n, {"content"}) == 0) {
            s.flexBasis = Length();
            s.flexBasisContent = true;
            return true;
        }
        return sizeLength(c, t, n, s.flexBasis, false);
    case P::Order:
        return integer(t, n, s.order);
    case P::JustifyContent:
        return align(t, n, s.justifyContent);
    case P::AlignItems:
        return align(t, n, s.alignItems);
    case P::AlignSelf:
        return align(t, n, s.alignSelf);
    case P::AlignContent:
        return align(t, n, s.alignContent);
    case P::JustifyItems:
        return align(t, n, s.justifyItems);
    case P::JustifySelf:
        return align(t, n, s.justifySelf);
    case P::RowGap:
    case P::ColumnGap: {
        Length& l = id == P::RowGap ? s.rowGap : s.columnGap;
        if (keyword(t, n, {"normal"}) == 0) {
            l = Length();
            return true;
        }
        return length(c, t, n, l, false);
    }
    case P::GridTemplateColumns:
        return trackList(c, t, n, s.gridColumns);
    case P::GridTemplateRows:
        return trackList(c, t, n, s.gridRows);
    case P::GridAutoColumns:
        return keyword(t, n, {"none"}) != 0 && trackList(c, t, n, s.gridAutoColumns);
    case P::GridAutoRows:
        return keyword(t, n, {"none"}) != 0 && trackList(c, t, n, s.gridAutoRows);
    case P::GridTemplateAreas: {
        if (keyword(t, n, {"none"}) == 0) {
            s.gridAreas = nullptr;
            return true;
        }
        std::string text;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (t[i].type != TokenType::String)
                return false;
            if (!text.empty())
                text += '\n';
            text += t[i].text;
        }
        s.gridAreas = arenaString(c.arena, text);
        return true;
    }
    case P::GridAutoFlow: {
        bool column = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            int w = keyword(t + i, 1, {"row", "column", "dense"});
            if (w < 0)
                return false;
            if (w == 1)
                column = true;
        }
        s.gridAutoFlowColumn = column;
        return true;
    }
    case P::GridColumnStart:
        return gridLine(c, t, n, s.gridColumnStart, &s.gridColumnStartName);
    case P::GridColumnEnd:
        return gridLine(c, t, n, s.gridColumnEnd, &s.gridColumnEndName);
    case P::GridRowStart:
        return gridLine(c, t, n, s.gridRowStart, &s.gridRowStartName);
    case P::GridRowEnd:
        return gridLine(c, t, n, s.gridRowEnd, &s.gridRowEndName);
    case P::Content:
        return content(c, t, n);
    case P::Cursor: {
        // A list of images with a keyword at the end.
        const Token* last = nullptr;
        for (std::size_t i = 0; i < n; ++i)
            if (t[i].type == TokenType::Ident)
                last = t + i;
        if (!last)
            return false;
        k = keyword(last, 1, {"auto", "default", "pointer", "text", "move", "not-allowed", "wait", "crosshair", "help", "grab",
                              "grabbing", "ew-resize", "ns-resize", "none", "progress", "col-resize", "row-resize",
                              "e-resize", "w-resize", "n-resize", "s-resize", "vertical-text", "copy", "alias",
                              "context-menu", "cell", "no-drop", "all-scroll", "zoom-in", "zoom-out", "nesw-resize",
                              "nwse-resize", "ne-resize", "nw-resize", "se-resize", "sw-resize", "hand"});
        if (k < 0)
            return false;
        static const Cursor map[] = {Cursor::Auto, Cursor::Default, Cursor::Pointer, Cursor::Text, Cursor::Move,
                                     Cursor::NotAllowed, Cursor::Wait, Cursor::Crosshair, Cursor::Help, Cursor::Grab,
                                     Cursor::Grabbing, Cursor::ResizeEW, Cursor::ResizeNS, Cursor::None, Cursor::Wait,
                                     Cursor::ResizeEW, Cursor::ResizeNS, Cursor::ResizeEW, Cursor::ResizeEW,
                                     Cursor::ResizeNS, Cursor::ResizeNS, Cursor::Text, Cursor::Default, Cursor::Default,
                                     Cursor::Default, Cursor::Crosshair, Cursor::NotAllowed, Cursor::Move,
                                     Cursor::Default, Cursor::Default, Cursor::Default, Cursor::Default, Cursor::Default,
                                     Cursor::Default, Cursor::Default, Cursor::Default, Cursor::Pointer};
        s.cursor = map[k];
        return true;
    }
    case P::PointerEvents:
        if (n != 1 || t->type != TokenType::Ident)
            return false;
        s.pointerEventsNone = isIdent(*t, "none");
        return true;
    case P::ScrollbarWidth:
        if (n != 1 || !(isIdent(*t, "none") || isIdent(*t, "auto") || isIdent(*t, "thin")))
            return false;
        s.scrollbarsNone = isIdent(*t, "none");
        return true;
    case P::MaskImage: {
        // An image this engine cannot read still masks: nothing of the background shows.
        BackgroundImage image;
        s.masked = keyword(t, n, {"none"}) != 0;
        if (s.masked)
            backgroundImage(c, t, firstLayer(t, n).n, image);
        if (s.masked || s.mask) {
            ownMask(c).image = image;
            // (A layer with an image that this engine cannot read masks nothing more.)
            moreLayers(c, t, n, ownMask(c).more, &MoreLayers::images, [&](MoreLayers& m, int i, const Token* v, std::size_t vn) {
                backgroundImage(c, v, vn, m.image[i]);
                return true;
            });
        }
        return true;
    }
    case P::MaskRepeat: {
        BackgroundRepeat r;
        if (!repeatValue(t, firstLayer(t, n).n, r))
            return false;
        ownMask(c).repeat = r;
        return moreLayers(c, t, n, ownMask(c).more, &MoreLayers::repeats,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return repeatValue(v, vn, m.repeat[i]); });
    }
    case P::MaskSize: {
        BackgroundSizeKind kind;
        Length w, h;
        if (!sizeValue(c, t, firstLayer(t, n).n, kind, w, h))
            return false;
        MaskStyle& m = ownMask(c);
        m.sizeKind = kind;
        m.sizeW = w;
        m.sizeH = h;
        return moreLayers(c, t, n, m.more, &MoreLayers::sizes, [&](MoreLayers& l, int i, const Token* v, std::size_t vn) {
            return sizeValue(c, v, vn, l.sizeKind[i], l.sizeW[i], l.sizeH[i]);
        });
    }
    case P::MaskPositionX:
    case P::MaskPositionY: {
        Length l;
        const bool vertical = id == P::MaskPositionY;
        if (!position(c, t, firstLayer(t, n).n, l, vertical))
            return false;
        (vertical ? ownMask(c).positionY : ownMask(c).positionX) = l;
        return moreLayers(c, t, n, ownMask(c).more, vertical ? &MoreLayers::ys : &MoreLayers::xs,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return position(c, v, vn, (vertical ? m.y : m.x)[i], vertical); });
    }
    case P::MaskClip:
    case P::MaskOrigin: {
        // (fill-box is the content box of an HTML element; stroke-box and view-box its border box. The -webkit- names
        // have border, padding and content.)
        const bool clip = id == P::MaskClip;
        const auto box = [&](const Token* v, std::size_t vn, MaskBox& out) {
            trimSpaces(v, vn);
            static const MaskBox boxes[] = {MaskBox::BorderBox, MaskBox::PaddingBox, MaskBox::ContentBox, MaskBox::ContentBox,
                                            MaskBox::BorderBox, MaskBox::BorderBox,  MaskBox::BorderBox,  MaskBox::PaddingBox,
                                            MaskBox::ContentBox, MaskBox::NoClip};
            const int k = keyword(v, vn, {"border-box", "padding-box", "content-box", "fill-box", "stroke-box", "view-box", "border",
                                          "padding", "content", "no-clip"});
            if (k < 0 || (k == 9 && !clip))
                return false;
            out = boxes[k];
            return true;
        };
        MaskBox first;
        if (!box(t, firstLayer(t, n).n, first))
            return false;
        (clip ? ownMask(c).clip : ownMask(c).origin) = first;
        return moreLayers(c, t, n, ownMask(c).more, clip ? &MoreLayers::clips : &MoreLayers::origins,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return box(v, vn, (clip ? m.clip : m.origin)[i]); });
    }
    case P::MaskComposite: {
        // (The -webkit- names: source-over, source-out, source-in, xor.)
        const auto composite = [&](const Token* v, std::size_t vn, MaskComposite& out) {
            trimSpaces(v, vn);
            const int k = keyword(v, vn, {"add", "subtract", "intersect", "exclude", "source-over", "source-out", "source-in", "xor"});
            if (k < 0)
                return false;
            out = MaskComposite(k % 4);
            return true;
        };
        MaskComposite first;
        if (!composite(t, firstLayer(t, n).n, first))
            return false;
        ownMask(c).composite = first;
        return moreLayers(c, t, n, ownMask(c).more, &MoreLayers::composites,
                          [&](MoreLayers& m, int i, const Token* v, std::size_t vn) { return composite(v, vn, m.composite[i]); });
    }
    case P::BoxShadow:
        return shadow(c, t, n, s.boxShadow, true);
    case P::TextShadow:
        return shadow(c, t, n, s.textShadow, false);
    case P::Transform:
        return transform(c, t, n, s.transform);
    case P::Translate: return individualTransform(c, id, t, n, s.translate);
    case P::Rotate: return individualTransform(c, id, t, n, s.rotate);
    case P::Scale: return individualTransform(c, id, t, n, s.scale);
    case P::TransformOrigin:
#if WEBKIT_WITH_TRANSFORMS_3D
        return transformOrigin(c, t, n, s.transformOriginX, s.transformOriginY, &s.transformOriginZ);
    case P::Perspective: {
        Length d;
        if (keyword(t, n, {"none"}) == 0)
            s.perspective = -1;
        else if (length(c, t, n, d) && !d.hasPercent() && d.kind == Length::Fixed && d.px >= 0)
            s.perspective = d.px;
        else
            return false;
        return true;
    }
    case P::PerspectiveOrigin: return transformOrigin(c, t, n, s.perspectiveOriginX, s.perspectiveOriginY);
    case P::TransformStyle:
        k = keyword(t, n, {"flat", "preserve-3d"});
        if (k < 0)
            return false;
        s.preserve3d = k == 1;
        return true;
    case P::BackfaceVisibility:
        k = keyword(t, n, {"visible", "hidden"});
        if (k < 0)
            return false;
        s.backfaceHidden = k == 1;
        return true;
#else
        return transformOrigin(c, t, n, s.transformOriginX, s.transformOriginY);
#endif
    case P::BorderCollapse:
        k = keyword(t, n, {"separate", "collapse"});
        if (k < 0)
            return false;
        s.borderCollapse = k == 1;
        return true;
    case P::BorderSpacing: {
        Part parts[2];
        std::size_t count = splitValues(t, n, parts, 2);
        if (count < 1 || count > 2)
            return false;
        Length h, v;
        if (!length(c, parts[0].t, parts[0].n, h, false) || h.kind != Length::Fixed)
            return false;
        v = h;
        if (count == 2 && (!length(c, parts[1].t, parts[1].n, v, false) || v.kind != Length::Fixed))
            return false;
        s.borderSpacingH = h.px;
        s.borderSpacingV = v.px;
        return true;
    }
    case P::TableLayout:
        k = keyword(t, n, {"auto", "fixed"});
        if (k < 0)
            return false;
        s.tableLayoutFixed = k == 1;
        return true;
    case P::CaptionSide:
        k = keyword(t, n, {"top", "bottom"});
        if (k < 0)
            return false;
        s.captionBottom = k == 1;
        return true;
    case P::ObjectFit:
        k = keyword(t, n, {"fill", "contain", "cover", "none", "scale-down"});
        if (k < 0)
            return false;
        s.objectFit = ObjectFit(k);
        return true;
    case P::AnimationName:
    case P::AnimationFillMode:
    case P::AnimationIterationCount: {
        // A comma list of one token each.
        std::string list;
        bool item = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (t[i].type == TokenType::Comma) {
                if (!item)
                    return false;
                list += ',';
                item = false;
                continue;
            }
            if (item)
                return false;
            if (id == P::AnimationName) {
                if ((t[i].type != TokenType::Ident && t[i].type != TokenType::String) || (t[i].type == TokenType::Ident && isCssWide(t + i, 1)))
                    return false;
                list += t[i].text;
            } else if (id == P::AnimationFillMode) {
                if (keyword(t + i, 1, {"none", "forwards", "backwards", "both"}) < 0)
                    return false;
                list += asciiLower(t[i].text);
            } else if (isIdent(t[i], "infinite")) {
                list += "infinite";
            } else if (t[i].type == TokenType::Number && t[i].number >= 0) {
                list += formatNumber(t[i].number);
            } else {
                return false;
            }
            item = true;
        }
        if (!item)
            return false;
        (id == P::AnimationName ? s.animationName : id == P::AnimationFillMode ? s.animationFillMode : s.animationIterationCount) =
            arenaString(c.arena, list);
        return true;
    }
    case P::AnimationDuration:
    case P::AnimationDelay:
    case P::AnimationTimingFunction:
    case P::AnimationDirection:
    case P::AnimationPlayState:
    case P::TransitionProperty:
    case P::TransitionDuration:
    case P::TransitionDelay:
    case P::TransitionTimingFunction: {
        // Kept as text; what runs the animations reads it.
        const bool time = id == P::AnimationDuration || id == P::AnimationDelay || id == P::TransitionDuration || id == P::TransitionDelay;
        bool any = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]) || t[i].type == TokenType::Comma)
                continue;
            if (time && t[i].type == TokenType::Function && isIdent(t[i], "calc") == false && asciiLower(t[i].text) == "calc") {
                i = css::valueEnd(t, i, n) - 1;  // (a calc() of times: what runs the animations works it out)
                any = true;
                continue;
            }
            if (time && !(t[i].type == TokenType::Dimension && (t[i].unit == css::Unit::S || t[i].unit == css::Unit::Ms)) &&
                !(t[i].type == TokenType::Number && t[i].number == 0))
                return false;
            any = true;
        }
        if (!any)
            return false;
        std::string text;
        css::serializeTokens(t, n, text);
        const char* v = arenaString(c.arena, asciiLower(text));
        switch (id) {
        case P::AnimationDuration: s.animationDuration = v; break;
        case P::AnimationDelay: s.animationDelay = v; break;
        case P::AnimationTimingFunction: s.animationTiming = v; break;
        case P::AnimationDirection: s.animationDirection = v; break;
        case P::AnimationPlayState: s.animationPlayState = v; break;
        case P::TransitionProperty: s.transitionProperty = v; break;
        case P::TransitionDuration: s.transitionDuration = v; break;
        case P::TransitionDelay: s.transitionDelay = v; break;
        default: s.transitionTiming = v; break;
        }
        return true;
    }
    case P::ContainerType:
        k = keyword(t, n, {"normal", "size", "inline-size"});
        if (k < 0)
            return false;
        s.containerType = ContainerType(k);
        return true;
    case P::ContainerName: {
        if (keyword(t, n, {"none"}) == 0) {
            s.containerName = nullptr;
            return true;
        }
        std::string names = " ";
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (t[i].type != TokenType::Ident || isCssWide(t + i, 1) || isIdent(t[i], "none") || isIdent(t[i], "and") ||
                isIdent(t[i], "or") || isIdent(t[i], "not"))
                return false;
            names += t[i].text;
            names += ' ';
        }
        s.containerName = arenaString(c.arena, names);
        return true;
    }
    case P::AspectRatio: {
        if (keyword(t, n, {"auto"}) == 0) {
            s.aspectRatio = 0;
            return true;
        }
        Part parts[4];
        std::size_t count = splitValues(t, n, parts, 4);
        double a = 0, b = 1;
        std::size_t i = 0;
        if (i < count && keyword(parts[i].t, parts[i].n, {"auto"}) == 0)
            ++i;
        if (i >= count || !css::parseNumber(parts[i].t, parts[i].n, a))
            return false;
        ++i;
        if (i < count && parts[i].t->type == TokenType::Delim && parts[i].t->delim == '/') {
            if (i + 1 >= count || !css::parseNumber(parts[i + 1].t, parts[i + 1].n, b) || b <= 0)
                return false;
        }
        s.aspectRatio = a > 0 ? float(a / b) : 0;
        return true;
    }
    case P::Direction:
        k = keyword(t, n, {"ltr", "rtl"});
        if (k < 0)
            return false;
        s.rtl = k == 1;
        return true;
    case P::UserSelect:
        if (n != 1 || t->type != TokenType::Ident)
            return false;
        s.userSelectNone = isIdent(*t, "none");
        return true;
    case P::WebkitLineClamp:
        if (keyword(t, n, {"none"}) == 0) {
            s.lineClamp = 0;
            return true;
        }
        if (!integer(t, n, k) || k < 1)
            return false;
        s.lineClamp = std::uint8_t(std::min(k, 255));
        return true;
    case P::TextRendering: {
        const int k = keyword(t, n, {"auto", "optimizespeed", "optimizelegibility", "geometricprecision"});
        if (k < 0)
            return false;
        s.textRendering = std::uint8_t(k);
        s.font = nullptr;
        return true;
    }
    case P::FontSizeAdjust: {
        double v = 0;
        if (n != 1 || !(isIdent(t[0], "none") || (css::parseNumber(t, n, v) && v >= 0)))
            return false;
        s.fontSizeAdjust = float(v);
        s.font = nullptr;
        return true;
    }
    case P::FontKerning:
        if (n != 1 || !(isIdent(t[0], "auto") || isIdent(t[0], "normal") || isIdent(t[0], "none")))
            return false;
        s.fontKerningNone = isIdent(t[0], "none");
        s.font = nullptr;
        return true;
    case P::FontOpticalSizing:
        k = keyword(t, n, {"auto", "none"});
        if (k < 0)
            return false;
        s.fontOpticalSizingNone = k == 1;
        s.font = nullptr;
        return true;
    case P::FontVariantAlternates: {
        // normal, historical-forms, or functions with names of @font-feature-values: kept as text; the features come
        // when the font family is known (see finish()).
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (t[i].type == TokenType::Function) {
                const std::size_t e = css::valueEnd(t, i, n);
                std::string names;
                for (std::size_t j = i + 1; j + 1 < e; ++j)
                    if (t[j].type == TokenType::Ident)
                        names += (names.empty() ? "" : ", ") + std::string(t[j].text);
                    else if (!isWs(t[j]) && t[j].type != TokenType::Comma)
                        return false;
                if (names.empty())
                    return false;
                out += (out.empty() ? "" : " ") + asciiLower(t[i].text) + "(" + names + ")";
                i = e - 1;
            } else if (isIdent(t[i], "historical-forms")) {
                out += (out.empty() ? "" : " ") + std::string("historical-forms");
            } else if (!(n == 1 && isIdent(t[i], "normal"))) {
                return false;
            }
        }
        s.fontAlternatesText = out.empty() ? nullptr : arenaString(c.arena, out);
        return true;
    }
    case P::FontVariantNumeric: {
        // normal, or keywords: kept as the OpenType features they turn on.
        static const std::pair<const char*, const char*> kFeatures[] = {
            {"lining-nums", "lnum"}, {"oldstyle-nums", "onum"}, {"proportional-nums", "pnum"}, {"tabular-nums", "tnum"},
            {"diagonal-fractions", "frac"}, {"stacked-fractions", "afrc"}, {"ordinal", "ordn"}, {"slashed-zero", "zero"}};
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            const char* tag = nullptr;
            for (const auto& f : kFeatures)
                if (isIdent(t[i], f.first))
                    tag = f.second;
            if (!tag && !(n == 1 && isIdent(t[i], "normal")))
                return false;
            if (tag)
                out += (out.empty() ? "" : ",") + std::string(tag) + "=1";
        }
        s.fontVariantNumeric = out.empty() ? nullptr : arenaString(c.arena, out);
        s.font = nullptr;
        return true;
    }
    case P::FontVariationSettings: {
        // normal, or a list of "tag" number: kept as @tag=value,@tag=value.
        std::string out;
        bool expectTag = true;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (expectTag) {
                if (out.empty() && isIdent(t[i], "normal"))
                    continue;
                if (t[i].type != TokenType::String || t[i].text.size() != 4)
                    return false;
                out += (out.empty() ? "@" : ",@") + std::string(t[i].text) + "=";
                expectTag = false;
            } else if (t[i].type == TokenType::Number && out.back() == '=') {
                out += formatNumber(t[i].number);
            } else if (t[i].type == TokenType::Comma && out.back() != '=') {
                expectTag = true;
            } else {
                return false;
            }
        }
        if (!out.empty() && out.back() == '=')
            return false;
        s.fontVariations = out.empty() ? nullptr : arenaString(c.arena, out);
        s.font = nullptr;
        return true;
    }
    case P::FontFeatureSettings: {
        // normal, or a list of "tag" [on | off | integer]: kept as tag=value,tag=value.
        std::string out;
        bool expectTag = true;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (expectTag) {
                if (out.empty() && isIdent(t[i], "normal"))
                    continue;
                if (t[i].type != TokenType::String || t[i].text.size() != 4)
                    return false;
                out += (out.empty() ? "" : ",") + std::string(t[i].text) + "=1";
                expectTag = false;
            } else if (t[i].type == TokenType::Comma) {
                expectTag = true;
            } else if (isIdent(t[i], "off")) {
                out.back() = '0';
            } else if (t[i].type == TokenType::Number) {
                out.pop_back();
                out += std::to_string(int(t[i].number));
            } else if (!isIdent(t[i], "on")) {
                return false;
            }
        }
        s.fontFeatures = out.empty() ? nullptr : arenaString(c.arena, out);
        s.font = nullptr;
        return true;
    }
    case P::TextBoxTrim:
        if ((k = keyword(t, n, {"none", "trim-start", "trim-end", "trim-both"})) < 0)
            return false;
        s.textBoxTrim = std::uint8_t(k);
        return true;
    case P::TextBoxEdge: {
        // auto, or the top edge and then the bottom edge (the text when it is not there).
        int over = -1, under = -1;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (over < 0) {
                over = isIdent(t[i], "auto") ? 0 : isIdent(t[i], "cap") ? 1 : isIdent(t[i], "ex") ? 2 : isIdent(t[i], "text") ? 3 : -1;
                if (over < 0)
                    return false;
                under = isIdent(t[i], "auto") ? -2 : -1;
            } else if (under == -1) {
                under = isIdent(t[i], "text") ? 0 : isIdent(t[i], "alphabetic") ? 1 : -1;
                if (under < 0)
                    return false;
            } else {
                return false;
            }
        }
        if (over < 0)
            return false;
        s.textBoxEdgeOver = std::uint8_t(over);
        s.textBoxEdgeUnder = std::uint8_t(std::max(under, 0));
        return true;
    }
    case P::TabSize: {
        double v;
        if (css::parseNumber(t, n, v) && v >= 0) {
            s.tabSize = float(v);
            return true;
        }
        Length l;
        if (!length(c, t, n, l, false) || l.kind != Length::Fixed)
            return false;
        s.tabSize = l.px / std::max(1.f, s.fontSize * 0.5f);
        return true;
    }
#if WEBKIT_WITH_FILTERS
    case P::Filter:
        if (!filterList(c, t, n, s.filter))
            return false;
        s.hasFilterOrClip = keyword(t, n, {"none"}) != 0;
#if WEBKIT_WITH_CLIP_PATH
        s.hasFilterOrClip = s.hasFilterOrClip || s.clipPath;
#endif
        return true;
#if !defined(__APPLE__)
    case P::BackdropFilter:
        if (!filterList(c, t, n, s.backdropFilter))
            return false;
        s.hasFilterOrClip = s.hasFilterOrClip || s.backdropFilter;
        return true;
#endif
#else
    case P::Filter:
#endif
#if WEBKIT_WITH_CLIP_PATH
#if !WEBKIT_WITH_FILTERS
        s.hasFilterOrClip = keyword(t, n, {"none"}) != 0 || s.clipPath;
        return true;
#endif
    case P::ClipPath:
        if (!clipPath(c, t, n, s.clipPath))
            return false;
        s.hasFilterOrClip = s.hasFilterOrClip || keyword(t, n, {"none"}) != 0;
        return true;
#else
    case P::ClipPath:
        s.hasFilterOrClip = keyword(t, n, {"none"}) != 0;
        return true;
#endif
    case P::Clip: {
        // Only a rect() without an area counts (the usual way to hide a box from view but not from a screen reader).
        s.clipEmpty = false;
        if (n < 2 || t[0].type != TokenType::Function)
            return keyword(t, n, {"auto"}) == 0;
        float v[4];
        int count = 0;
        for (std::size_t k = 1; k < n && count < 4; ++k) {
            Length l;
            if (t[k].type == TokenType::Comma || t[k].type == TokenType::Whitespace || t[k].type == TokenType::RightParen)
                continue;
            if (!length(c, t + k, 1, l) || l.kind != Length::Fixed)
                return keyword(t + k, 1, {"auto"}) == 0;
            v[count++] = l.px;
        }
        s.clipEmpty = count == 4 && (v[1] <= v[3] || v[2] <= v[0]);
        return true;
    }
    case P::CounterReset:
        return counterList(c, t, n, 0, s.counterReset);
    case P::CounterIncrement:
        return counterList(c, t, n, 1, s.counterIncrement);
    case P::CounterSet:
        return counterList(c, t, n, 0, s.counterSet);
    case P::Appearance:
        s.appearanceNone = keyword(t, n, {"none"}) == 0;
        s.appearanceTextfield = keyword(t, n, {"textfield"}) == 0;
        return true;
    case P::ColorScheme: {
        // normal, or light and dark in the order of preference (only: the page's choice stays).
        std::uint8_t bits = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (isWs(t[i]))
                continue;
            if (t[i].type != TokenType::Ident)
                return false;
            if (isIdent(t[i], "light"))
                bits |= 1;
            else if (isIdent(t[i], "dark"))
                bits |= 2;
        }
        s.colorScheme = bits;
        return true;
    }
    case P::Quotes:
    case P::Resize:
    case P::ColumnCount:
    case P::Isolation:
    case P::Contain:
    case P::ContentVisibility:
    case P::AccentColor:
    case P::CaretColor:
    case P::Hyphens:
        return true;  // accepted, not used
    case P::Fill:
    case P::Stroke:
    case P::StopColor: {
        SvgPaint paint;
        if (!svgPaint(c, t, n, paint) || (id == P::StopColor && paint.kind == SvgPaint::Url))
            return false;
        SvgStyle& svg = ownSvg(c);
        (id == P::Fill ? svg.fill : id == P::Stroke ? svg.stroke : svg.stopColor) = paint;
        return true;
    }
    case P::StrokeWidth: {
        double v;
        Length l;
        if (css::parseNumber(t, n, v) && v >= 0) {
            ownSvg(c).strokeWidth = float(v);
            ownSvg(c).strokeWidthPercent = false;
            return true;
        }
        if (!length(c, t, n, l, false) || (l.kind != Length::Fixed && l.kind != Length::Percent))
            return false;
        ownSvg(c).strokeWidth = l.kind == Length::Percent ? l.percent : l.px;
        ownSvg(c).strokeWidthPercent = l.kind == Length::Percent;
        return true;
    }
    case P::FillOpacity:
    case P::StrokeOpacity:
    case P::StopOpacity: {
        float v;
        if (!unitFraction(t, n, v))
            return false;
        SvgStyle& svg = ownSvg(c);
        (id == P::FillOpacity ? svg.fillOpacity : id == P::StrokeOpacity ? svg.strokeOpacity : svg.stopOpacity) = v;
        return true;
    }
    case P::FillRule:
        k = keyword(t, n, {"nonzero", "evenodd"});
        if (k < 0)
            return false;
        ownSvg(c).fillEvenOdd = k == 1;
        return true;
    case P::StrokeLinecap:
        k = keyword(t, n, {"butt", "round", "square"});
        if (k < 0)
            return false;
        ownSvg(c).lineCap = std::uint8_t(k);
        return true;
    case P::StrokeLinejoin:
        k = keyword(t, n, {"miter", "round", "bevel", "miter-clip", "arcs"});
        if (k < 0)
            return false;
        ownSvg(c).lineJoin = std::uint8_t(k > 2 ? 0 : k);
        return true;
    case P::StrokeDasharray: {
        // Lengths (numbers are px) with commas or spaces between them. More than six: the stroke stays solid.
        float list[6];
        std::size_t count = 0;
        float sum = 0;
        if (keyword(t, n, {"none"}) != 0) {
            for (std::size_t i = 0; i < n; ++i) {
                if (t[i].type == TokenType::Whitespace || t[i].type == TokenType::Comma)
                    continue;
                Length l;
                double v;
                if (css::parseNumber(t + i, 1, v))
                    l = Length::fixed(float(v));
                else if (!length(c, t + i, 1, l, false) || l.kind != Length::Fixed)
                    return false;
                if (l.px < 0)
                    return false;
                if (count < 6)
                    list[count] = l.px;
                ++count;
                sum += l.px;
            }
            if (count == 0)
                return false;
        }
        SvgStyle& svg = ownSvg(c);
        svg.dashCount = count > 6 || sum <= 0 ? 0 : std::uint8_t(count);
        std::copy(list, list + svg.dashCount, svg.dashes);
        return true;
    }
    case P::StrokeDashoffset: {
        double v;
        Length l;
        if (css::parseNumber(t, n, v))
            l = Length::fixed(float(v));
        else if (!length(c, t, n, l) || l.kind != Length::Fixed)
            return false;
        ownSvg(c).dashOffset = l.px;
        return true;
    }
    case P::TextAnchor:
        k = keyword(t, n, {"start", "middle", "end"});
        if (k < 0)
            return false;
        ownSvg(c).textAnchor = std::uint8_t(k);
        return true;
    case P::DominantBaseline: {
        k = keyword(t, n, {"auto", "middle", "central", "hanging", "text-before-edge", "text-after-edge", "alphabetic",
                           "ideographic", "mathematical", "text-top", "text-bottom"});
        if (k < 0)
            return false;
        static const std::uint8_t kind[] = {0, 1, 2, 3, 4, 5, 0, 5, 2, 4, 5};
        ownSvg(c).dominantBaseline = kind[k];
        return true;
    }
    case P::VectorEffect:
        k = keyword(t, n, {"none", "non-scaling-stroke"});
        if (k < 0)
            return false;
        s.nonScalingStroke = k == 1;
        return true;
    default:
        return false;
    }
}

/// Copy the list of one property of the image layers after the first one (0: image, 1: repeat, 2: x, 3: y, 4: size,
/// 5: clip, 6: origin, 7: composite).
void copyLayerList(mem::Arena& arena, const MoreLayers*& to, const MoreLayers* from, int list)
{
    static const MoreLayers none{};
    if (!to && !from)
        return;
    auto* m = arena.create<MoreLayers>(to ? *to : none);
    const MoreLayers& f = from ? *from : none;
    switch (list) {
    case 0: m->images = f.images, std::copy(f.image, f.image + MoreLayers::kMax, m->image); break;
    case 1: m->repeats = f.repeats, std::copy(f.repeat, f.repeat + MoreLayers::kMax, m->repeat); break;
    case 2: m->xs = f.xs, std::copy(f.x, f.x + MoreLayers::kMax, m->x); break;
    case 3: m->ys = f.ys, std::copy(f.y, f.y + MoreLayers::kMax, m->y); break;
    case 5: m->clips = f.clips, std::copy(f.clip, f.clip + MoreLayers::kMax, m->clip); break;
    case 6: m->origins = f.origins, std::copy(f.origin, f.origin + MoreLayers::kMax, m->origin); break;
    case 7: m->composites = f.composites, std::copy(f.composite, f.composite + MoreLayers::kMax, m->composite); break;
    default:
        m->sizes = f.sizes;
        std::copy(f.sizeKind, f.sizeKind + MoreLayers::kMax, m->sizeKind);
        std::copy(f.sizeW, f.sizeW + MoreLayers::kMax, m->sizeW);
        std::copy(f.sizeH, f.sizeH + MoreLayers::kMax, m->sizeH);
        break;
    }
    to = m;
}

/// Copy one property's computed value (for inherit and initial). The arena holds a mask that changes.
void copyProperty(PropertyId id, ComputedStyle& d, const ComputedStyle& s, mem::Arena& arena)
{
    using P = PropertyId;
    if (id == P::MaskImage || id == P::MaskRepeat || id == P::MaskSize || id == P::MaskPositionX || id == P::MaskPositionY ||
        id == P::MaskClip || id == P::MaskOrigin || id == P::MaskComposite) {
        // One field of the mask (a shorthand sets some of them to initial and others to values).
        static const MaskStyle none;
        const MaskStyle& from = s.mask ? *s.mask : none;
        auto* m = arena.create<MaskStyle>(d.mask ? *d.mask : none);
        switch (id) {
        case P::MaskImage: m->image = from.image, d.masked = s.masked; break;
        case P::MaskRepeat: m->repeat = from.repeat; break;
        case P::MaskSize: m->sizeKind = from.sizeKind, m->sizeW = from.sizeW, m->sizeH = from.sizeH; break;
        case P::MaskPositionX: m->positionX = from.positionX; break;
        case P::MaskClip: m->clip = from.clip; break;
        case P::MaskOrigin: m->origin = from.origin; break;
        case P::MaskComposite: m->composite = from.composite; break;
        default: m->positionY = from.positionY; break;
        }
        copyLayerList(arena, m->more, from.more,
                      id == P::MaskImage ? 0 : id == P::MaskRepeat ? 1 : id == P::MaskPositionX ? 2 : id == P::MaskPositionY ? 3
                      : id == P::MaskClip ? 5 : id == P::MaskOrigin ? 6 : id == P::MaskComposite ? 7 : 4);
        d.mask = m;
        return;
    }
    switch (id) {
    case P::Display: d.display = s.display, d.webkitBox = s.webkitBox; break;
    case P::Position: d.position = s.position; break;
    case P::Float: d.floating = s.floating; break;
    case P::Clear: d.clear = s.clear; break;
    case P::BoxSizing: d.boxSizing = s.boxSizing; break;
    case P::Visibility: d.visibility = s.visibility; break;
    case P::OverflowX: d.overflowX = s.overflowX; break;
    case P::OverflowY: d.overflowY = s.overflowY; break;
    case P::ZIndex: d.zIndex = s.zIndex, d.zIndexAuto = s.zIndexAuto; break;
    case P::Opacity: d.opacity = s.opacity; break;
    case P::Top: d.top = s.top; break;
    case P::Right: d.right = s.right; break;
    case P::Bottom: d.bottom = s.bottom; break;
    case P::Left: d.left = s.left; break;
    case P::Width: d.width = s.width; break;
    case P::Height: d.height = s.height; break;
    case P::MinWidth: d.minWidth = s.minWidth; break;
    case P::MinHeight: d.minHeight = s.minHeight; break;
    case P::MaxWidth: d.maxWidth = s.maxWidth; break;
    case P::MaxHeight: d.maxHeight = s.maxHeight; break;
    case P::MarginTop:
    case P::MarginRight:
    case P::MarginBottom:
    case P::MarginLeft: d.margin[int(id) - int(P::MarginTop)] = s.margin[int(id) - int(P::MarginTop)]; break;
    case P::PaddingTop:
    case P::PaddingRight:
    case P::PaddingBottom:
    case P::PaddingLeft: d.padding[int(id) - int(P::PaddingTop)] = s.padding[int(id) - int(P::PaddingTop)]; break;
    case P::BorderTopWidth:
    case P::BorderRightWidth:
    case P::BorderBottomWidth:
    case P::BorderLeftWidth:
        d.borderWidth[int(id) - int(P::BorderTopWidth)] = s.borderWidth[int(id) - int(P::BorderTopWidth)];
        break;
    case P::BorderTopStyle:
    case P::BorderRightStyle:
    case P::BorderBottomStyle:
    case P::BorderLeftStyle:
        d.borderStyle[int(id) - int(P::BorderTopStyle)] = s.borderStyle[int(id) - int(P::BorderTopStyle)];
        break;
    case P::BorderTopColor:
    case P::BorderRightColor:
    case P::BorderBottomColor:
    case P::BorderLeftColor:
        d.borderColor[int(id) - int(P::BorderTopColor)] = s.borderColor[int(id) - int(P::BorderTopColor)];
        break;
    case P::BorderTopLeftRadius:
    case P::BorderTopRightRadius:
    case P::BorderBottomRightRadius:
    case P::BorderBottomLeftRadius:
        d.radius[int(id) - int(P::BorderTopLeftRadius)] = s.radius[int(id) - int(P::BorderTopLeftRadius)];
        break;
    case P::OutlineWidth: d.outlineWidth = s.outlineWidth; break;
    case P::OutlineStyle: d.outlineStyle = s.outlineStyle; break;
    case P::OutlineColor: d.outlineColor = s.outlineColor; break;
    case P::OutlineOffset: d.outlineOffset = s.outlineOffset; break;
    case P::Color: d.color = s.color; break;
    case P::BackgroundColor: d.backgroundColor = s.backgroundColor; break;
    case P::BackgroundImage:
        d.backgroundImage = s.backgroundImage;
        copyLayerList(arena, d.backgroundMore, s.backgroundMore, 0);
        break;
    case P::BackgroundRepeat:
        d.backgroundRepeat = s.backgroundRepeat;
        copyLayerList(arena, d.backgroundMore, s.backgroundMore, 1);
        break;
    case P::BackgroundPositionX:
        d.backgroundPositionX = s.backgroundPositionX;
        copyLayerList(arena, d.backgroundMore, s.backgroundMore, 2);
        break;
    case P::BackgroundPositionY:
        d.backgroundPositionY = s.backgroundPositionY;
        copyLayerList(arena, d.backgroundMore, s.backgroundMore, 3);
        break;
    case P::BackgroundSize:
        d.backgroundSizeKind = s.backgroundSizeKind, d.backgroundSizeW = s.backgroundSizeW, d.backgroundSizeH = s.backgroundSizeH;
        copyLayerList(arena, d.backgroundMore, s.backgroundMore, 4);
        break;
    case P::BackgroundClip: d.backgroundClip = s.backgroundClip; break;
    case P::FontFamily: d.fontFamily = s.fontFamily; break;
    case P::FontSize: d.fontSize = s.fontSize; break;
    case P::FontWeight: d.fontWeight = s.fontWeight; break;
    case P::FontStyle: d.italic = s.italic; break;
    case P::FontVariant: d.smallCaps = s.smallCaps; break;
    case P::LineHeight: d.lineHeight = s.lineHeight, d.lineHeightFactor = s.lineHeightFactor; break;
    case P::TextAlign:
        d.textAlign = s.textAlign;
        d.alignBlocks = s.alignBlocks;
        break;
    case P::TextDecorationLine: d.textDecorationLine = s.textDecorationLine; break;
    case P::TextDecorationColor:
        d.textDecorationColor = s.textDecorationColor, d.textDecorationColorCurrent = s.textDecorationColorCurrent;
        break;
    case P::TextTransform: d.textTransform = s.textTransform; break;
    case P::FontSmoothing: d.fontSmoothing = s.fontSmoothing; break;
    case P::TextIndent: d.textIndent = s.textIndent; break;
    case P::TextOverflow: d.textOverflow = s.textOverflow; break;
    case P::WhiteSpace: d.whiteSpace = s.whiteSpace; break;
    case P::WordBreak: d.wordBreak = s.wordBreak; break;
    case P::OverflowWrap: d.overflowWrapAnywhere = s.overflowWrapAnywhere; break;
    case P::LetterSpacing: d.letterSpacing = s.letterSpacing; break;
    case P::WordSpacing: d.wordSpacing = s.wordSpacing; break;
    case P::VerticalAlign: d.verticalAlign = s.verticalAlign, d.verticalAlignLength = s.verticalAlignLength; break;
    case P::ListStyleType: d.listStyleType = s.listStyleType, d.listStyleString = s.listStyleString; break;
    case P::ListStylePosition: d.listStyleInside = s.listStyleInside; break;
    case P::ListStyleImage: d.listStyleImage = s.listStyleImage; break;
    case P::FlexDirection: d.flexDirection = s.flexDirection; break;
    case P::FlexWrap: d.flexWrap = s.flexWrap; break;
    case P::FlexGrow: d.flexGrow = s.flexGrow; break;
    case P::FlexShrink: d.flexShrink = s.flexShrink; break;
    case P::FlexBasis: d.flexBasis = s.flexBasis, d.flexBasisContent = s.flexBasisContent; break;
    case P::Order: d.order = s.order; break;
    case P::JustifyContent: d.justifyContent = s.justifyContent; break;
    case P::AlignItems: d.alignItems = s.alignItems; break;
    case P::AlignSelf: d.alignSelf = s.alignSelf; break;
    case P::AlignContent: d.alignContent = s.alignContent; break;
    case P::JustifyItems: d.justifyItems = s.justifyItems; break;
    case P::JustifySelf: d.justifySelf = s.justifySelf; break;
    case P::RowGap: d.rowGap = s.rowGap; break;
    case P::ColumnGap: d.columnGap = s.columnGap; break;
    case P::GridTemplateColumns: d.gridColumns = s.gridColumns; break;
    case P::GridTemplateRows: d.gridRows = s.gridRows; break;
    case P::GridTemplateAreas: d.gridAreas = s.gridAreas; break;
    case P::GridAutoFlow: d.gridAutoFlowColumn = s.gridAutoFlowColumn; break;
    case P::GridAutoColumns: d.gridAutoColumns = s.gridAutoColumns; break;
    case P::GridAutoRows: d.gridAutoRows = s.gridAutoRows; break;
    case P::GridColumnStart: d.gridColumnStart = s.gridColumnStart, d.gridColumnStartName = s.gridColumnStartName; break;
    case P::GridColumnEnd: d.gridColumnEnd = s.gridColumnEnd, d.gridColumnEndName = s.gridColumnEndName; break;
    case P::GridRowStart: d.gridRowStart = s.gridRowStart, d.gridRowStartName = s.gridRowStartName; break;
    case P::GridRowEnd: d.gridRowEnd = s.gridRowEnd, d.gridRowEndName = s.gridRowEndName; break;
    case P::Content: d.content = s.content, d.contentImage = s.contentImage; break;
    case P::CounterReset: d.counterReset = s.counterReset; break;
    case P::CounterIncrement: d.counterIncrement = s.counterIncrement; break;
    case P::CounterSet: d.counterSet = s.counterSet; break;
    case P::Cursor: d.cursor = s.cursor; break;
    case P::PointerEvents: d.pointerEventsNone = s.pointerEventsNone; break;
    case P::ScrollbarWidth: d.scrollbarsNone = s.scrollbarsNone; break;
    case P::VectorEffect: d.nonScalingStroke = s.nonScalingStroke; break;
    case P::Fill:
    case P::Stroke:
    case P::StrokeWidth:
    case P::FillOpacity:
    case P::StrokeOpacity:
    case P::FillRule:
    case P::StrokeLinecap:
    case P::StrokeLinejoin:
    case P::StopColor:
    case P::StrokeDasharray:
    case P::StrokeDashoffset:
    case P::TextAnchor:
    case P::DominantBaseline:
    case P::StopOpacity: d.svg = s.svg; break;  // (all of them: an approximation for inherit and initial)
    case P::BoxShadow: d.boxShadow = s.boxShadow; break;
    case P::TextShadow: d.textShadow = s.textShadow; break;
    case P::Transform: d.transform = s.transform; break;
    case P::Translate: d.translate = s.translate; break;
    case P::Rotate: d.rotate = s.rotate; break;
    case P::Scale: d.scale = s.scale; break;
    case P::TransformOrigin:
        d.transformOriginX = s.transformOriginX, d.transformOriginY = s.transformOriginY;
#if WEBKIT_WITH_TRANSFORMS_3D
        d.transformOriginZ = s.transformOriginZ;
        break;
    case P::Perspective: d.perspective = s.perspective; break;
    case P::PerspectiveOrigin: d.perspectiveOriginX = s.perspectiveOriginX, d.perspectiveOriginY = s.perspectiveOriginY; break;
    case P::TransformStyle: d.preserve3d = s.preserve3d; break;
    case P::BackfaceVisibility: d.backfaceHidden = s.backfaceHidden;
#endif
        break;
    case P::BorderCollapse: d.borderCollapse = s.borderCollapse; break;
    case P::BorderSpacing: d.borderSpacingH = s.borderSpacingH, d.borderSpacingV = s.borderSpacingV; break;
    case P::TableLayout: d.tableLayoutFixed = s.tableLayoutFixed; break;
    case P::CaptionSide: d.captionBottom = s.captionBottom; break;
    case P::ObjectFit: d.objectFit = s.objectFit; break;
    case P::ContainerType: d.containerType = s.containerType; break;
    case P::ContainerName: d.containerName = s.containerName; break;
    case P::AnimationName: d.animationName = s.animationName; break;
    case P::AnimationFillMode: d.animationFillMode = s.animationFillMode; break;
    case P::AnimationIterationCount: d.animationIterationCount = s.animationIterationCount; break;
    case P::AnimationDuration: d.animationDuration = s.animationDuration; break;
    case P::AnimationDelay: d.animationDelay = s.animationDelay; break;
    case P::AnimationTimingFunction: d.animationTiming = s.animationTiming; break;
    case P::AnimationDirection: d.animationDirection = s.animationDirection; break;
    case P::AnimationPlayState: d.animationPlayState = s.animationPlayState; break;
    case P::TransitionProperty: d.transitionProperty = s.transitionProperty; break;
    case P::TransitionDuration: d.transitionDuration = s.transitionDuration; break;
    case P::TransitionDelay: d.transitionDelay = s.transitionDelay; break;
    case P::TransitionTimingFunction: d.transitionTiming = s.transitionTiming; break;
    case P::AspectRatio: d.aspectRatio = s.aspectRatio; break;
    case P::Direction: d.rtl = s.rtl; break;
    case P::UserSelect: d.userSelectNone = s.userSelectNone; break;
    case P::WebkitLineClamp: d.lineClamp = s.lineClamp; break;
    case P::TextBoxTrim: d.textBoxTrim = s.textBoxTrim; break;
    case P::TextBoxEdge: d.textBoxEdgeOver = s.textBoxEdgeOver, d.textBoxEdgeUnder = s.textBoxEdgeUnder; break;
    case P::TabSize: d.tabSize = s.tabSize; break;
    case P::FontFeatureSettings: d.fontFeatures = s.fontFeatures; break;
    case P::FontVariantNumeric: d.fontVariantNumeric = s.fontVariantNumeric; break;
    case P::FontVariantAlternates: d.fontAlternatesText = s.fontAlternatesText; break;
    case P::FontOpticalSizing: d.fontOpticalSizingNone = s.fontOpticalSizingNone; break;
    case P::FontKerning: d.fontKerningNone = s.fontKerningNone; break;
    case P::FontSizeAdjust: d.fontSizeAdjust = s.fontSizeAdjust; break;
    case P::TextRendering: d.textRendering = s.textRendering; break;
    case P::FontVariationSettings: d.fontVariations = s.fontVariations; break;
    case P::ColorScheme: d.colorScheme = s.colorScheme; break;
#if WEBKIT_WITH_FILTERS
    case P::Filter:
        d.filter = s.filter;
        d.hasFilterOrClip = s.hasFilterOrClip;
        break;
#if !defined(__APPLE__)
    case P::BackdropFilter:
        d.backdropFilter = s.backdropFilter;
        d.hasFilterOrClip = d.hasFilterOrClip || s.backdropFilter;
        break;
#endif
#else
    case P::Filter:
#endif
#if WEBKIT_WITH_CLIP_PATH
        d.hasFilterOrClip = d.hasFilterOrClip || s.hasFilterOrClip;
        break;
    case P::ClipPath:
        d.clipPath = s.clipPath;
        d.hasFilterOrClip = d.hasFilterOrClip || s.clipPath;
        break;
#else
    case P::ClipPath: d.hasFilterOrClip = s.hasFilterOrClip; break;
#endif
    case P::Clip: d.clipEmpty = s.clipEmpty; break;
    case P::Appearance:
        d.appearanceNone = s.appearanceNone;
        d.appearanceTextfield = s.appearanceTextfield;
        break;
    default: break;
    }
}

void inheritFrom(ComputedStyle& d, const ComputedStyle& p)
{
    d.color = p.color;
    d.fontFamily = p.fontFamily;
    d.fontSize = p.fontSize;
    d.fontWeight = p.fontWeight;
    d.italic = p.italic;
    d.smallCaps = p.smallCaps;
    d.lineHeight = p.lineHeight;
    d.lineHeightFactor = p.lineHeightFactor;
    d.textAlign = p.textAlign;
    d.alignBlocks = p.alignBlocks;
    d.whiteSpace = p.whiteSpace;
    d.textTransform = p.textTransform;
    d.fontSmoothing = p.fontSmoothing;
    d.textIndent = p.textIndent;
    d.letterSpacing = p.letterSpacing;
    d.wordSpacing = p.wordSpacing;
    d.visibility = p.visibility;
    d.listStyleType = p.listStyleType;
    d.listStyleInside = p.listStyleInside;
    d.listStyleString = p.listStyleString;
    d.listStyleImage = p.listStyleImage;
    d.cursor = p.cursor;
    d.pointerEventsNone = p.pointerEventsNone;
    d.wordBreak = p.wordBreak;
    d.overflowWrapAnywhere = p.overflowWrapAnywhere;
    d.borderCollapse = p.borderCollapse;
    d.borderSpacingH = p.borderSpacingH;
    d.borderSpacingV = p.borderSpacingV;
    d.captionBottom = p.captionBottom;
    d.rtl = p.rtl;
    d.userSelectNone = p.userSelectNone;
    d.textShadow = p.textShadow;
    d.tabSize = p.tabSize;
    d.textBoxEdgeOver = p.textBoxEdgeOver;
    d.textBoxEdgeUnder = p.textBoxEdgeUnder;
    d.fontFeatures = p.fontFeatures;
    d.fontVariantNumeric = p.fontVariantNumeric;
    d.fontOpticalSizingNone = p.fontOpticalSizingNone;
    d.fontAlternatesText = p.fontAlternatesText;
    d.fontAlternates = p.fontAlternates;
    d.fontKerningNone = p.fontKerningNone;
    d.fontSizeAdjust = p.fontSizeAdjust;
    d.textRendering = p.textRendering;
    d.fontVariations = p.fontVariations;
    d.colorScheme = p.colorScheme;
    d.dark = p.dark;
    d.vars = p.vars;
    d.decorationsInEffect = p.decorationsInEffect;
    d.decorationColorInEffect = p.decorationColorInEffect;
    d.isLink = p.isLink;
    d.font = p.font;
    d.svg = p.svg;
}

ComputedStyle makeInitial()
{
    ComputedStyle s;
    for (Color& c : s.borderColor)
        c = s.color;
    s.outlineColor = s.color;
    s.textDecorationColor = s.color;
    return s;
}

const PropertyId kFontProperties[] = {PropertyId::FontSize, PropertyId::FontFamily, PropertyId::FontWeight,
                                      PropertyId::FontStyle, PropertyId::FontVariant};

bool isFontProperty(PropertyId id)
{
    return std::find(std::begin(kFontProperties), std::end(kFontProperties), id) != std::end(kFontProperties);
}

// ----------------------------------------------------------------------------------- presentational hints ---

// The value of a legacy dimension attribute ("100", "50%", "100px"): "100px", "50%", or empty.
std::string dimension(std::string_view v)
{
    v = trimSpace(v);
    std::size_t k = 0;
    while (k < v.size() && (isAsciiDigit(v[k]) || v[k] == '.'))
        ++k;
    if (k == 0)
        return std::string();
    std::string number(v.substr(0, k));
    if (k < v.size() && v[k] == '%')
        return number + "%";
    return number + "px";
}

std::string legacyColor(std::string_view v)
{
    v = trimSpace(v);
    if (v.empty())
        return std::string();
    bool hex = v.size() == 6 || v.size() == 3;
    for (char ch : v)
        hex = hex && isAsciiHex(ch);
    if (hex)
        return "#" + std::string(v);
    for (char ch : v)
        if (!(isAsciiAlpha(ch) || isAsciiDigit(ch) || ch == '#' || ch == '(' || ch == ')' || ch == ',' || ch == ' ' || ch == '.'))
            return std::string();
    return std::string(v);
}

/// The presentation attributes of an SVG element, as declarations.
std::string svgHintsFor(const Element& e)
{
    static const char* const kNames[] = {"fill", "stroke", "stroke-width", "fill-opacity", "stroke-opacity", "fill-rule",
                                         "stroke-linecap", "stroke-linejoin", "stop-color", "stop-opacity", "opacity",
                                         "color", "display", "visibility", "font-size", "font-family", "font-weight",
                                         "font-style", "letter-spacing", "stroke-dasharray", "stroke-dashoffset",
                                         "text-anchor", "dominant-baseline", "vector-effect", "pointer-events", "cursor"};
    std::string out;
    const bool sized = e.localName() == names::svg;
    for (const Attribute& a : e.attributes()) {
        if (sized && (a.name == names::width || a.name == names::height)) {
            // A number is in px; other values are CSS lengths (an invalid one is dropped). (This engine sizes only
            // the outer <svg> from them.)
            const std::string_view value = trimSpace(a.value.view());
            const bool number = !value.empty() && value.find_first_not_of("0123456789.") == std::string_view::npos;
            if (!value.empty() && value.find_first_of(";{}") == std::string_view::npos) {
                out += a.name.view();
                out += ':';
                out += value;
                out += number ? "px;" : ";";
            }
            continue;
        }
        for (const char* name : kNames) {
            if (a.name.view() == name) {
                out += name;
                out += ':';
                out += a.value.view();
                // A font size without a unit is in px.
                const std::string_view size = trimSpace(a.value.view());
                if (a.name.view() == "font-size" && !size.empty() && size.find_first_not_of("0123456789.") == std::string_view::npos)
                    out += "px";
                out += ';';
                break;
            }
        }
    }
    return out;
}

std::string hintsFor(const Element& e)
{
    if (e.ns() == Namespace::Svg && e.attributes().size() != 0)
        return svgHintsFor(e);
    // (A cell without attributes still has the cellpadding of its table.)
    if (!e.isHtml() || (e.attributes().size() == 0 && e.localName() != names::td && e.localName() != names::th))
        return std::string();
    std::string out;
    auto add = [&](const char* prop, const std::string& value) {
        if (value.empty())
            return;
        out += prop;
        out += ':';
        out += value;
        out += ';';
    };
    auto attr = [&](Atom name) { return e.attribute(name); };
    auto has = [&](Atom name) { return e.hasAttribute(name); };
    const Atom tag = e.localName();
    const bool sized = tag == names::img || tag == names::table || tag == names::td || tag == names::th || tag == names::col || tag == names::iframe || tag == names::embed ||
                       tag == names::object || tag == names::video || tag == names::canvas || tag == names::hr || tag == names::colgroup ||
                       (tag == names::input && equalsIgnoringCase(e.attribute(names::type), "image"));
    if (sized) {
        if (has(names::width))
            add("width", dimension(attr(names::width)));
        if (has(names::height) && tag != names::hr)
            add("height", dimension(attr(names::height)));
    }
    if (tag == names::body || tag == names::table || tag == names::td || tag == names::th || tag == names::tr || tag == names::tbody || tag == names::thead || tag == names::tfoot) {
        if (has(names::bgcolor))
            add("background-color", legacyColor(attr(names::bgcolor)));
        if (has(names::background))
            add("background-image", "url(\"" + std::string(attr(names::background)) + "\")");
    }
    if (tag == names::body && has(names::text))
        add("color", legacyColor(attr(names::text)));
    if (tag == names::font) {
        if (has(names::color))
            add("color", legacyColor(attr(names::color)));
        if (has(names::face))
            add("font-family", std::string(attr(names::face)));
        if (has(names::size)) {
            std::string_view v = trimSpace(attr(names::size));
            int base = 3, value = 0;
            bool relative = !v.empty() && (v[0] == '+' || v[0] == '-');
            std::size_t k = relative ? 1 : 0;
            while (k < v.size() && isAsciiDigit(v[k]))
                value = value * 10 + (v[k++] - '0');
            if (k > (relative ? 1u : 0u)) {
                int sizeIndex = relative ? (v[0] == '+' ? base + value : base - value) : value;
                sizeIndex = std::clamp(sizeIndex, 1, 7);
                static const char* sizes[] = {"", "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large"};
                add("font-size", sizes[sizeIndex]);
            }
        }
    }
    if (has(names::align)) {
        std::string a = asciiLower(trimSpace(attr(names::align)));
        if (tag == names::img || tag == names::iframe || tag == names::embed || tag == names::object || tag == names::input || tag == names::video) {
            if (a == "left" || a == "right")
                add("float", a);
            else if (a == "middle" || a == "absmiddle" || a == "center")
                add("vertical-align", "middle");
            else if (a == "top" || a == "bottom" || a == "texttop")
                add("vertical-align", a == "texttop" ? "text-top" : a);
        } else if (tag == names::table || tag == names::hr) {
            if (a == "center")
                out += "margin-left:auto;margin-right:auto;";
            else if (a == "left" || a == "right")
                add(tag == names::table ? "float" : "margin-left", tag == names::table ? a : (a == "right" ? "auto" : "0"));
        } else if (a == "center" || a == "middle") {
            add("text-align", "-internal-center");
        } else if (a == "left" || a == "right" || a == "justify") {
            add("text-align", a);
        }
    }
    if ((tag == names::td || tag == names::th || tag == names::tr || tag == names::tbody || tag == names::thead || tag == names::tfoot || tag == names::col) && has(names::valign)) {
        std::string v = asciiLower(trimSpace(attr(names::valign)));
        if (v == "top" || v == "middle" || v == "bottom" || v == "baseline")
            add("vertical-align", v);
    }
    if ((tag == names::td || tag == names::th) && has(names::nowrap))
        add("white-space", "nowrap");
    if (tag == names::br && has(names::clear_attr)) {
        const std::string v = asciiLower(trimSpace(attr(names::clear_attr)));
        if (v == "left" || v == "right" || v == "none")
            add("clear", v);
        else if (v == "all" || v == "both")
            add("clear", "both");
    }
    if (tag == names::table) {
        if (has(names::cellspacing))
            add("border-spacing", dimension(attr(names::cellspacing)));
        if (has(names::border)) {
            std::string w = dimension(attr(names::border));
            if (w.empty())
                w = "1px";
            add("border-width", w);
            if (w != "0px")
                add("border-style", "outset");
        }
    }
    if (tag == names::td || tag == names::th) {
        // names::cellpadding of the table.
        for (const Element* p = e.parentElement(); p; p = p->parentElement()) {
            if (p->localName() == names::table) {
                if (p->hasAttribute(names::cellpadding))
                    add("padding", dimension(p->attribute(names::cellpadding)));
                break;
            }
        }
    }
    if ((tag == names::img || tag == names::object) && has(names::border)) {
        std::string w = dimension(attr(names::border));
        if (!w.empty())
            out += "border-width:" + w + ";border-style:solid;";
    }
    if (tag == names::hr) {
        if (has(names::width))
            add("width", dimension(attr(names::width)));
        if (has(names::size)) {
            std::string h = dimension(attr(names::size));
            if (!h.empty())
                out += "height:" + h + ";border-width:0;";
        }
        if (has(names::color)) {
            std::string value = legacyColor(attr(names::color));
            if (!value.empty())
                out += "border-style:solid;border-color:" + value + ";background-color:" + value + ";";
        }
    }
    if ((tag == names::ul || tag == names::ol || tag == names::li) && has(names::type)) {
        std::string_view v = trimSpace(attr(names::type));
        const char* t = v == "1" ? "decimal" : v == "a" ? "lower-alpha" : v == "A" ? "upper-alpha" : v == "i" ? "lower-roman"
                        : v == "I" ? "upper-roman" : equalsIgnoringCase(v, "disc") ? "disc"
                        : equalsIgnoringCase(v, "circle") ? "circle" : equalsIgnoringCase(v, "square") ? "square" : "";
        if (*t)
            add("list-style-type", t);
    }
    if (has(names::dir_attr)) {
        std::string d = asciiLower(trimSpace(attr(names::dir_attr)));
        if (d == "rtl" || d == "ltr")
            add("direction", d);
    }
    if (tag == names::iframe) {
        Atom frameborder = e.document().atoms().find("frameborder");
        if (frameborder && e.attribute(frameborder) == "0")
            add("border", "none");
    }
    if (tag == names::textarea || tag == names::input || tag == names::select) {
        // Nothing beyond the browser's style sheet.
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- cascade ---

struct RuleRef
{
    const css::Selector* selector;
    const css::StyleRule* rule;
    std::uint32_t order;
    std::uint16_t sheet;  ///< index into Impl::sheets
    bool userAgent;
    bool inner = false;  ///< from a shadow tree, for its host (:host) or the elements in its slots: below outer rules
    bool outer = false;  ///< from the tree of a host, for a part of its shadow tree (::part()): above the tree's rules
    bool multi = false;  ///< in more than one bucket (the keys of :is() or :where()): an element can meet it twice
    std::uint16_t layer = 0;  ///< its cascade layer: an index into Impl::layers; 0: none
};

/// The rules of one tree, by the key of their subject compound.
struct RuleSet
{
    std::unordered_map<const AtomData*, std::vector<RuleRef>> byId, byClass, byTag, byAttribute;
    std::vector<RuleRef> root;  ///< :root
    std::vector<RuleRef> universal;
    std::vector<RuleRef> host;     ///< a subject with :host: for the host of the tree
    std::vector<RuleRef> slotted;  ///< ::slotted(): for the host's children in the tree's slots
    std::vector<RuleRef> parts;    ///< ::part(): for the parts of the shadow trees of the tree's hosts
};

/// A bucket of RuleSet: an id, a class, an attribute name or a tag (the match kind and the name), or :root.
struct BucketKey
{
    css::Match match;
    const AtomData* name;
    bool operator==(const BucketKey& o) const { return match == o.match && name == o.name; }
};

/// The buckets of a subject compound: its id, else a class, else an attribute name, else its tag, else :root; else
/// the keys of each selector in an :is() or :where(). False when it has none (the rule is for every element).
bool bucketKeys(const css::Compound& c, std::vector<BucketKey>& out, int depth = 0)
{
    using css::Match;
    auto rank = [](Match m) {
        switch (m) {
        case Match::Id: return 4;
        case Match::Class: return 3;
        case Match::AttrExists:
        case Match::AttrEquals:
        case Match::AttrIncludes:
        case Match::AttrDash:
        case Match::AttrPrefix:
        case Match::AttrSuffix:
        case Match::AttrSubstring: return 2;
        case Match::Tag: return 1;
        default: return 0;
        }
    };
    const css::SimpleSelector* best = nullptr;
    bool root = false;
    for (const css::SimpleSelector& s : c.simples) {
        if (rank(s.match) > (best ? rank(best->match) : 0))
            best = &s;
        root = root || (s.match == Match::PseudoClass && s.pseudo == css::Pseudo::Root);
    }
    if (best) {
        const int r = rank(best->match);
        out.push_back(BucketKey{r == 2 ? Match::AttrExists : best->match, best->name.data()});
        return true;
    }
    if (root) {
        out.push_back(BucketKey{Match::PseudoClass, nullptr});
        return true;
    }
    if (depth > 2)
        return false;
    for (const css::SimpleSelector& s : c.simples) {
        if ((s.pseudo != css::Pseudo::Is && s.pseudo != css::Pseudo::Where) || !s.list || s.list->empty())
            continue;
        const std::size_t mark = out.size();
        bool all = true;
        for (const css::Selector& alternative : *s.list)
            if (alternative.compounds.empty() || !bucketKeys(alternative.compounds.back(), out, depth + 1)) {
                all = false;
                break;
            }
        if (all)
            return true;
        out.resize(mark);
    }
    return false;
}

/// The sheet of a <style> in a shadow tree. Each copy of a component has a <style> of its own, mostly with the same
/// text: one sheet serves them all.
std::shared_ptr<css::StyleSheet> shadowSheet(std::string text, const Url& base, AtomTable& atoms)
{
    struct Entry
    {
        std::weak_ptr<css::StyleSheet> sheet;
        const AtomTable* atoms;
        std::string base;
    };
    static thread_local std::unordered_map<std::string, Entry> cache;
    auto it = cache.find(text);
    if (it != cache.end() && it->second.atoms == &atoms && it->second.base == base.href())
        if (auto sheet = it->second.sheet.lock())
            return sheet;
    if (cache.size() > 256)
        for (auto k = cache.begin(); k != cache.end();)
            k = k->second.sheet.expired() ? cache.erase(k) : std::next(k);
    auto sheet = css::parseStyleSheet(text, base, atoms);
    cache[std::move(text)] = Entry{sheet, &atoms, base.href()};
    return sheet;
}

struct SheetEntry
{
    const css::StyleSheet* sheet;
    std::vector<std::int8_t> conditions;  ///< -1: not evaluated yet
};

struct Applied
{
    const css::Declaration* decl;
    const Token* tokens;  ///< the token array of the declaration's sheet or block
    const Url* base;
    std::uint16_t shorthandSlot;  ///< 0xFFFF: a longhand; else the index of the expanded shorthand
};

}  // namespace

struct StyleResolver::Impl
{
    Document& doc;
    StyleEnvironment env;
    mem::Arena& arena;
    std::vector<SheetEntry> sheets;
    RuleSet ua, author;
    std::unordered_map<const Node*, RuleSet*> scopes;  ///< the shadow trees: their rules
    std::map<std::vector<const css::StyleSheet*>, std::unique_ptr<RuleSet>> scopeSets;  ///< by their sheets
    std::uint32_t order = 0;
    /// The cascade layers of all sheets, as a tree; node 0 is the root, the rules of no layer.
    struct LayerNode
    {
        std::string name;
        std::vector<std::uint16_t> children;
    };
    std::vector<LayerNode> layers{1};
    std::vector<std::uint32_t> layerRank{0};  ///< by node: a higher rank wins for normal declarations
    bool usesContainers = false;
    std::uint8_t metaColorScheme = 0;  ///< <meta name=color-scheme>: 1 light, 2 dark
    /// The keyframes of each @keyframes name, in the order of their offsets (the last rule of a name wins).
    struct KeyframeDecls
    {
        float offset;
        std::vector<Applied> decls;
    };
    std::unordered_map<std::string, std::vector<KeyframeDecls>> keyframes;
    /// The numbers of the names of @font-feature-values rules, by "family\nkind\nname" (the last rule of a name wins).
    std::unordered_map<std::string, std::vector<int>> fontFeatureValues;
    /// The custom properties of @property rules, by name (the last rule of a name wins).
    struct Registered
    {
        bool inherits;
        CustomProperty initial;  ///< tokens null: no initial value
    };
    std::unordered_map<const AtomData*, Registered> registered;
    bool anyNonInherited = false;
    std::vector<Atom> resets_;
    std::unordered_set<std::uint32_t> testedAttributes;  ///< the attributes that selectors test (featureHash)
    std::vector<HasNote> hasNotes;
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> hasBySubject;  ///< by the first need of their subject; 0: none
    StructureNotes structure;
    /// The sheets of the shadow trees: they live as long as the rules that point into them.
    std::vector<std::shared_ptr<css::StyleSheet>> shadowSheets;
    // The last results of computeVars: an element with the same custom declarations (in cascade order) and the same
    // inherited table gets the same table. Most elements match the same rules and share their parent's table.
    struct VarsEntry
    {
        std::vector<std::pair<const css::Declaration*, const Token*>> decls;
        const CustomProperties* inherited = nullptr;
        const CustomProperties* result = nullptr;
        bool valid = false;
    };
    std::vector<std::pair<const css::Declaration*, const Token*>> varDecls_;
    std::array<VarsEntry, 8> varsCache_;
    std::size_t varsNext_ = 0;
    float rootFontSize = 16;
    Url documentUrl;

    // Per element; kept to reuse their memory.
    std::vector<const RuleRef*> matched;
    std::vector<const RuleRef*> before, after, placeholder, scrollbar, thumb, track, cancel, decoration, spin;
    std::vector<const RuleRef*> barThumb, barTrack, barCorner;
    std::vector<Applied> applied;
    std::vector<const RuleRef*> importantRules;
    std::size_t normalEnd = 0;  ///< where the important declarations start in `applied`
    std::vector<Token> substituted;

    Impl(Document& d, const StyleEnvironment& e, mem::Arena& a) : doc(d), env(e), arena(a) {}

    /// The key of an id or class in the buckets: in quirks mode, where they match in any case, the lower-case name.
    const AtomData* quirksKey(const AtomData* name)
    {
        if (!doc.quirksMode || !name)
            return name;
        const std::string_view v(name->chars, name->length);
        if (std::none_of(v.begin(), v.end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
            return name;
        return doc.atoms().internLower(v).data();
    }
    Atom quirksKey(Atom name) { return Atom(quirksKey(name.data())); }

    void addSheet(const css::StyleSheet& sheet, bool userAgent, int depth)
    {
        addSheet(sheet, userAgent, depth, userAgent ? ua : author);
    }

    /// The node of a layer by its full name ("a.b"), made when it is new.
    std::uint16_t layerNode(std::string_view full)
    {
        std::uint16_t node = 0;
        while (!full.empty()) {
            const std::size_t dot = full.find('.');
            const std::string_view part = full.substr(0, dot);
            full = dot == std::string_view::npos ? std::string_view() : full.substr(dot + 1);
            auto& kids = layers[node].children;
            auto it = std::find_if(kids.begin(), kids.end(), [&](std::uint16_t k) { return layers[k].name == part; });
            if (it != kids.end()) {
                node = *it;
                continue;
            }
            if (layers.size() >= 0xFFFF)
                return node;
            layers.push_back(LayerNode{std::string(part), {}});
            const std::uint16_t made = std::uint16_t(layers.size() - 1);
            layers[node].children.push_back(made);
            node = made;
        }
        return node;
    }

    /// The ranks of the layers: earlier layers lose to later ones, a layer's sublayers lose to its own rules, and
    /// the rules of no layer win (CSS Cascade 5, 6.4).
    void rankLayers()
    {
        layerRank.assign(layers.size(), 0);
        std::uint32_t next = 0;
        auto visit = [&](auto& self, std::uint16_t node) -> void {
            for (std::uint16_t k : layers[node].children)
                self(self, k);
            layerRank[node] = next++;
        };
        visit(visit, 0);
    }

    /// The media queries that the styles came from, with their results, and whether a length used the size of the
    /// viewport: a new size of the viewport that changes none of them keeps all styles (viewportChanges).
    std::vector<std::pair<const css::MediaQueryList*, bool>> mediaResults;  ///< lists of the sheets
    std::vector<std::pair<css::MediaQueryList, bool>> mediaResultsOwned;    ///< lists of media attributes
    bool usedViewport = false;

    bool mediaHolds(const css::MediaQueryList& list, bool temporary)
    {
        const bool holds = css::evaluate(list, env.media);
        if (temporary)
            mediaResultsOwned.emplace_back(list, holds);
        else
            mediaResults.emplace_back(&list, holds);
        return holds;
    }

    void addSheet(const css::StyleSheet& sheet, bool userAgent, int depth, RuleSet& into)
    {
        if (depth > 8 || !mediaHolds(sheet.media, false))
            return;
        for (const css::ImportRule& imp : sheet.imports) {
            if (!imp.sheet || !mediaHolds(imp.media, false))
                continue;
            bool ok = true;
            for (const auto& list : sheet.conditions[imp.condition])
                ok = ok && mediaHolds(list, false);
            if (ok)
                addSheet(*imp.sheet, userAgent, depth + 1, into);
        }
        const std::uint16_t index = std::uint16_t(sheets.size());
        // The sheet's layers in the tree; an anonymous layer is its sheet's own.
        std::vector<std::uint16_t> layerIds(sheet.layers.size(), 0);
        for (std::size_t i = 1; i < sheet.layers.size(); ++i) {
            std::string full = sheet.layers[i];
            for (std::size_t at = full.find('\x01'); at != std::string::npos; at = full.find('\x01', at + 1))
                full.insert(at + 1, std::to_string(index) + "-");
            layerIds[i] = layerNode(full);
        }
        if (sheet.layers.size() > 1)
            rankLayers();
        if (sheet.containerQueries.size() > 1)
            usesContainers = true;
        for (const css::PropertyRule& pr : sheet.properties) {
            const Atom name = doc.atoms().intern(pr.name);
            registered[name.data()] =
                Registered{pr.inherits, CustomProperty{name, pr.initialCount ? sheet.tokens.data() + pr.initialBegin : nullptr,
                                                       pr.initialCount}};
            anyNonInherited = anyNonInherited || !pr.inherits;
        }
        for (const css::FontFeatureValue& value : sheet.fontFeatureValues)
            fontFeatureValues[value.family + "\n" + value.kind + "\n" + value.name] = value.values;
        for (const css::KeyframesRule& kf : sheet.keyframes) {
            bool ok = true;
            for (const auto& list : sheet.conditions[kf.condition])
                ok = ok && mediaHolds(list, false);
            if (!ok)
                continue;
            std::vector<KeyframeDecls>& frames = keyframes[kf.name];
            frames.clear();
            for (const css::KeyframesRule::Frame& f : kf.frames) {
                // Frames of one offset are one frame.
                auto at = std::find_if(frames.begin(), frames.end(), [&](const KeyframeDecls& x) { return x.offset == f.offset; });
                if (at == frames.end()) {
                    at = std::upper_bound(frames.begin(), frames.end(), f.offset,
                                          [](float o, const KeyframeDecls& x) { return o < x.offset; });
                    at = frames.insert(at, KeyframeDecls{f.offset, {}});
                }
                for (std::uint32_t k = f.begin; k < f.begin + f.count; ++k)
                    if (!sheet.decls[k].important)
                        at->decls.push_back(Applied{&sheet.decls[k], sheet.tokens.data(), &sheet.baseUrl, 0xFFFF});
            }
        }
        std::vector<BucketKey> keys;
        sheets.push_back(SheetEntry{&sheet, std::vector<std::int8_t>(sheet.conditions.size(), -1)});
        sheets.back().conditions[0] = 1;
        for (const css::ScopeRule& scope : sheet.scopes)
            for (const css::SelectorList* list : {&scope.root, &scope.limit})
                for (const css::Selector& sel : *list) {
                    noteAttributes(sel, testedAttributes);
                    noteStructure(sel, structure);
                }
        for (const css::StyleRule& rule : sheet.rules) {
            for (const css::Selector& sel : rule.selectors) {
                noteAttributes(sel, testedAttributes);
                noteStructure(sel, structure);
                if (sel.slotted)
                    for (const css::Selector& inner : *sel.slotted)
                        noteStructure(inner, structure);
                for (std::size_t k = hasNotes.size(), n = (noteHas(sel, HasNote(), hasNotes), hasNotes.size()); k < n; ++k)
                    hasBySubject[hasNotes[k].subject.empty() ? 0 : hasNotes[k].subject.front()].push_back(k);
                RuleRef ref{&sel, &rule, order++, index, userAgent};
                ref.layer = layerIds[rule.layer];
                if (sel.pseudoElement == css::Pseudo::Slotted) {
                    ref.inner = true;
                    into.slotted.push_back(ref);
                    continue;
                }
                if (sel.pseudoElement == css::Pseudo::Part) {
                    ref.outer = true;
                    into.parts.push_back(ref);
                    continue;
                }
                if (sel.compounds.empty())
                    continue;
                const css::Compound& last = sel.compounds.back();
                if (std::any_of(last.simples.begin(), last.simples.end(), [](const css::SimpleSelector& s) {
                        return s.pseudo == css::Pseudo::Host || s.pseudo == css::Pseudo::HostContext;
                    })) {
                    ref.inner = true;
                    into.host.push_back(ref);
                    continue;
                }
                keys.clear();
                if (!bucketKeys(last, keys)) {
                    into.universal.push_back(ref);
                    continue;
                }
                for (std::size_t k = 0; k < keys.size(); ++k)
                    if (std::find(keys.begin(), keys.begin() + std::ptrdiff_t(k), keys[k]) != keys.begin() + std::ptrdiff_t(k))
                        keys.erase(keys.begin() + std::ptrdiff_t(k--));
                ref.multi = keys.size() > 1;
                for (const BucketKey& key : keys) {
                    switch (key.match) {
                    case css::Match::Id: into.byId[quirksKey(key.name)].push_back(ref); break;
                    case css::Match::Class: into.byClass[quirksKey(key.name)].push_back(ref); break;
                    case css::Match::AttrExists: into.byAttribute[key.name].push_back(ref); break;
                    case css::Match::Tag: into.byTag[key.name].push_back(ref); break;
                    default: into.root.push_back(ref); break;
                    }
                }
            }
        }
    }

    /// The nearest ancestor of `e` that is a query container of the name (any, when empty), in the flat tree.
    static const Element* queryContainer(const Element& e, const std::string& name)
    {
        const Node* n = &e;
        while (true) {
            const Node* p = n->parent();
            if (p && p->isShadowRoot())
                p = static_cast<const DocumentFragment*>(p)->host();
            const Element* a = p ? toElement(const_cast<Node*>(p)) : nullptr;
            if (!a)
                return nullptr;
            const ComputedStyle* s = a->style;
            if (s && s->containerType != ContainerType::Normal &&
                (name.empty() || (s->containerName && std::strstr(s->containerName, (" " + name + " ").c_str()))))
                return a;
            n = a;
        }
    }

    /// Is `e` in the scope of an @scope rule (and of those around it): in a root, and not in a limit below that root?
    static bool inScope(const css::StyleSheet& sheet, std::uint32_t index, const Element& e, const css::MatchContext& context)
    {
        for (; index; index = sheet.scopes[index].parent) {
            const css::ScopeRule& scope = sheet.scopes[index];
            bool found = false;
            for (const Element* x = &e; x && !found; x = x->parentElement()) {
                if (std::any_of(scope.root.begin(), scope.root.end(), [&](const css::Selector& s) { return css::matches(s, *x, context); }))
                    found = true;
                else if (std::any_of(scope.limit.begin(), scope.limit.end(), [&](const css::Selector& s) { return css::matches(s, *x, context); }))
                    return false;  // a limit, below any root above it
            }
            if (!found)
                return false;
        }
        return true;
    }

    /// Does an @container rule (and those around it) hold for `e`?
    bool containerHolds(const css::StyleSheet& sheet, std::uint32_t index, const Element& e)
    {
        for (; index; index = sheet.containerQueries[index].parent) {
            const css::ContainerQuery& q = sheet.containerQueries[index];
            const Element* c = queryContainer(e, q.name);
            if (!c || !env.containers)
                return false;
            auto it = env.containers->find(c);
            if (it == env.containers->end())
                return false;
            css::MediaEnvironment m = env.media;
            m.width = it->second.width;
            // An inline-size container has no height to query.
            m.height = c->style->containerType == ContainerType::Size ? it->second.height : std::nanf("");
            if (!css::evaluate(q.media, m))
                return false;
        }
        return true;
    }

    bool conditionHolds(const RuleRef& r)
    {
        SheetEntry& entry = sheets[r.sheet];
        std::int8_t& cached = entry.conditions[r.rule->condition];
        if (cached < 0) {
            bool ok = true;
            for (const auto& list : entry.sheet->conditions[r.rule->condition])
                ok = ok && mediaHolds(list, false);
            cached = ok ? 1 : 0;
        }
        return cached == 1;
    }

    /// The rules of a shadow tree: its <style> and <link> sheets.
    RuleSet& scopeFor(DocumentFragment& shadow)
    {
        RuleSet*& set = scopes[&shadow];
        if (set)
            return *set;
        std::vector<std::shared_ptr<css::StyleSheet>> list;
        for (Node* n = shadow.firstChild(); n; n = n->traverseNext(&shadow)) {
            Element* e = toElement(n);
            if (!e)
                continue;
            if (e->hasTag(names::style)) {
                std::string text = e->textContent();
                ElementRare& r = e->rare();
                if (r.sheetEdited && r.editedFrom == text)
                    text = r.editedSheet;
                if (!r.sheet || r.sheet->source != text)
                    r.sheet = shadowSheet(std::move(text), doc.baseUrl(), doc.atoms());
                if (!e->hasAttribute(names::media) || mediaHolds(css::parseMediaQueryList(e->attribute(names::media)), true))
                    list.push_back(r.sheet);
            } else if (e->hasTag(names::link)) {
                if (const ElementRare* r = e->rareIfExists(); r && r->sheet && !e->hasAttribute(names::disabled))
                    list.push_back(r->sheet);
            }
        }
        for (const auto& adopted : shadow.adoptedSheets)
            if (adopted->sheet)
                list.push_back(adopted->sheet);
        std::vector<const css::StyleSheet*> key;
        for (const auto& sheet : list)
            key.push_back(sheet.get());
        std::unique_ptr<RuleSet>& shared = scopeSets[key];
        if (!shared) {
            shared = std::make_unique<RuleSet>();
            for (const auto& sheet : list) {
                addSheet(*sheet, false, 0, *shared);
                shadowSheets.push_back(sheet);
            }
        }
        set = shared.get();
        return *set;
    }

    /// The parent of the highest element that one of the notes in `reads` can be for: at or above `parent`, or before
    /// one of those elements or in `parent` when the argument reads siblings. Null: the whole document. None: no such
    /// element, so that no :has() has another result.
    std::optional<Element*> hasRoot(Node& parent, const std::vector<bool>& reads) const
    {
        std::vector<std::uint32_t> features, above;
        auto canBeFor = [&](const Element& e, bool before) {
            bool known = false;
            for (std::size_t k = 0; k < reads.size(); ++k) {
                const HasNote& note = hasNotes[k];
                if (!reads[k] || (before && !note.siblings))
                    continue;
                if (!known)
                    featuresOf(e, features);
                known = true;
                if (!meets(features, note.element))
                    continue;
                bool found = note.above.empty();
                for (const Element* a = e.parentElement(); a && !found; a = note.aboveIsParent ? nullptr : a->parentElement()) {
                    featuresOf(*a, above);
                    found = meets(above, note.above);
                }
                if (found)
                    return true;
            }
            return false;
        };
        bool siblings = false;
        for (std::size_t k = 0; k < reads.size(); ++k)
            siblings = siblings || (reads[k] && hasNotes[k].siblings);
        auto elementOf = [](Node* n) { return n && n->isShadowRoot() ? static_cast<DocumentFragment*>(n)->host() : n ? toElement(n) : nullptr; };
        std::optional<Element*> root;
        for (Node* s = siblings ? parent.firstChild() : nullptr; s && !root; s = s->nextSibling())
            if (toElement(s) && canBeFor(*toElement(s), true))
                root = elementOf(&parent);
        for (Element* a = elementOf(&parent); a; a = elementOf(a->parent())) {
            bool found = canBeFor(*a, false);
            for (Node* s = siblings ? a->previousSibling() : nullptr; s && !found; s = s->previousSibling())
                found = toElement(s) && canBeFor(*toElement(s), true);
            if (found)
                root = elementOf(a->parent());
        }
        return root;
    }

    /// The ancestors of the element that the style pass is at (null: no filter).
    const css::AncestorFilter* filter = nullptr;
    void collect(const Element& e)
    {
        matched.clear();
        before.clear();
        after.clear();
        placeholder.clear();
        scrollbar.clear();
        thumb.clear();
        cancel.clear();
        barThumb.clear();
        barTrack.clear();
        barCorner.clear();
        decoration.clear();
        spin.clear();
        track.clear();
        // The rules of the element's tree: the document's, or those of the shadow tree it is in.
        const RuleSet* own = &author;
        css::MatchContext context;
        if (Node* root = const_cast<Element&>(e).root(); root->isShadowRoot()) {
            own = &scopeFor(*static_cast<DocumentFragment*>(root));
            context.host = static_cast<DocumentFragment*>(root)->host();
        }
        auto consider = [&](const std::vector<RuleRef>& list, const css::MatchContext& context) {
            for (const RuleRef& r : list) {
                if (filter && !filter->mayMatch(*r.selector))
                    continue;
                if (!conditionHolds(r) || (r.rule->container && !containerHolds(*sheets[r.sheet].sheet, r.rule->container, e)) ||
                    !css::matches(*r.selector, e, context) ||
                    (r.rule->scope && !inScope(*sheets[r.sheet].sheet, r.rule->scope, e, context)))
                    continue;
                std::vector<const RuleRef*>* into = nullptr;
                switch (r.selector->pseudoElement) {
                case css::Pseudo::None: into = &matched; break;
                case css::Pseudo::Before: into = &before; break;
                case css::Pseudo::After: into = &after; break;
                case css::Pseudo::Placeholder: into = &placeholder; break;
                case css::Pseudo::Scrollbar: into = &scrollbar; break;
                case css::Pseudo::ScrollbarThumb: into = &barThumb; break;
                case css::Pseudo::ScrollbarTrack: into = &barTrack; break;
                case css::Pseudo::ScrollbarCorner: into = &barCorner; break;
                case css::Pseudo::SliderThumb: into = &thumb; break;
                case css::Pseudo::SliderTrack: into = &track; break;
                case css::Pseudo::SearchCancel: into = &cancel; break;
                case css::Pseudo::SearchDecoration: into = &decoration; break;
                case css::Pseudo::SpinButton: into = &spin; break;
                default: break;
                }
                if (into && (!r.multi || std::none_of(into->begin(), into->end(), [&](const RuleRef* m) { return m->order == r.order; })))
                    into->push_back(&r);
            }
        };
        auto bucketed = [&](const RuleSet& set, const css::MatchContext& context) {
            auto lookup = [&](const std::unordered_map<const AtomData*, std::vector<RuleRef>>& map, Atom key) {
                if (!key)
                    return;
                auto it = map.find(key.data());
                if (it != map.end())
                    consider(it->second, context);
            };
            lookup(set.byId, quirksKey(e.id()));
            for (Atom c : e.classes())
                lookup(set.byClass, quirksKey(c));
            lookup(set.byTag, e.localName());
            if (!set.byAttribute.empty())
                for (const Attribute& a : e.attributes()) {
                    Atom name = a.name;
                    if (!e.isHtml() && std::any_of(name.view().begin(), name.view().end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
                        name = doc.atoms().find(asciiLower(name.view()));  // selectors are lower case; SVG names are not
                    lookup(set.byAttribute, name);
                }
            if (&e == doc.documentElement())
                consider(set.root, context);
            consider(set.universal, context);
        };
        bucketed(ua, css::MatchContext());
        bucketed(*own, context);
        // A host: the :host rules of its shadow tree.
        if (DocumentFragment* shadow = e.shadowRoot()) {
            css::MatchContext hostContext;
            hostContext.host = &e;
            consider(scopeFor(*shadow).host, hostContext);
        }
        // An element in a slot: the ::slotted() rules of the slot's tree.
        if (Element* slot = assignedSlot(e)) {
            DocumentFragment* shadow = toElement(e.parent())->shadowRoot();
            css::MatchContext slotContext;
            slotContext.host = shadow->host();
            for (const RuleRef& r : scopeFor(*shadow).slotted)
                if (conditionHolds(r) && css::matchesAny(*r.selector->slotted, e) && css::matches(*r.selector, *slot, slotContext))
                    matched.push_back(&r);
        }
        // A part of a shadow tree: the ::part() rules of the tree of its host.
        if (context.host && e.hasAttribute(names::part_attr)) {
            std::vector<std::string_view> names;
            forEachToken(e.attribute(names::part_attr), [&](std::string_view name) { names.push_back(name); });
            // (Then the trees further out, for the names that each host passes on with exportparts.)
            for (Element* host = const_cast<Element*>(context.host); host && !names.empty();) {
                const RuleSet* outer = &author;
                css::MatchContext hostContext;
                Element* next = nullptr;
                if (Node* root = host->root(); root->isShadowRoot()) {
                    outer = &scopeFor(*static_cast<DocumentFragment*>(root));
                    hostContext.host = next = static_cast<DocumentFragment*>(root)->host();
                }
                for (const RuleRef& r : outer->parts) {
                    const bool named = std::all_of(r.selector->parts.begin(), r.selector->parts.end(), [&](const std::string& part) {
                        return std::find(names.begin(), names.end(), part) != names.end();
                    });
                    if (named && conditionHolds(r) && css::matches(*r.selector, *host, hostContext))
                        matched.push_back(&r);
                }
                // exportparts="name, inner: outer": the names the parts have outside this host.
                std::vector<std::string_view> exported;
                std::string_view list = host->attribute(names::exportparts);
                while (!list.empty()) {
                    const std::size_t comma = list.find(',');
                    const std::string_view item = trimSpace(list.substr(0, comma));
                    list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
                    const std::size_t colon = item.find(':');
                    const std::string_view inner = trimSpace(item.substr(0, colon));
                    const std::string_view outerName = colon == std::string_view::npos ? inner : trimSpace(item.substr(colon + 1));
                    if (!outerName.empty() && std::find(names.begin(), names.end(), inner) != names.end())
                        exported.push_back(outerName);
                }
                names = std::move(exported);
                host = next;
            }
        }
    }

    void sortRules(std::vector<const RuleRef*>& list)
    {
        std::sort(list.begin(), list.end(), [this](const RuleRef* a, const RuleRef* b) {
            if (a->userAgent != b->userAgent)
                return a->userAgent;
            if (a->inner != b->inner)
                return a->inner;
            if (a->outer != b->outer)
                return b->outer;
            if (a->layer != b->layer)
                return layerRank[a->layer] < layerRank[b->layer];
            if (a->selector->specificity != b->selector->specificity)
                return a->selector->specificity < b->selector->specificity;
            return a->order < b->order;
        });
    }

    // The declarations in cascade order, lowest first.
    void orderDeclarations(const std::vector<const RuleRef*>& rules, const css::DeclarationBlock* inlineStyle,
               const css::DeclarationBlock* hints)
    {
        applied.clear();
        auto addRule = [&](const RuleRef* r, bool important) {
            const css::StyleSheet& sheet = *sheets[r->sheet].sheet;
            for (std::uint32_t k = 0; k < r->rule->declCount; ++k) {
                const css::Declaration& d = sheet.decls[r->rule->declBegin + k];
                if (d.important == important)
                    applied.push_back(Applied{&d, sheet.tokens.data(), &sheet.baseUrl, 0xFFFF});
            }
        };
        auto addBlock = [&](const css::DeclarationBlock* block, bool important) {
            if (!block)
                return;
            for (const css::Declaration& d : block->decls)
                if (d.important == important)
                    applied.push_back(Applied{&d, block->tokens.data(), &documentUrl, 0xFFFF});
        };
        // Normal: the browser, the hints, the page, the style attribute.
        for (const RuleRef* r : rules)
            if (r->userAgent)
                addRule(r, false);
        addBlock(hints, false);
        for (const RuleRef* r : rules)
            if (!r->userAgent)
                addRule(r, false);
        addBlock(inlineStyle, false);
        normalEnd = applied.size();
        // Important: the page with its layers in reverse order (no layer loses), the style attribute, the browser.
        importantRules.clear();
        for (const RuleRef* r : rules)
            if (!r->userAgent)
                importantRules.push_back(r);
        std::stable_sort(importantRules.begin(), importantRules.end(), [this](const RuleRef* a, const RuleRef* b) {
            return layerRank[a->layer] > layerRank[b->layer];
        });
        for (const RuleRef* r : importantRules)
            addRule(r, true);
        addBlock(inlineStyle, true);
        for (const RuleRef* r : rules)
            if (r->userAgent)
                addRule(r, true);
    }

    // ---- custom properties ----

    /// Custom properties to look names up in: the table that computeVars is making (sorted by name pointer), then
    /// the inherited chain.
    struct VarSpan
    {
        const CustomProperty* items = nullptr;
        std::size_t count = 0;
        const CustomProperties* parent = nullptr;
        VarSpan() = default;
        VarSpan(const CustomProperty* i, std::size_t n, const CustomProperties* p) : items(i), count(n), parent(p) {}
        VarSpan(const CustomProperties* v) : parent(v) {}
    };

    static const CustomProperty* findVar(VarSpan vars, Atom name)
    {
        const CustomProperty* b = vars.items;
        const CustomProperty* e = vars.items + vars.count;
        auto it = std::lower_bound(b, e, name.data(), [](const CustomProperty& p, const AtomData* n) { return p.name.data() < n; });
        if (it != e && it->name == name)
            return it->tokens ? it : nullptr;
        return findCustomProperty(vars.parent, name);
    }

    // Replace var() and env() in [t, t+n) into `out`. False when a var() has no value and no fallback.
    bool substitute(const Token* t, std::size_t n, VarSpan vars, std::vector<Token>& out, int depth)
    {
        if (depth > 16)
            return false;
        for (std::size_t k = 0; k < n; ++k) {
            const Token& tok = t[k];
            const bool isVar = tok.type == TokenType::Function && equalsIgnoringCase(tok.text, "var");
            const bool isEnv = tok.type == TokenType::Function && equalsIgnoringCase(tok.text, "env");
            if (!isVar && !isEnv) {
                out.push_back(tok);
                continue;
            }
            std::size_t close = css::valueEnd(t, k, n) - 1;  // the ")"
            std::size_t j = k + 1;
            while (j < close && isWs(t[j]))
                ++j;
            std::size_t comma = j;
            while (comma < close && t[comma].type != TokenType::Comma)
                ++comma;
            bool done = false;
            if (isVar && j < close && t[j].type == TokenType::Ident) {
                Atom name = doc.atoms().find(t[j].text);
                const CustomProperty* p = name ? lookupVar(vars, name) : nullptr;
                if (!p && name && !registered.empty()) {
                    // No value: a registered property has its initial value.
                    auto it = registered.find(name.data());
                    if (it != registered.end() && it->second.initial.tokens)
                        p = &it->second.initial;
                }
                if (p) {
                    if (!substitute(p->tokens, p->count, vars, out, depth + 1))
                        return false;
                    done = true;
                }
            }
            if (!done && isEnv && j < close && t[j].type == TokenType::Ident &&
                startsWithIgnoringCase(t[j].text, "safe-area-inset-")) {
                Token zero;
                zero.type = TokenType::Dimension;
                zero.unit = Unit::Px;
                zero.number = 0;
                zero.text = "px";
                out.push_back(zero);
                done = true;
            }
            if (!done) {
                if (comma >= close)
                    return false;
                if (!substitute(t + comma + 1, close - comma - 1, vars, out, depth + 1))
                    return false;
            }
            k = close;
        }
        return true;
    }

    /// The element's custom properties while computeVars makes them: each one resolves when it is first used, so the
    /// order of the declarations does not matter.
    struct PendingVars
    {
        std::vector<CustomProperty> items;   // sorted by name pointer
        std::vector<const Applied*> winners;  // the declaration of each item
        std::vector<std::uint8_t> state;     // 0: not yet, 1: resolving (a reference back is a cycle), 2: done
        std::vector<std::uint8_t> cyclic;    // the item is in a cycle of references: it has no value
        std::vector<std::size_t> stack;      // the items that resolve now, the outer ones first
        const CustomProperties* inherited = nullptr;
    };
    PendingVars pending_;
    bool resolvingVars_ = false;

    /// A var() reference: in computeVars, the element's own properties resolve first.
    const CustomProperty* lookupVar(VarSpan vars, Atom name)
    {
        if (!resolvingVars_ || vars.items != pending_.items.data())
            return findVar(vars, name);
        auto& items = pending_.items;
        auto it = std::lower_bound(items.begin(), items.end(), name.data(),
                                   [](const CustomProperty& p, const AtomData* n) { return p.name.data() < n; });
        if (it == items.end() || it->name != name)
            return findCustomProperty(vars.parent, name);
        const std::size_t i = std::size_t(it - items.begin());
        if (pending_.state[i] == 1) {
            // A cycle: each property in it has no value.
            for (std::size_t k = pending_.stack.size(); k-- > 0;) {
                pending_.cyclic[pending_.stack[k]] = 1;
                if (pending_.stack[k] == i)
                    break;
            }
            return nullptr;
        }
        if (pending_.state[i] == 0)
            resolveVar(i);
        return items[i].tokens ? &items[i] : nullptr;
    }

    void resolveVar(std::size_t i)
    {
        pending_.state[i] = 1;
        pending_.stack.push_back(i);
        CustomProperty& item = pending_.items[i];
        const css::Declaration& d = *pending_.winners[i]->decl;
        const Token* t = pending_.winners[i]->tokens + d.begin;
        const std::size_t skip = d.count && isWs(t[0]) ? 1 : 0;
        item.tokens = nullptr;
        item.count = 0;
        if (isCssWide(t + skip, d.count - skip)) {
            // initial: no value; inherit, unset and revert: the inherited value.
            if (!equalsIgnoringCase(t[skip].text, "initial"))
                if (const CustomProperty* p = findCustomProperty(pending_.inherited, d.custom)) {
                    item.tokens = p->tokens;
                    item.count = p->count;
                }
        } else if (!d.hasVar) {
            item.tokens = t;
            item.count = d.count;
        } else {
            // The result lives in the arena.
            std::vector<Token> out;
            if (substitute(t, d.count, VarSpan(pending_.items.data(), pending_.items.size(), pending_.inherited), out, 0)) {
                Token* stored = arena.allocateArray<Token>(std::max<std::size_t>(out.size(), 1));
                std::copy(out.begin(), out.end(), stored);
                item.tokens = stored;
                item.count = std::uint32_t(out.size());
            }
        }
        if (pending_.cyclic[i]) {
            item.tokens = nullptr;
            item.count = 0;
        }
        pending_.stack.pop_back();
        pending_.state[i] = 2;
    }

    const CustomProperties* computeVars(const CustomProperties* inherited)
    {
        varDecls_.clear();
        for (const Applied& a : applied)
            if (a.decl->id == PropertyId::Custom)
                varDecls_.emplace_back(a.decl, a.tokens);
        for (const VarsEntry& e : varsCache_)
            if (e.valid && e.inherited == inherited && e.decls == varDecls_)
                return e.result;
        VarsEntry& e = varsCache_[varsNext_];
        varsNext_ = (varsNext_ + 1) % varsCache_.size();
        e.result = computeVarsUncached(inherited);
        e.inherited = inherited;
        e.decls.swap(varDecls_);
        e.valid = true;
        return e.result;
    }

    const CustomProperties* computeVarsUncached(const CustomProperties* inherited)
    {
        // The custom declarations that win, by name: the last in cascade order.
        auto& winners = pending_.winners;
        winners.clear();
        for (const Applied& a : applied)
            if (a.decl->id == PropertyId::Custom)
                winners.push_back(&a);
        // Registered properties that do not inherit: the parent's values of them are taken away. Only the top table
        // of a chain can hold such values, as each element takes away those of its parent.
        resets_.clear();
        if (anyNonInherited && inherited)
            for (std::uint32_t k = 0; k < inherited->count; ++k) {
                const CustomProperty& p = inherited->items[k];
                auto it = p.tokens ? registered.find(p.name.data()) : registered.end();
                if (it != registered.end() && !it->second.inherits)
                    resets_.push_back(p.name);
            }
        if (winners.empty() && resets_.empty())
            return inherited;
        std::stable_sort(winners.begin(), winners.end(),
                         [](const Applied* a, const Applied* b) { return a->decl->custom.data() < b->decl->custom.data(); });
        std::size_t n = 0;
        for (std::size_t i = 0; i < winners.size(); ++i)
            if (i + 1 == winners.size() || winners[i + 1]->decl->custom != winners[i]->decl->custom)
                winners[n++] = winners[i];
        winners.resize(n);
        // The element's own values, sorted by name pointer; the inherited ones stay in `inherited`.
        auto& items = pending_.items;
        items.clear();
        for (const Applied* w : winners)
            items.push_back(CustomProperty{w->decl->custom, nullptr, 0});
        pending_.state.assign(n, 0);
        pending_.cyclic.assign(n, 0);
        pending_.stack.clear();
        pending_.inherited = inherited;
        resolvingVars_ = true;
        for (std::size_t i = 0; i < n; ++i)
            if (pending_.state[i] == 0)
                resolveVar(i);
        resolvingVars_ = false;
        if (!resets_.empty()) {
            const std::size_t own = items.size();
            for (Atom r : resets_)
                if (std::none_of(items.begin(), items.begin() + std::ptrdiff_t(own), [&](const CustomProperty& p) { return p.name == r; }))
                    items.push_back(CustomProperty{r, nullptr, 0});
            std::sort(items.begin(), items.end(), [](const CustomProperty& a, const CustomProperty& b) { return a.name.data() < b.name.data(); });
        }
        // Values that are the inherited ones already (a rule for every element, such as "* { --x: 0 }") stay out, so
        // that the element can share its parent's table.
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [&](const CustomProperty& p) {
                                       const CustomProperty* old = findCustomProperty(inherited, p.name);
                                       return old ? old->tokens == p.tokens && old->count == p.count : !p.tokens;
                                   }),
                    items.end());
        if (items.empty())
            return inherited;
        const CustomProperties* parent = inherited;
        if (parent && parent->depth >= 16) {
            // A deep chain becomes one table, so that lookups stay short.
            for (const CustomProperties* v = parent; v; v = v->parent)
                items.insert(items.end(), v->items, v->items + v->count);
            // By name; of the same name the nearest table's value comes first, and stays.
            std::stable_sort(items.begin(), items.end(),
                             [](const CustomProperty& a, const CustomProperty& b) { return a.name.data() < b.name.data(); });
            items.erase(std::unique(items.begin(), items.end(),
                                    [](const CustomProperty& a, const CustomProperty& b) { return a.name == b.name; }),
                        items.end());
            items.erase(std::remove_if(items.begin(), items.end(), [](const CustomProperty& p) { return !p.tokens; }), items.end());
            parent = nullptr;
            if (items.empty())
                return nullptr;
        }
        auto* result = static_cast<CustomProperties*>(
            arena.allocate(sizeof(CustomProperties) + sizeof(CustomProperty) * (items.size() - 1), alignof(CustomProperties)));
        result->parent = parent;
        result->depth = parent ? parent->depth + 1 : 1;
        result->count = std::uint32_t(items.size());
        std::copy(items.begin(), items.end(), result->items);
        return result;
    }

    // ---- computing ----

    ComputedStyle* compute(const Element& element, const ComputedStyle* parentStyle, const std::vector<const RuleRef*>& rules,
                           const css::DeclarationBlock* inlineStyle, const css::DeclarationBlock* hints, bool pseudo,
                           const std::vector<Applied>* keyframe = nullptr)
    {
        static const ComputedStyle& initial = StyleResolver::initialStyle();
        const ComputedStyle& parent = parentStyle ? *parentStyle : initial;
        auto* s = arena.create<ComputedStyle>(initial);
        if (parentStyle)
            inheritFrom(*s, parent);
        orderDeclarations(rules, inlineStyle, hints);
        s->vars = computeVars(parent.vars);

        // The winner of each longhand.
        static thread_local std::vector<const Applied*> winner;
        // Shorthands with var(): expanded once each, here.
        struct Expanded
        {
            std::vector<Token> tokens;
            std::vector<std::pair<PropertyId, std::pair<std::uint32_t, std::uint32_t>>> parts;
            bool valid = false;
        };
        std::vector<Expanded> expanded;
        static thread_local std::vector<Applied> shorthandApplied;
        auto pick = [&] {
            winner.assign(css::kLonghandCount, nullptr);
            expanded.clear();
            shorthandApplied.clear();
            shorthandApplied.reserve(applied.size());
            for (const Applied& a : applied) {
                const PropertyId id = a.decl->id;
                if (css::isLonghand(id)) {
                    winner[std::size_t(id)] = &a;
                } else if (css::isShorthand(id)) {
                    Expanded ex;
                    const bool ok = substitute(a.tokens + a.decl->begin, a.decl->count, s->vars, ex.tokens, 0);
                    if (ok) {
                        // Trim the ends.
                        while (!ex.tokens.empty() && isWs(ex.tokens.back()))
                            ex.tokens.pop_back();
                        std::size_t lead = 0;
                        while (lead < ex.tokens.size() && isWs(ex.tokens[lead]))
                            ++lead;
                        ex.tokens.erase(ex.tokens.begin(), ex.tokens.begin() + std::ptrdiff_t(lead));
                        ex.tokens.reserve(ex.tokens.size() + 16);
                        ex.valid = !ex.tokens.empty() &&
                                   css::expandShorthand(id, ex.tokens, 0, std::uint32_t(ex.tokens.size()),
                                                        [&](PropertyId p, std::uint32_t b, std::uint32_t c) {
                                                            ex.parts.push_back({p, {b, c}});
                                                        });
                    }
                    if (!ex.valid) {
                        // Invalid at computed-value time: its longhands are unset.
                        Token unset;
                        unset.type = TokenType::Ident;
                        unset.text = "unset";
                        ex.tokens.assign(1, unset);
                        ex.parts.clear();
                        std::vector<Token> probe(1, unset);
                        css::expandShorthand(id, probe, 0, 1, [&](PropertyId p, std::uint32_t, std::uint32_t) {
                            ex.parts.push_back({p, {0, 1}});
                        });
                    }
                    const std::uint16_t slot = std::uint16_t(expanded.size());
                    expanded.push_back(std::move(ex));
                    Applied copy = a;
                    copy.shorthandSlot = slot;
                    shorthandApplied.push_back(copy);
                    for (const auto& part : expanded.back().parts)
                        winner[std::size_t(part.first)] = &shorthandApplied.back();
                }
            }
        };
        pick();

        Ctx c{*s, parent, arena, &documentUrl, css::LengthContext(), &element};
        c.lc.rootFontSize = rootFontSize;
        c.lc.viewportWidth = env.media.width;
        c.lc.viewportHeight = env.media.height;
        c.lc.usedViewport = &usedViewport;
        // The container query units: the size of the nearest query container in the last layout (a container of the
        // inline size only has no height to give).
        if (usesContainers && env.containers) {
            for (const Element* q = queryContainer(element, std::string()); q; q = queryContainer(*q, std::string())) {
                auto it = env.containers->find(q);
                if (it == env.containers->end())
                    continue;
                if (c.lc.containerWidth < 0)
                    c.lc.containerWidth = it->second.width;
                if (q->style->containerType == ContainerType::Size) {
                    c.lc.containerHeight = it->second.height;
                    break;
                }
            }
        }
        std::bitset<css::kLonghandCount> specified;

        auto run = [&](PropertyId id) {
            const Applied* a = winner[std::size_t(id)];
            if (!a)
                return;
            specified.set(std::size_t(id));
            const Token* t;
            std::size_t n;
            bool fromVar = false;
            if (a->shorthandSlot != 0xFFFF) {
                const Expanded& ex = expanded[a->shorthandSlot];
                auto it = std::find_if(ex.parts.begin(), ex.parts.end(), [&](const auto& p) { return p.first == id; });
                if (it == ex.parts.end())
                    return;
                t = ex.tokens.data() + it->second.first;
                n = it->second.second;
                fromVar = true;
            } else if (a->decl->hasVar) {
                substituted.clear();
                if (!substitute(a->tokens + a->decl->begin, a->decl->count, s->vars, substituted, 0)) {
                    substituted.clear();
                    Token unset;
                    unset.type = TokenType::Ident;
                    unset.text = "unset";
                    substituted.push_back(unset);
                }
                while (!substituted.empty() && isWs(substituted.back()))
                    substituted.pop_back();
                std::size_t lead = 0;
                while (lead < substituted.size() && isWs(substituted[lead]))
                    ++lead;
                t = substituted.data() + lead;
                n = substituted.size() - lead;
                fromVar = true;
            } else {
                t = a->tokens + a->decl->begin;
                n = a->decl->count;
            }
            c.base = a->base;
            int wide = keyword(t, n, {"inherit", "initial", "unset", "revert", "revert-layer"});
            if (wide < 0 && !apply(id, t, n, c)) {
                // Only values from var() can fail here; they act as unset.
                wide = fromVar ? 2 : -1;
                if (wide < 0)
                    return;
            }
            if (wide < 0)
                return;
            const bool inherit = wide == 0 || ((wide == 2 || wide >= 3) && css::isInherited(id));
            if (inherit) {
                copyProperty(id, *s, parent, arena);
            } else {
                copyProperty(id, *s, initial, arena);
                // The colors whose initial value is currentcolor.
                if (id >= PropertyId::BorderTopColor && id <= PropertyId::BorderLeftColor)
                    s->borderColor[int(id) - int(PropertyId::BorderTopColor)] = s->color;
                else if (id == PropertyId::OutlineColor)
                    s->outlineColor = s->color;
                else if (id == PropertyId::TextDecorationColor)
                    s->textDecorationColorCurrent = true;
            }
        };

        // The declarations of a keyframe go after the normal ones (CSS Animations 1, 3).
        if (keyframe) {
            if (!keyframe->empty()) {
                applied.insert(applied.begin() + std::ptrdiff_t(normalEnd), keyframe->begin(), keyframe->end());
                pick();
            }
        } else if (env.animator && !pseudo) {
            // (The animator runs the animations of the element.)
        } else if (!keyframes.empty() && winner[std::size_t(PropertyId::AnimationName)]) {
            // No animation runs here: each that keeps its end state (fill mode forwards or both, finite) adds the
            // declarations of its end keyframe.
            run(PropertyId::AnimationName);
            run(PropertyId::AnimationFillMode);
            run(PropertyId::AnimationIterationCount);
            auto split = [](const char* list, const char* initial) {
                std::vector<std::string_view> out;
                std::string_view v = list ? list : initial;
                for (std::size_t at; (at = v.find(',')) != std::string_view::npos; v.remove_prefix(at + 1))
                    out.push_back(v.substr(0, at));
                out.push_back(v);
                return out;
            };
            const auto names = split(s->animationName, "none");
            const auto fills = split(s->animationFillMode, "none");
            const auto counts = split(s->animationIterationCount, "1");
            std::vector<Applied> ends;
            for (std::size_t i = 0; i < names.size(); ++i) {
                const std::string_view fill = fills[i % fills.size()], count = counts[i % counts.size()];
                if ((fill != "forwards" && fill != "both") || count == "infinite" || count == "0")
                    continue;
                auto it = keyframes.find(std::string(names[i]));
                if (it != keyframes.end() && !it->second.empty() && it->second.back().offset == 1)
                    ends.insert(ends.end(), it->second.back().decls.begin(), it->second.back().decls.end());
            }
            if (!ends.empty()) {
                applied.insert(applied.begin() + std::ptrdiff_t(normalEnd), ends.begin(), ends.end());
                pick();
                specified.reset();
            }
        }

        // Font size first (em of the other properties), then the font, the color, and the rest.
        c.lc.fontSize = parent.fontSize;
        run(PropertyId::FontSize);
        if (env.minimumFontSize > 0 && s->fontSize < env.minimumFontSize)
            s->fontSize = env.minimumFontSize;
        c.lc.fontSize = s->fontSize;
        c.lc.lineHeight = s->fontSize * 1.2f;
        for (PropertyId p : kFontProperties)
            if (p != PropertyId::FontSize)
                run(p);
        FontUnits fontUnits{env.fonts, s};
        if (env.fonts) {
            c.lc.fontUnit = &FontUnits::get;
            c.lc.fontUnitData = &fontUnits;
        }
        run(PropertyId::LineHeight);
        c.lc.lineHeight = s->usedLineHeight(s->fontSize * 1.2f);
        // The color scheme before the colors: dark when the element takes it and the user prefers it, or it is the only one.
        run(PropertyId::ColorScheme);
        {
            const std::uint8_t schemes = s->colorScheme ? s->colorScheme : metaColorScheme;
            s->dark = (schemes & 2) && (env.media.dark || !(schemes & 1));
        }
        run(PropertyId::Color);
        for (std::size_t k = 0; k < css::kLonghandCount; ++k) {
            const PropertyId id = PropertyId(k);
            if (isFontProperty(id) || id == PropertyId::LineHeight || id == PropertyId::Color)
                continue;
            run(id);
        }
        for (PropertyId p : kFontProperties)
            if (specified.test(std::size_t(p))) {
                s->font = nullptr;
                break;
            }

        // currentcolor where nothing was given.
        for (int side = 0; side < 4; ++side)
            if (!specified.test(std::size_t(PropertyId::BorderTopColor) + std::size_t(side)))
                s->borderColor[side] = s->color;
        if (!specified.test(std::size_t(PropertyId::OutlineColor)))
            s->outlineColor = s->color;
        if (s->textDecorationColorCurrent)
            s->textDecorationColor = s->color;

        // A form control with a background or a border of the page has the look that CSS gives, not the native one.
        if (!pseudo && element.isHtml() &&
            (element.hasTag(names::input) || element.hasTag(names::select) || element.hasTag(names::textarea) || element.hasTag(names::button))) {
            static const PropertyId look[] = {
                PropertyId::BackgroundColor, PropertyId::BackgroundImage, PropertyId::BorderTopStyle, PropertyId::BorderRightStyle,
                PropertyId::BorderBottomStyle, PropertyId::BorderLeftStyle, PropertyId::BorderTopWidth, PropertyId::BorderRightWidth,
                PropertyId::BorderBottomWidth, PropertyId::BorderLeftWidth, PropertyId::BorderTopColor, PropertyId::BorderRightColor,
                PropertyId::BorderBottomColor, PropertyId::BorderLeftColor, PropertyId::BorderTopLeftRadius,
                PropertyId::BorderTopRightRadius, PropertyId::BorderBottomRightRadius, PropertyId::BorderBottomLeftRadius,
            };
            const Url* browser = &css::userAgentStyleSheet().baseUrl;
            const Url* quirks = &css::quirksStyleSheet().baseUrl;
            for (PropertyId id : look) {
                const Applied* a = winner[std::size_t(id)];
                if (a && a->base != browser && a->base != quirks)
                    s->controlStyled = true;
            }
            // A button with the look of the page has more padding above and below (as Safari), unless the page gives it.
            const std::string_view type = element.attribute(names::type);
            if (s->controlStyled && (element.hasTag(names::button) ||
                                     (element.hasTag(names::input) && (equalsIgnoringCase(type, "submit") || equalsIgnoringCase(type, "button") ||
                                                                       equalsIgnoringCase(type, "reset"))))) {
                const Applied* top = winner[std::size_t(PropertyId::PaddingTop)];
                const Applied* bottom = winner[std::size_t(PropertyId::PaddingBottom)];
                if (top && top->base == browser)
                    s->padding[0] = Length::fixed(2);
                if (bottom && bottom->base == browser)
                    s->padding[2] = Length::fixed(3);
            }
            // A text field with the look of the page has 1px of padding (a text area: 2px), unless the page gives it:
            // the larger padding of the browser's sheet belongs to the native look.
            static const char* const notText[] = {"submit", "button", "reset", "checkbox", "radio", "range", "color", "file", "image", "hidden"};
            const bool textField = element.hasTag(names::input) &&
                                   std::none_of(std::begin(notText), std::end(notText), [&](const char* t) { return equalsIgnoringCase(type, t); });
            if ((s->controlStyled || (s->appearanceNone && textField)) && (textField || element.hasTag(names::textarea)))
                for (int side = 0; side < 4; ++side)
                    if (const Applied* a = winner[std::size_t(PropertyId::PaddingTop) + std::size_t(side)]; a && a->base == browser)
                        s->padding[side] = Length::fixed(textField ? 1 : 2);
        }
        finish(element, *s, parent, parentStyle == nullptr, pseudo);
        return s;
    }

    /// The OpenType features of font-variant-alternates for the font family of the style: the names are those of the
    /// @font-feature-values rules of the first family that has them.
    const char* fontAlternates(const ComputedStyle& s)
    {
        static const std::pair<const char*, const char*> kTags[] = {
            {"stylistic", "salt"}, {"swash", "swsh"}, {"ornaments", "ornm"}, {"annotation", "nalt"}};
        std::string out;
        const auto add = [&](const std::string& feature) { out += (out.empty() ? "" : ",") + feature; };
        const auto twoDigits = [](int v) { return (v < 10 ? "0" : "") + std::to_string(v); };
        std::string_view rest = s.fontAlternatesText;
        while (!rest.empty()) {
            // (One entry: "kind(name, name)" or "historical-forms".)
            const std::size_t open = rest.find('('), space = rest.find(' ');
            if (open == std::string_view::npos || space < open) {
                add("hist=1");
                rest.remove_prefix(space == std::string_view::npos ? rest.size() : space + 1);
                continue;
            }
            const std::string kind(rest.substr(0, open));
            const std::size_t close = rest.find(')', open);
            std::string_view names = rest.substr(open + 1, close - open - 1);
            while (!names.empty()) {
                const std::size_t comma = names.find(", ");
                const std::string name(names.substr(0, comma));
                names.remove_prefix(comma == std::string_view::npos ? names.size() : comma + 2);
                // The families of the style, in their order.
                std::string_view families = s.fontFamily ? s.fontFamily : "";
                while (!families.empty()) {
                    const std::size_t end = families.find(',');
                    std::string family = asciiLower(trimSpace(families.substr(0, end)));
                    families.remove_prefix(end == std::string_view::npos ? families.size() : end + 1);
                    if (family.size() >= 2 && (family.front() == '"' || family.front() == '\''))
                        family = family.substr(1, family.size() - 2);
                    const auto found = fontFeatureValues.find(family + "\n" + kind + "\n" + name);
                    if (found == fontFeatureValues.end())
                        continue;
                    const std::vector<int>& v = found->second;
                    if (kind == "styleset") {
                        for (int set : v)
                            if (set >= 1 && set <= 99)
                                add("ss" + twoDigits(set) + "=1");
                    } else if (kind == "character-variant") {
                        if (v[0] >= 1 && v[0] <= 99)
                            add("cv" + twoDigits(v[0]) + "=" + std::to_string(v.size() > 1 ? v[1] : 1));
                    } else {
                        for (const auto& [css, tag] : kTags)
                            if (kind == css)
                                add(std::string(tag) + "=" + std::to_string(v[0]));
                    }
                    break;
                }
            }
            rest.remove_prefix(std::min(rest.size(), close == std::string_view::npos ? rest.size() : close + 2));
        }
        return out.empty() ? nullptr : arenaString(arena, out);
    }

    void finish(const Element& element, ComputedStyle& s, const ComputedStyle& parent, bool isRoot, bool pseudo)
    {
        // font-variant-alternates: the features of its names for the font family. (As the parent: its features.)
        if (!s.fontAlternatesText) {
            if (s.fontAlternates)
                s.font = nullptr;
            s.fontAlternates = nullptr;
        } else if (isRoot || s.fontAlternatesText != parent.fontAlternatesText || s.fontFamily != parent.fontFamily) {
            const char* features = fontFeatureValues.empty() ? nullptr : fontAlternates(s);
            if ((features == nullptr) != (s.fontAlternates == nullptr) || (features && std::strcmp(features, s.fontAlternates) != 0))
                s.font = nullptr;
            s.fontAlternates = features;
        }
        // The padding of a text field and a text area is a whole number of px (0.25em 0.5em in the browser's sheet).
        if (!pseudo && (element.hasTag(names::input) || element.hasTag(names::textarea)))
            for (int i = 0; i < 4; ++i)
                if (s.padding[i].isFixed() && s.padding[i].px == s.fontSize * (i % 2 ? 0.5f : 0.25f))
                    s.padding[i].px = std::floor(s.padding[i].px);
        // A menu button (<select>) with its native arrow has the padding and the line height of the browser, whatever
        // the page gives: 8px before the text, and the room of the arrow after it (the values of Safari).
        if (!pseudo && element.isHtml() && element.hasTag(names::select)) {
            // A list box: with `multiple`, or with a size above 1. It shows `size` rows (4 without a size).
            long size = 0;
            for (const char ch : trimSpace(element.attribute(names::size))) {
                if (ch < '0' || ch > '9') {
                    size = 0;
                    break;
                }
                size = std::min(size * 10 + (ch - '0'), 1000L);
            }
            if (size > 1 || element.hasAttribute(names::multiple)) {
                s.listRows = std::uint16_t(size > 0 ? size : 4);
                // (The rows scroll in the box; a long row is cut.)
                s.overflowX = Overflow::Hidden;
                s.overflowY = Overflow::Auto;
            }
        }
        if (!pseudo && element.isHtml() && element.hasTag(names::select) && !s.appearanceNone && !s.listRows) {
            const float arrow = s.controlStyled ? std::ceil(5 * s.fontSize / 11 + 16) : s.fontSize < 11 ? 24.f : s.fontSize < 16 ? 23.f : 26.f;
            const float box[4] = {s.controlStyled ? 1.f : 2.f, arrow, s.controlStyled ? 2.f : 3.f, 8};
            for (int i = 0; i < 4; ++i)
                s.padding[i] = Length::fixed(box[i]);
            s.lineHeight = -1;
            s.lineHeightFactor = 0;
            if (s.controlStyled && !(s.minHeight.isFixed() && s.minHeight.px > 18))
                s.minHeight = Length::fixed(18);
        }
        // -webkit-box with -webkit-line-clamp: a block, the vertical box whose lines the clamp counts.
        if (s.webkitBox && s.lineClamp > 0)
            s.display = s.display == Display::InlineFlex ? Display::InlineBlock : Display::FlowRoot;
        s.originalDisplay = s.display;
        if (s.isOutOfFlow())
            s.floating = FloatType::None;
        // Blockification.
        const bool flexOrGridItem = !isRoot && !pseudo &&
                                    (parent.display == Display::Flex || parent.display == Display::InlineFlex ||
                                     parent.display == Display::Grid || parent.display == Display::InlineGrid);
        const bool pseudoInFlex = pseudo && (parent.display == Display::Flex || parent.display == Display::InlineFlex ||
                                             parent.display == Display::Grid || parent.display == Display::InlineGrid);
        if (isRoot || s.isFloating() || s.isOutOfFlow() || flexOrGridItem || pseudoInFlex) {
            switch (s.display) {
            case Display::Inline:
            case Display::InlineBlock:
            case Display::TableRowGroup:
            case Display::TableHeaderGroup:
            case Display::TableFooterGroup:
            case Display::TableRow:
            case Display::TableCell:
            case Display::TableColumn:
            case Display::TableColumnGroup:
            case Display::TableCaption: s.display = Display::Block; break;
            case Display::InlineFlex: s.display = Display::Flex; break;
            case Display::InlineGrid: s.display = Display::Grid; break;
            case Display::InlineTable: s.display = Display::Table; break;
            case Display::Contents:
                if (isRoot)
                    s.display = Display::Block;
                break;
            default: break;
            }
        }
        // Text decorations reach the in-flow inline descendants.
        const bool atomic = s.display == Display::InlineBlock || s.display == Display::InlineFlex ||
                            s.display == Display::InlineGrid || s.display == Display::InlineTable || s.isFloating() ||
                            s.isOutOfFlow();
        if (atomic) {
            s.decorationsInEffect = DecorationNone;
        }
        if (s.textDecorationLine != DecorationNone) {
            s.decorationsInEffect |= s.textDecorationLine;
            s.decorationColorInEffect = s.textDecorationColorCurrent ? s.color : s.textDecorationColor;
        }
        if (!pseudo && (element.hasTag(names::a) || element.hasTag(names::area)) && element.hasAttribute(names::href))
            s.isLink = true;
    }
};

StyleResolver::StyleResolver(Document& doc, const StyleEnvironment& env, mem::Arena& arena,
                             const std::vector<std::shared_ptr<css::StyleSheet>>& sheets)
    : impl_(std::make_unique<Impl>(doc, env, arena))
{
    registerStyleValidator();
    impl_->documentUrl = doc.baseUrl();
    impl_->addSheet(css::userAgentStyleSheet(), true, 0);
    if (doc.quirksMode)
        impl_->addSheet(css::quirksStyleSheet(), true, 0);
    for (const auto& sheet : sheets)
        if (sheet)
            impl_->addSheet(*sheet, false, 0);
}

StyleResolver::~StyleResolver() = default;

const ComputedStyle& StyleResolver::initialStyle()
{
    static const ComputedStyle s = makeInitial();
    return s;
}

ComputedStyle* StyleResolver::inheritOnly(const ComputedStyle& parent)
{
    auto* s = impl_->arena.create<ComputedStyle>(initialStyle());
    inheritFrom(*s, parent);
    return s;
}

bool StyleResolver::viewportChanges(float width, float height)
{
    Impl& impl = *impl_;
    impl.env.media.width = width;
    impl.env.media.height = height;
    if (impl.usedViewport)
        return true;
    for (const auto& [list, held] : impl.mediaResults)
        if (css::evaluate(*list, impl.env.media) != held)
            return true;
    for (const auto& [list, held] : impl.mediaResultsOwned)
        if (css::evaluate(list, impl.env.media) != held)
            return true;
    return false;
}

bool StyleResolver::usesContainerQueries() const
{
    return impl_->usesContainers;
}

bool StyleResolver::testsAttribute(std::string_view name) const
{
    return impl_->testedAttributes.count(css::featureHash('[', name)) != 0;
}

const ComputedStyle* StyleResolver::resolve(Element& element, const ComputedStyle* parent)
{
    Impl& m = *impl_;
    m.collect(element);
    m.sortRules(m.matched);
    std::unique_ptr<css::DeclarationBlock, void (*)(css::DeclarationBlock*)> hints(nullptr, css::destroyDeclarationBlock);
    std::string hintText = hintsFor(element);
    if (!hintText.empty())
        hints.reset(css::parseDeclarationBlock(hintText, m.doc));
    ComputedStyle* style = m.compute(element, parent, m.matched, element.inlineStyle(), hints.get(), false);
    // (A container without @container rules too: the container query units need its size.)
    if (style->containerType != ContainerType::Normal)
        m.usesContainers = true;
    if (m.env.animator) {
        const std::vector<const RuleRef*> matched = m.matched;  // (compute reuses the list)
        m.env.animator->animate(element, *style, m.arena, [&](std::string_view name, StyleAnimator::Keyframes& out) {
            auto it = m.keyframes.find(std::string(name));
            if (it == m.keyframes.end() || it->second.empty())
                return false;
            const std::vector<Impl::KeyframeDecls>* frames = &it->second;
            out.offsets.clear();
            for (const Impl::KeyframeDecls& f : *frames)
                out.offsets.push_back(f.offset);
            out.style = [&m, &element, parent, matched, frames, h = hints.get()](std::size_t index) -> const ComputedStyle* {
                return m.compute(element, parent, matched, element.inlineStyle(), h, false, &(*frames)[index].decls);
            };
            return true;
        });
    }
    if (!parent)
        m.rootFontSize = style->fontSize;
    element.style = style;
    element.beforeStyle = element.afterStyle = nullptr;
    if (ElementRare* r = element.rareIfExists()) {
        r->placeholderStyle = r->thumbStyle = r->trackStyle = nullptr;
        r->barStyle = r->barThumbStyle = r->barTrackStyle = r->barCornerStyle = nullptr;
    }
    if (style->display == Display::None)
        return style;
    auto pseudo = [&](std::vector<const RuleRef*>& rules) -> const ComputedStyle* {
        if (rules.empty())
            return nullptr;
        m.sortRules(rules);
        // The rule lists are reused by compute: copy them first.
        std::vector<const RuleRef*> copy = rules;
        ComputedStyle* ps = m.compute(element, style, copy, nullptr, nullptr, true);
        if (!ps->content || ps->display == Display::None)
            return nullptr;
        return ps;
    };
    std::vector<const RuleRef*> before = m.before, after = m.after;
    if (!m.scrollbar.empty()) {
        // ::-webkit-scrollbar with display: none or no width: the element has no scroll bars. Else the bars have the
        // look of the page: the sizes of this style (auto: 17px, as in Safari), and the styles of the parts.
        std::vector<const RuleRef*> rules = m.scrollbar;
        m.sortRules(rules);
        const ComputedStyle* bar = m.compute(element, style, rules, nullptr, nullptr, true);
        if (bar->display == Display::None || (bar->width.isFixed() && bar->width.px == 0)) {
            style->scrollbarsNone = true;
        } else {
            style->scrollbarWidth = bar->width.isFixed() ? std::max(0.f, bar->width.px) : 17;
            style->scrollbarHeight = bar->height.isFixed() ? std::max(0.f, bar->height.px) : 17;
            ElementRare& rare = element.rare();
            rare.barStyle = bar;
            const auto part = [&](std::vector<const RuleRef*> partRules) -> const ComputedStyle* {
                if (partRules.empty())
                    return nullptr;
                m.sortRules(partRules);
                return m.compute(element, style, partRules, nullptr, nullptr, true);
            };
            rare.barThumbStyle = part(m.barThumb);
            rare.barTrackStyle = part(m.barTrack);
            rare.barCornerStyle = part(m.barCorner);
        }
    }
    element.beforeStyle = pseudo(before);
    element.afterStyle = pseudo(after);
    if (!m.placeholder.empty() && element.hasAttribute(names::placeholder)) {
        std::vector<const RuleRef*> rules = m.placeholder;
        m.sortRules(rules);
        element.rare().placeholderStyle = m.compute(element, style, rules, nullptr, nullptr, true);
    }
    // The parts of a search field and of a number field. The glass belongs to the native look and takes room before the
    // text; the native look of a number field has half of the padding on the right. Both are as wide as a text field.
    if (element.isHtml() && element.hasTag(names::input)) {
        const std::string_view type = element.attribute(names::type);
        const bool search = equalsIgnoringCase(type, "search"), number = equalsIgnoringCase(type, "number");
        if (search || number) {
            const auto hidden = [&](std::vector<const RuleRef*> rules) {
                if (rules.empty())
                    return false;
                m.sortRules(rules);
                const ComputedStyle* part = m.compute(element, style, rules, nullptr, nullptr, true);
                return part->display == Display::None || part->appearanceNone;
            };
            const bool native = !style->appearanceNone && !style->controlStyled;
            const bool noCancel = hidden(m.cancel), noDecoration = hidden(m.decoration), noSpin = hidden(m.spin);
            if (search && !style->appearanceTextfield)
                style->fieldParts = std::uint8_t((noCancel ? 0 : FieldClear) | (native && !noDecoration ? FieldGlass : 0));
            if (number && !noSpin)
                style->fieldParts = FieldArrows;
            // (Safari: a search field with a size attribute has the room of its parts more than a text field of that
            // size; without the attribute it is as wide as a text field.)
            const float f = style->fontSize;
            std::string_view size = trimSpace(element.attribute(names::size));
            if (search && !size.empty() && std::all_of(size.begin(), size.end(), isAsciiDigit) && size.find_first_not_of('0') != size.npos)
                style->fieldWidthAdjust = ((style->fieldParts & FieldClear) ? f : 0) + ((style->fieldParts & FieldGlass) ? f : 0);
            if ((style->fieldParts & FieldGlass) && style->padding[3].isFixed()) {
                const float room = searchIconRoom(f);
                style->padding[3] = Length::fixed(style->padding[3].px + room);
                style->fieldWidthAdjust -= room;
            }
            if (number && native && style->padding[1].isFixed()) {
                const float all = style->padding[1].px;
                style->padding[1] = Length::fixed(std::floor(all / 2));
                style->fieldWidthAdjust += all - std::floor(all / 2);
            }
        }
    }
    // The parts of a range field (the lists are copied: compute reuses them).
    if (!m.thumb.empty() || !m.track.empty()) {
        std::vector<const RuleRef*> thumb = m.thumb, track = m.track;
        m.sortRules(thumb);
        m.sortRules(track);
        if (!thumb.empty())
            element.rare().thumbStyle = m.compute(element, style, thumb, nullptr, nullptr, true);
        if (!track.empty())
            element.rare().trackStyle = m.compute(element, style, track, nullptr, nullptr, true);
    }
    return style;
}

void StyleResolver::resolveDocument()
{
    Document& doc = impl_->doc;
    Element* root = doc.documentElement();
    // (A pass before this one: its tables were in the arena.)
    impl_->varsCache_ = {};
    impl_->rootFontSize = impl_->env.rootFontSize;
    // <meta name="color-scheme">: the schemes of the page (the last one in the document).
    for (Node* n = doc.firstChild(); n; n = n->traverseNext()) {
        const Element* e = toElement(n);
        if (!e || !e->hasTag(names::meta) || !equalsIgnoringCase(e->attribute(names::name), "color-scheme"))
            continue;
        const std::string content = asciiLower(e->attribute(names::content));
        impl_->metaColorScheme = std::uint8_t((content.find("light") != std::string::npos ? 1 : 0) |
                                              (content.find("dark") != std::string::npos ? 2 : 0));
    }
    // Every element gets a new style or none: the previous arena is about to be reused.
    for (Node* n = doc.firstChild(); n; n = n->traverseNextShadowIncluding()) {
        if (Element* e = toElement(n)) {
            e->style = e->beforeStyle = e->afterStyle = nullptr;
            e->box = nullptr;
        }
    }
    if (!root)
        return;
    resolve(*root, nullptr);
    resolveBelow(*root, css::AncestorFilter());
}

std::uint8_t StyleResolver::structure() const
{
    return impl_->structure.reads;
}

std::uint8_t StyleResolver::structureChains() const
{
    return impl_->structure.chain;
}

bool StyleResolver::structureReads(const Element& element, std::uint8_t what) const
{
    const StructureNotes& s = impl_->structure;
    if (s.unkeyed & what)
        return true;
    if (!(s.reads & what))
        return false;
    auto in = [&s, what](std::uint32_t h) {
        const auto it = s.keys.find(h);
        return it != s.keys.end() && (it->second & what);
    };
    if (in(css::featureHash('t', element.localName().view())) || (element.id() && in(css::featureHash('#', element.id().view()))))
        return true;
    for (Atom c : element.classes())
        if (in(css::featureHash('.', c.view())))
            return true;
    return false;
}

std::optional<Element*> StyleResolver::hasRootOfTree(const Node& node, Node& parent, bool states) const
{
    const Impl& m = *impl_;
    if (m.hasNotes.empty())
        return std::nullopt;
    std::vector<bool> reads(m.hasNotes.size());
    bool any = false;
    auto mark = [&](std::size_t k) { any = reads[k] = true; };
    for (std::size_t k = 0; k < m.hasNotes.size(); ++k) {
        const HasNote& note = m.hasNotes[k];
        // (Text: only :empty reads it.)
        if ((note.reads & (node.isElement() ? 0xFF : ReadsEmpty)) || (states && (note.state || note.pointer)))
            mark(k);
    }
    // The last element of the argument is in the nodes that come or go, unless the argument reads a place.
    std::vector<std::uint32_t> features;
    for (const Node* n = &node; n; n = n->traverseNextShadowIncluding(&node)) {
        const Element* e = toElement(n);
        if (!e)
            continue;
        featuresOf(*e, features);
        auto look = [&](std::uint32_t key) {
            if (auto it = m.hasBySubject.find(key); it != m.hasBySubject.end())
                for (std::size_t k : it->second)
                    if (!reads[k] && !m.hasNotes[k].freshNever && meets(features, m.hasNotes[k].subject))
                        mark(k);
        };
        look(0);
        for (std::uint32_t h : features)
            look(h);
    }
    return any ? impl_->hasRoot(parent, reads) : std::nullopt;
}

std::optional<Element*> StyleResolver::hasRootOfAttribute(const Element& element, Atom name, const std::string* before) const
{
    const Impl& m = *impl_;
    if (m.hasNotes.empty() || !element.parent())
        return std::nullopt;
    // What changed: the attribute, and the classes or the id that came or went.
    std::vector<std::uint32_t> changed{css::featureHash('[', name.view())};
    if (name == names::class_) {
        std::vector<std::uint32_t> old, now;
        if (before)
            forEachToken(*before, [&](std::string_view c) { old.push_back(css::featureHash('.', c)); });
        for (Atom c : element.classes())
            now.push_back(css::featureHash('.', c.view()));
        for (std::uint32_t h : old)
            if (!contains(now, h))
                changed.push_back(h);
        for (std::uint32_t h : now)
            if (!contains(old, h))
                changed.push_back(h);
    } else if (name == names::id) {
        if (before)
            changed.push_back(css::featureHash('#', *before));
        changed.push_back(css::featureHash('#', element.attribute(name)));
    }
    std::vector<bool> reads(m.hasNotes.size());
    bool any = false;
    std::vector<std::uint32_t> features;
    for (std::size_t k = 0; k < m.hasNotes.size(); ++k) {
        const HasNote& note = m.hasNotes[k];
        bool found = note.state;
        if (!found && std::any_of(changed.begin(), changed.end(), [&](std::uint32_t h) { return contains(note.tested, h); })) {
            // The last element of the argument is the element (before or after the change) or below it, unless the
            // argument reads a place.
            found = note.reads != 0;
            for (const Node* n = &element; n && !found; n = n->traverseNextShadowIncluding(&element)) {
                const Element* e = toElement(n);
                if (!e)
                    continue;
                featuresOf(*e, features);
                if (e == &element)
                    features.insert(features.end(), changed.begin(), changed.end());
                found = meets(features, note.subject);
            }
        }
        if (found)
            any = reads[k] = true;
    }
    return any ? impl_->hasRoot(const_cast<Node&>(*element.parent()), reads) : std::nullopt;
}

std::optional<Element*> StyleResolver::hasRootOfState(const Element& element) const
{
    const Impl& m = *impl_;
    std::vector<bool> reads(m.hasNotes.size());
    bool any = false;
    for (std::size_t k = 0; k < m.hasNotes.size(); ++k)
        if (m.hasNotes[k].state || m.hasNotes[k].pointer)
            any = reads[k] = true;
    return any && element.parent() ? impl_->hasRoot(const_cast<Node&>(*element.parent()), reads) : std::nullopt;
}

void StyleResolver::forgetScopes(Node& node)
{
    for (Node* n = &node; n; n = n->traverseNextShadowIncluding(&node))
        if (n->isShadowRoot())
            impl_->scopes.erase(n);
}

bool StyleResolver::resolveSubtree(Element& element)
{
    // The element's ancestors in the flat tree: the host above a shadow tree, the slot above a child of a host.
    std::vector<Element*> ancestors;
    for (Element* e = &element;;) {
        Node* p = e->parent();
        if (!p)
            return false;
        if (p->isDocument())
            break;
        Element* up = p->isShadowRoot() ? static_cast<DocumentFragment*>(p)->host() : toElement(p);
        if (up && up->shadowRoot() && !p->isShadowRoot()) {
            up = assignedSlot(*e);
            if (!up)
                return true;  // (no slot shows it: it has no style)
        }
        if (!up)
            return false;
        ancestors.push_back(up);
        e = up;
    }
    if (ancestors.empty())
        return false;
    // Under display: none (or not computed yet), the element has no style; it keeps none.
    for (Element* a : ancestors)
        if (!a->style || a->style->display == Display::None)
            return true;
    // The old styles below go: an element under display: none has none.
    for (Node* n = element.firstChild(); n; n = n->traverseNextShadowIncluding(&element))
        if (Element* e = toElement(n))
            e->style = e->beforeStyle = e->afterStyle = nullptr;
    css::AncestorFilter above;
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it)
        above.addElement(**it);
    impl_->filter = &above;
    resolve(element, ancestors.front()->style);
    impl_->filter = nullptr;
    resolveBelow(element, above);
    return true;
}

void StyleResolver::resolveBelow(Element& top, const css::AncestorFilter& above)
{
    // The flat tree (shadow trees and slots in place), without recursion: a page can nest elements deeper than the
    // stack allows.
    // Each element on the stack carries the filter of its children's ancestors (selector matching skips rules
    // whose ancestors cannot be there).
    struct Entry
    {
        Element* element;
        css::AncestorFilter below;
    };
    std::vector<Entry> stack;
    if (top.style->display != Display::None) {
        stack.push_back(Entry{&top, above});
        stack.back().below.addElement(top);
    }
    while (!stack.empty()) {
        const Entry parent = stack.back();
        stack.pop_back();
        impl_->filter = &parent.below;
        forEachFlatChild(*parent.element, [&](Node& n) {
            Element* e = toElement(&n);
            if (!e)
                return;
            resolve(*e, parent.element->style);
            if (e->style->display != Display::None) {
                stack.push_back(Entry{e, parent.below});
                stack.back().below.addElement(*e);
            }
        });
        impl_->filter = nullptr;
    }
}

// ---------------------------------------------------------------------------------------------- validation ---

bool validateStyleValue(PropertyId id, const Token* tokens, std::size_t count)
{
    if (isCssWide(tokens, count))
        return true;
    static thread_local mem::Arena* arena = new mem::Arena();
    ComputedStyle s = StyleResolver::initialStyle();
    Ctx c{s, StyleResolver::initialStyle(), *arena, nullptr, css::LengthContext(), nullptr};
    // Borders do not take "auto" (it is valid for outline-style only).
    const bool ok = apply(id, tokens, count, c) &&
                    !(id >= PropertyId::BorderTopStyle && id <= PropertyId::BorderLeftStyle && keyword(tokens, count, {"auto"}) == 0);
    arena->reset();
    return ok;
}

void registerStyleValidator() { css::setValueValidator(&validateStyleValue); }

namespace {

bool sameText(const char* a, const char* b) { return a == b || (a && b && std::strcmp(a, b) == 0); }

/// The same length; `now` then gets the expression of `before` (the same terms at another place of the arena).
bool sameLength(Length& now, const Length& before)
{
    if (now.kind != before.kind || now.px != before.px || now.percent != before.percent)
        return false;
    if (now.expr != before.expr) {
        const css::LengthExpression* x = now.expr;
        const css::LengthExpression* y = before.expr;
        if (!x || !y || x->op != y->op || x->count != y->count || std::memcmp(x->px, y->px, sizeof x->px) != 0 ||
            std::memcmp(x->percent, y->percent, sizeof x->percent) != 0)
            return false;
        now.expr = before.expr;
    }
    return true;
}

bool sameTracks(const GridTrackList* a, const GridTrackList* b)
{
    if (a == b)
        return true;
    if (!a || !b || a->count != b->count || a->autoRepeatAt != b->autoRepeatAt || a->autoRepeatCount != b->autoRepeatCount ||
        a->nameCount != b->nameCount)
        return false;
    for (std::uint16_t i = 0; i < a->count; ++i) {
        const GridTrack& x = a->tracks[i];
        const GridTrack& y = b->tracks[i];
        if (x.kind != y.kind || x.value != y.value || x.minKind != y.minKind || x.minValue != y.minValue || x.hasMin != y.hasMin)
            return false;
        if (x.length != y.length) {
            if (!x.length || !y.length)
                return false;
            Length copy = *x.length;
            if (!sameLength(copy, *y.length))
                return false;
        }
    }
    for (std::uint16_t i = 0; i < a->nameCount; ++i)
        if (a->names[i].line != b->names[i].line || !sameText(a->names[i].name, b->names[i].name))
            return false;
    return true;
}

}  // namespace

bool sameLayout(const ComputedStyle& before, const ComputedStyle& now)
{
    static_assert(std::is_trivially_copyable<ComputedStyle>::value, "sameLayout compares the bytes of the styles");
    // `now` with the values of `before` for all that layout does not read; then the two must be the same bytes.
    // (A field that this list does not name counts for layout: a new field is safe by default.)
    ComputedStyle t = now;
    const ComputedStyle& a = before;
    t.color = a.color;
    t.cursor = a.cursor;
    t.pointerEventsNone = a.pointerEventsNone;
    t.userSelectNone = a.userSelectNone;
    t.textShadow = a.textShadow;
    t.svg = a.svg;
    t.vars = a.vars;
    t.opacity = a.opacity;
#if WEBKIT_WITH_CLIP_PATH
    t.clipPath = a.clipPath;
#endif
#if WEBKIT_WITH_FILTERS
    t.filter = a.filter;
    t.backdropFilter = a.backdropFilter;
#endif
    for (int i = 0; i < 4; ++i)
        t.borderColor[i] = a.borderColor[i];
    t.outlineWidth = a.outlineWidth;
    t.outlineStyle = a.outlineStyle;
    t.outlineColor = a.outlineColor;
    t.outlineOffset = a.outlineOffset;
    t.backgroundColor = a.backgroundColor;
    t.backgroundImage = a.backgroundImage;
    t.backgroundMore = a.backgroundMore;
    t.backgroundRepeat = a.backgroundRepeat;
    t.backgroundPositionX = a.backgroundPositionX;
    t.backgroundPositionY = a.backgroundPositionY;
    t.backgroundSizeKind = a.backgroundSizeKind;
    t.backgroundSizeW = a.backgroundSizeW;
    t.backgroundSizeH = a.backgroundSizeH;
    t.backgroundClip = a.backgroundClip;
    t.textDecorationLine = a.textDecorationLine;
    t.textDecorationColor = a.textDecorationColor;
    t.textDecorationColorCurrent = a.textDecorationColorCurrent;
    t.decorationsInEffect = a.decorationsInEffect;
    t.decorationColorInEffect = a.decorationColorInEffect;
    t.boxShadow = a.boxShadow;
    // A transform moves no box. (That a box has one counts: it then holds its fixed and absolute boxes. The scrollable
    // area follows transforms: Page::keepBoxes measures it again.)
    if (a.transformed() == t.transformed()) {
        t.transform = a.transform;
        t.translate = a.translate;
        t.rotate = a.rotate;
        t.scale = a.scale;
        t.transformOriginX = a.transformOriginX;
        t.transformOriginY = a.transformOriginY;
#if WEBKIT_WITH_TRANSFORMS_3D
        t.transformOriginZ = a.transformOriginZ;
        t.perspective = a.perspective;
        t.perspectiveOriginX = a.perspectiveOriginX;
        t.perspectiveOriginY = a.perspectiveOriginY;
        t.preserve3d = a.preserve3d;
        t.backfaceHidden = a.backfaceHidden;
#endif
    }
    t.animationName = a.animationName;
    t.animationFillMode = a.animationFillMode;
    t.animationIterationCount = a.animationIterationCount;
    t.animationDuration = a.animationDuration;
    t.animationDelay = a.animationDelay;
    t.animationTiming = a.animationTiming;
    t.animationDirection = a.animationDirection;
    t.animationPlayState = a.animationPlayState;
    t.transitionProperty = a.transitionProperty;
    t.transitionDuration = a.transitionDuration;
    t.transitionDelay = a.transitionDelay;
    t.transitionTiming = a.transitionTiming;
    t.font = a.font;
    // Text and lists that layout reads: the same content in another place of the arena is the same value.
    for (const char* ComputedStyle::* text :
         {&ComputedStyle::fontFamily, &ComputedStyle::listStyleString, &ComputedStyle::listStyleImage, &ComputedStyle::fontFeatures,
          &ComputedStyle::fontVariantNumeric, &ComputedStyle::fontVariations, &ComputedStyle::fontAlternatesText,
          &ComputedStyle::fontAlternates, &ComputedStyle::gridAreas,
          &ComputedStyle::gridColumnStartName, &ComputedStyle::gridColumnEndName, &ComputedStyle::gridRowStartName,
          &ComputedStyle::gridRowEndName, &ComputedStyle::content, &ComputedStyle::contentImage, &ComputedStyle::containerName,
          &ComputedStyle::counterReset, &ComputedStyle::counterIncrement, &ComputedStyle::counterSet})
        if (sameText(t.*text, a.*text))
            t.*text = a.*text;
    for (Length ComputedStyle::* length :
         {&ComputedStyle::textIndent, &ComputedStyle::top, &ComputedStyle::right, &ComputedStyle::bottom, &ComputedStyle::left,
          &ComputedStyle::width, &ComputedStyle::height, &ComputedStyle::minWidth, &ComputedStyle::minHeight, &ComputedStyle::maxWidth,
          &ComputedStyle::maxHeight, &ComputedStyle::verticalAlignLength, &ComputedStyle::flexBasis, &ComputedStyle::rowGap,
          &ComputedStyle::columnGap, &ComputedStyle::transformOriginX, &ComputedStyle::transformOriginY})
        sameLength(t.*length, a.*length);
    for (int i = 0; i < 4; ++i) {
        sameLength(t.margin[i], a.margin[i]);
        sameLength(t.padding[i], a.padding[i]);
        sameLength(t.radius[i], a.radius[i]);
    }
    for (const GridTrackList* ComputedStyle::* list :
         {&ComputedStyle::gridColumns, &ComputedStyle::gridRows, &ComputedStyle::gridAutoColumns, &ComputedStyle::gridAutoRows})
        if (sameTracks(t.*list, a.*list))
            t.*list = a.*list;
    return std::memcmp(&t, &a, sizeof t) == 0;
}

void inheritStyle(ComputedStyle& style, const ComputedStyle& parent)
{
    style = StyleResolver::initialStyle();
    inheritFrom(style, parent);
}

// ------------------------------------------------------------------------------------------- computed text ---

namespace {

std::string px(float v) { return formatNumber(v) + "px"; }

std::string lengthText(const Length& l, const char* autoText = "auto")
{
    switch (l.kind) {
    case Length::Fixed: return px(l.px);
    case Length::Percent: return formatNumber(l.percent) + "%";
    case Length::Calc:
        if (l.px == 0)
            return formatNumber(l.percent) + "%";
        return "calc(" + formatNumber(l.percent) + (l.px < 0 ? "% - " : "% + ") + px(std::fabs(l.px)) + ")";
    case Length::None: return "none";
    case Length::MinContent: return "min-content";
    case Length::MaxContent: return "max-content";
    case Length::FitContent: return "fit-content";
    default: return autoText;
    }
}

std::string colorText(Color c) { return css::serializeColor(c); }

// What the model keeps of a gradient: its kind, its angle, its colors and their percent stops.
std::string gradientText(const Gradient& g)
{
    std::string out = std::string(g.repeating ? "repeating-" : "") +
                      (g.radial ? "radial-gradient(" : g.conic ? "conic-gradient(" : "linear-gradient(");
    bool comma = false;
    if (g.conic) {
        std::string start = g.angle != 0 ? "from " + formatNumber(g.angle) + "deg" : "";
        if (g.centerX.kind != Length::Percent || g.centerX.percent != 50 || g.centerY.kind != Length::Percent || g.centerY.percent != 50)
            start += (start.empty() ? "" : " ") + ("at " + lengthText(g.centerX) + " " + lengthText(g.centerY));
        out += start;
        comma = !start.empty();
    } else if (g.toCorner) {
        out += std::string("to ") + (g.angle < 90 || g.angle > 270 ? "top " : "bottom ") + (g.angle < 180 ? "right" : "left");
        comma = true;
    } else if (!g.radial && g.angle != 180) {
        out += formatNumber(g.angle) + "deg";
        comma = true;
    }
    if (g.radial) {
        static const char* const kExtents[] = {"", "closest-side", "closest-corner", "farthest-side"};
        std::string shape = g.extent == 4 ? lengthText(g.radiusX) + (g.circle ? "" : " " + lengthText(g.radiusY)) : g.circle ? "circle" : "";
        if (g.extent > 0 && g.extent < 4)
            shape += (shape.empty() ? "" : " ") + std::string(kExtents[g.extent]);
        if (g.centerX.kind != Length::Percent || g.centerX.percent != 50 || g.centerY.kind != Length::Percent || g.centerY.percent != 50)
            shape += (shape.empty() ? "" : " ") + ("at " + lengthText(g.centerX) + " " + lengthText(g.centerY));
        out += shape;
        comma = !shape.empty();
    }
    for (std::size_t k = 0; k < g.count; ++k) {
        if (comma)
            out += ", ";
        out += colorText(g.colors[k]);
        if (g.stops[k] >= 0 && g.stopPx[k] != 0 && g.stops[k] != 0)
            out += " calc(" + formatNumber(g.stops[k] * 100) + "% " + (g.stopPx[k] < 0 ? "- " : "+ ") + formatNumber(std::abs(g.stopPx[k])) + "px)";
        else if (g.stops[k] >= 0 && g.stopPx[k] != 0)
            out += " " + formatNumber(g.stopPx[k]) + "px";
        else if (g.stops[k] >= 0)
            out += " " + formatNumber(g.stops[k] * 100) + "%";
        comma = true;
    }
    return out + ")";
}

const char* displayText(Display d)
{
    static const char* names[] = {"none", "inline", "block", "inline-block", "list-item", "flex", "inline-flex", "grid",
                                  "inline-grid", "table", "inline-table", "table-row-group", "table-header-group",
                                  "table-footer-group", "table-row", "table-cell", "table-column", "table-column-group",
                                  "table-caption", "contents", "flow-root", "inline", "inline"};
    return names[int(d)];
}

const char* borderStyleText(BorderStyle b)
{
    static const char* names[] = {"none", "hidden", "dotted", "dashed", "solid", "double", "groove", "ridge", "inset", "outset", "auto"};
    return names[int(b)];
}

const char* alignText(Align a)
{
    static const char* names[] = {"auto", "normal", "stretch", "start", "end", "center", "baseline", "space-between",
                                  "space-around", "space-evenly", "left", "right", "last baseline"};
    return names[int(a)];
}

}  // namespace

std::string transformText(const Transform& t, float width, float height)
{
#if WEBKIT_WITH_TRANSFORMS_3D
    // (1e-6: the rest of a cosine of 90 degrees.)
    Matrix4 full = t.matrix4(width, height);
    for (float& v : full.m)
        v = float(std::round(v * 1e6) / 1e6);
    Transform rounded;
    rounded.full = full;
    if (rounded.deep()) {
        std::string text = "matrix3d(";
        for (int i = 0; i < 16; ++i)
            text += (i ? ", " : "") + formatNumber(full.m[i]);
        return text + ")";
    }
#endif
    float m[6];
    t.matrix(width, height, 0, 0, m);
    std::string out = "matrix(";
    for (int i = 0; i < 6; ++i) {
        if (i)
            out += ", ";
        out += formatNumber(std::round(m[i] * 1e6) / 1e6);  // (no 6.1e-17 for a cosine of 0)
    }
    return out + ")";
}

std::string otherComputedValue(const ComputedStyle& s, PropertyId id, std::string_view property);

std::string pxText(float v)
{
    return px(v);
}

std::string computedValue(const ComputedStyle& s, std::string_view property)
{
    using P = PropertyId;
    const PropertyId id = css::propertyByName(property);
    static const char* sides[] = {"top", "right", "bottom", "left"};
    (void)sides;
    switch (id) {
    case P::Display: return displayText(s.display);
    case P::Position: {
        static const char* n[] = {"static", "relative", "absolute", "fixed", "sticky"};
        return n[int(s.position)];
    }
    case P::Float: return s.floating == FloatType::Left ? "left" : s.floating == FloatType::Right ? "right" : "none";
    case P::Clear: {
        static const char* n[] = {"none", "left", "right", "both"};
        return n[int(s.clear)];
    }
    case P::BoxSizing: return s.boxSizing == BoxSizing::BorderBox ? "border-box" : "content-box";
    case P::Visibility: {
        static const char* n[] = {"visible", "hidden", "collapse"};
        return n[int(s.visibility)];
    }
    case P::OverflowX:
    case P::OverflowY: {
        static const char* n[] = {"visible", "hidden", "clip", "scroll", "auto"};
        return n[int(id == P::OverflowX ? s.overflowX : s.overflowY)];
    }
    case P::ZIndex: return s.zIndexAuto ? "auto" : std::to_string(s.zIndex);
    case P::ContainerType: {
        static const char* n[] = {"normal", "size", "inline-size"};
        return n[int(s.containerType)];
    }
    case P::ContainerName: return s.containerName ? std::string(trimSpace(s.containerName)) : "none";
    case P::AnimationDuration: return s.animationDuration ? s.animationDuration : "0s";
    case P::AnimationDelay: return s.animationDelay ? s.animationDelay : "0s";
    case P::AnimationTimingFunction: return s.animationTiming ? s.animationTiming : "ease";
    case P::AnimationDirection: return s.animationDirection ? s.animationDirection : "normal";
    case P::AnimationPlayState: return s.animationPlayState ? s.animationPlayState : "running";
    case P::TransitionProperty: return s.transitionProperty ? s.transitionProperty : "all";
    case P::TransitionDuration: return s.transitionDuration ? s.transitionDuration : "0s";
    case P::TransitionDelay: return s.transitionDelay ? s.transitionDelay : "0s";
    case P::TransitionTimingFunction: return s.transitionTiming ? s.transitionTiming : "ease";
    case P::AnimationName:
    case P::AnimationFillMode:
    case P::AnimationIterationCount: {
        const char* v = id == P::AnimationName ? s.animationName : id == P::AnimationFillMode ? s.animationFillMode : s.animationIterationCount;
        std::string out = v ? v : id == P::AnimationIterationCount ? "1" : "none";
        for (std::size_t at = out.find(','); at != std::string::npos; at = out.find(',', at + 2))
            out.insert(at + 1, " ");
        return out;
    }
    case P::Opacity: return formatNumber(s.opacity);
    case P::Top: return lengthText(s.top);
    case P::Right: return lengthText(s.right);
    case P::Bottom: return lengthText(s.bottom);
    case P::Left: return lengthText(s.left);
    case P::Width: return lengthText(s.width);
    case P::Height: return lengthText(s.height);
    case P::MinWidth: return lengthText(s.minWidth);
    case P::MinHeight: return lengthText(s.minHeight);
    case P::MaxWidth: return lengthText(s.maxWidth, "none");
    case P::MaxHeight: return lengthText(s.maxHeight, "none");
    case P::MarginTop:
    case P::MarginRight:
    case P::MarginBottom:
    case P::MarginLeft: return lengthText(s.margin[int(id) - int(P::MarginTop)]);
    case P::PaddingTop:
    case P::PaddingRight:
    case P::PaddingBottom:
    case P::PaddingLeft: return lengthText(s.padding[int(id) - int(P::PaddingTop)]);
    case P::BorderTopWidth:
    case P::BorderRightWidth:
    case P::BorderBottomWidth:
    case P::BorderLeftWidth: return px(s.usedBorder(int(id) - int(P::BorderTopWidth)));
    case P::BorderTopStyle:
    case P::BorderRightStyle:
    case P::BorderBottomStyle:
    case P::BorderLeftStyle: return borderStyleText(s.borderStyle[int(id) - int(P::BorderTopStyle)]);
    case P::BorderTopColor:
    case P::BorderRightColor:
    case P::BorderBottomColor:
    case P::BorderLeftColor: return colorText(s.borderColor[int(id) - int(P::BorderTopColor)]);
    case P::BorderTopLeftRadius:
    case P::BorderTopRightRadius:
    case P::BorderBottomRightRadius:
    case P::BorderBottomLeftRadius: return lengthText(s.radius[int(id) - int(P::BorderTopLeftRadius)]);
    case P::OutlineStyle: return borderStyleText(s.outlineStyle);
    case P::OutlineWidth: return px(s.outlineStyle == BorderStyle::None ? 0 : s.outlineWidth);
    case P::OutlineColor: return colorText(s.outlineColor);
    case P::Color: return colorText(s.color);
    case P::BackgroundColor: return colorText(s.backgroundColor);
    case P::BackgroundImage: {
        const auto text = [](const BackgroundImage& image) {
            if (image.url)
                return "url(\"" + std::string(image.url) + "\")";
            return image.gradient ? gradientText(*image.gradient) : std::string("none");
        };
        std::string out = text(s.backgroundImage);
        for (int i = 0; s.backgroundMore && i < s.backgroundMore->images; ++i)
            out += ", " + text(s.backgroundMore->image[i]);
        return out;
    }
    case P::BackgroundPositionX: return lengthText(s.backgroundPositionX);
    case P::BackgroundPositionY: return lengthText(s.backgroundPositionY);
    case P::BackgroundPosition: return lengthText(s.backgroundPositionX) + " " + lengthText(s.backgroundPositionY);
    case P::BackgroundRepeat: {
        static const char* n[] = {"repeat", "repeat-x", "repeat-y", "no-repeat"};
        return n[int(s.backgroundRepeat)];
    }
    case P::BackgroundSize:
        if (s.backgroundSizeKind != BackgroundSizeKind::Lengths)
            return s.backgroundSizeKind == BackgroundSizeKind::Cover ? "cover" : "contain";
        return lengthText(s.backgroundSizeW) +
               (s.backgroundSizeH.kind == Length::Auto ? std::string() : " " + lengthText(s.backgroundSizeH));
    case P::FontFamily: return s.fontFamily;
    case P::FontSize: return px(s.fontSize);
    case P::FontWeight: return std::to_string(s.fontWeight);
    case P::FontStyle: return s.italic ? "italic" : "normal";
    case P::FontVariant: return s.smallCaps ? "small-caps" : "normal";
    case P::LineHeight:
        if (s.lineHeightFactor > 0)
            return px(s.lineHeightFactor * s.fontSize);
        return s.lineHeight >= 0 ? px(s.lineHeight) : "normal";
    case P::TextAlign: {
        static const char* n[] = {"start", "left", "right", "center", "justify", "end"};
        return n[int(s.textAlign)];
    }
    case P::TextDecorationLine: {
        std::string out;
        if (s.textDecorationLine & DecorationUnderline)
            out += "underline";
        if (s.textDecorationLine & DecorationOverline)
            out += out.empty() ? "overline" : " overline";
        if (s.textDecorationLine & DecorationLineThrough)
            out += out.empty() ? "line-through" : " line-through";
        return out.empty() ? "none" : out;
    }
    case P::TextTransform: {
        static const char* n[] = {"none", "uppercase", "lowercase", "capitalize"};
        return n[int(s.textTransform)];
    }
    case P::WhiteSpace: {
        static const char* n[] = {"normal", "pre", "nowrap", "pre-wrap", "pre-line", "break-spaces"};
        return n[int(s.whiteSpace)];
    }
    case P::LetterSpacing: return s.letterSpacing == 0 ? "normal" : px(s.letterSpacing);
    case P::WordSpacing: return px(s.wordSpacing);
    case P::FlexDirection: {
        static const char* n[] = {"row", "row-reverse", "column", "column-reverse"};
        return n[int(s.flexDirection)];
    }
    case P::FlexWrap: {
        static const char* n[] = {"nowrap", "wrap", "wrap-reverse"};
        return n[int(s.flexWrap)];
    }
    case P::FlexGrow: return formatNumber(s.flexGrow);
    case P::FlexShrink: return formatNumber(s.flexShrink);
    case P::FlexBasis: return s.flexBasisContent ? "content" : lengthText(s.flexBasis);
    case P::Order: return std::to_string(s.order);
    case P::JustifyContent: return alignText(s.justifyContent);
    case P::AlignItems: return alignText(s.alignItems);
    case P::AlignSelf: return alignText(s.alignSelf);
    case P::AlignContent: return alignText(s.alignContent);
    case P::RowGap: return lengthText(s.rowGap, "normal");
    case P::ColumnGap: return lengthText(s.columnGap, "normal");
    case P::Cursor: {
        static const char* n[] = {"auto", "default", "pointer", "text", "move", "not-allowed", "wait", "crosshair", "help",
                                  "grab", "grabbing", "ew-resize", "ns-resize", "none"};
        return n[int(s.cursor)];
    }
    case P::PointerEvents: return s.pointerEventsNone ? "none" : "auto";
    case P::ScrollbarWidth: return s.scrollbarsNone ? "none" : "auto";
    case P::MaskImage: {
        if (!s.masked || !s.mask)
            return "none";
        const auto text = [](const BackgroundImage& image) {
            if (image.url)
                return "url(\"" + std::string(image.url) + "\")";
            return image.gradient ? gradientText(*image.gradient) : std::string("none");
        };
        std::string out = text(s.mask->image);
        for (int i = 0; s.mask->more && i < s.mask->more->images; ++i)
            out += ", " + text(s.mask->more->image[i]);
        return out;
    }
    case P::MaskClip:
    case P::MaskOrigin:
    case P::MaskComposite: {
        // A value for each image layer (a list that is shorter starts again).
        static const MaskStyle none;
        const MaskStyle& m = s.mask ? *s.mask : none;
        static const char* boxes[] = {"border-box", "padding-box", "content-box", "no-clip"};
        static const char* composites[] = {"add", "subtract", "intersect", "exclude"};
        const int layers = 1 + (m.more ? m.more->images : 0);
        std::string out;
        for (int i = 0; i < layers; ++i) {
            const std::uint8_t count = !m.more ? 0 : id == P::MaskClip ? m.more->clips : id == P::MaskOrigin ? m.more->origins
                                                                                                             : m.more->composites;
            const int at = i % (count + 1) - 1;  // (-1: the first layer's value)
            if (i)
                out += ", ";
            if (id == P::MaskComposite)
                out += composites[int(at < 0 ? m.composite : m.more->composite[at])];
            else if (id == P::MaskClip)
                out += boxes[int(at < 0 ? m.clip : m.more->clip[at])];
            else
                out += boxes[int(at < 0 ? m.origin : m.more->origin[at])];
        }
        return out;
    }
    case P::Transform: return s.transform ? transformText(*s.transform, 0, 0) : "none";
    case P::Translate: {
        if (!s.translate)
            return "none";
        auto text = [](float fixed, float fraction) {
            return fraction == 0 ? px(fixed)
                   : fixed == 0  ? formatNumber(fraction * 100) + "%"
                                 : "calc(" + formatNumber(fraction * 100) + "% + " + px(fixed) + ")";
        };
        const Transform& t = *s.translate;
#if WEBKIT_WITH_TRANSFORMS_3D
        if (t.full.m[14] != 0)
            return text(t.e, t.ew) + " " + text(t.f, t.fh) + " " + px(t.full.m[14]);
#endif
        return text(t.e, t.ew) + (t.f != 0 || t.fh != 0 ? " " + text(t.f, t.fh) : std::string());
    }
    case P::Rotate:
#if WEBKIT_WITH_TRANSFORMS_3D
        if (s.rotate && s.rotate->opCount == 1 && (s.rotate->ops[0].v[1] != 0 || s.rotate->ops[0].v[2] != 0)) {
            const float* v = s.rotate->ops[0].v;
            const std::string turn = formatNumber(std::round(v[0] * 180 / M_PI * 1e4) / 1e4) + "deg";
            return (v[2] == 0 && v[3] == 0 ? "x" : v[1] == 0 && v[3] == 0 ? "y" : formatNumber(v[1]) + " " + formatNumber(v[2]) + " " + formatNumber(v[3])) + " " + turn;
        }
#endif
        return s.rotate ? formatNumber(std::round(std::atan2(s.rotate->b, s.rotate->a) * 180 / M_PI * 1e4) / 1e4) + "deg" : "none";
    case P::Scale:
#if WEBKIT_WITH_TRANSFORMS_3D
        if (s.scale && s.scale->full.m[10] != 1)
            return formatNumber(s.scale->a) + " " + formatNumber(s.scale->d) + " " + formatNumber(s.scale->full.m[10]);
#endif
        return s.scale ? formatNumber(s.scale->a) + (s.scale->d != s.scale->a ? " " + formatNumber(s.scale->d) : std::string()) : "none";
#if WEBKIT_WITH_TRANSFORMS_3D
    case P::TransformOrigin:
        return lengthText(s.transformOriginX) + " " + lengthText(s.transformOriginY) + (s.transformOriginZ != 0 ? " " + px(s.transformOriginZ) : std::string());
    case P::Perspective: return s.perspective < 0 ? "none" : px(s.perspective);
    case P::PerspectiveOrigin: return lengthText(s.perspectiveOriginX) + " " + lengthText(s.perspectiveOriginY);
    case P::TransformStyle: return s.preserve3d ? "preserve-3d" : "flat";
    case P::BackfaceVisibility: return s.backfaceHidden ? "hidden" : "visible";
#else
    case P::TransformOrigin: return lengthText(s.transformOriginX) + " " + lengthText(s.transformOriginY);
#endif
    case P::Direction: return s.rtl ? "rtl" : "ltr";
    case P::ListStyleType: {
        static const char* n[] = {"none", "disc", "circle", "square", "decimal", "decimal-leading-zero", "lower-alpha",
                                  "upper-alpha", "lower-roman", "upper-roman", "lower-greek", "disclosure-open",
                                  "disclosure-closed", "string"};
        return n[int(s.listStyleType)];
    }
    case P::ListStylePosition: return s.listStyleInside ? "inside" : "outside";
    case P::ListStyleImage: return s.listStyleImage ? "url(\"" + std::string(s.listStyleImage) + "\")" : "none";
    case P::VerticalAlign: {
        static const char* n[] = {"baseline", "sub", "super", "top", "text-top", "middle", "bottom", "text-bottom"};
        return s.verticalAlign == VerticalAlign::Length ? lengthText(s.verticalAlignLength) : n[int(s.verticalAlign)];
    }
    case P::Content: {
        if (!s.content)
            return "none";
        // (A counter is between two \1: see content().)
        std::string out;
        const std::string_view text = s.content;
        for (std::size_t i = 0; i < text.size();) {
            const bool counter = text[i] == '\1';
            const std::size_t end = std::min(text.find('\1', i + 1), text.size());
            std::string part(text.substr(i + (counter ? 1 : 0), end - i - (counter ? 1 : 0)));
            if (counter) {
                const std::size_t a = part.find('\2'), b = part.find('\2', a + 1);
                const std::string style = part.substr(a + 1, b == std::string::npos ? b : b - a - 1);
                part = (b == std::string::npos ? "counter(" + part.substr(0, a) : "counters(" + part.substr(0, a) + ", \"" + part.substr(b + 1) + "\"") +
                       (style == "decimal" ? "" : ", " + style) + ")";
            } else {
                part = "\"" + part + "\"";
            }
            out += (out.empty() ? "" : " ") + part;
            i = end + (counter ? 1 : 0);
        }
        return out.empty() ? "\"\"" : out;
    }
    case P::Custom: {
        if (const CustomProperty* p = findCustomProperty(s.vars, std::string_view(property))) {
            std::string out;
            css::serializeTokens(p->tokens, p->count, out);
            return std::string(trimSpace(out));
        }
        return std::string();
    }
    default: break;
    }
    return otherComputedValue(s, id, property);
}

namespace {

std::string sides(const std::string& t, const std::string& r, const std::string& b, const std::string& l)
{
    if (r != l)
        return t + " " + r + " " + b + " " + l;
    if (t != b)
        return t + " " + r + " " + b;
    return t == r ? t : t + " " + r;
}

std::string pair(const std::string& a, const std::string& b) { return a == b ? a : a + " " + b; }

std::string shadowText(const Shadow* list)
{
    std::string out;
    for (const Shadow* x = list; x; x = x->next) {
        if (!out.empty())
            out += ", ";
        out += colorText(x->color) + " " + px(x->x) + " " + px(x->y) + " " + px(x->blur) + " " + px(x->spread);
        if (x->inset)
            out += " inset";
    }
    return out.empty() ? "none" : out;
}

#if WEBKIT_WITH_CLIP_PATH
std::string clipText(const ClipShape* shape)
{
    if (!shape)
        return "none";
    static const char* const kAreas[] = {"border-box", "padding-box", "content-box", "margin-box"};
    const Length* v = shape->lengths;
    // The fewest of the four values of the sides or the corners.
    const auto four = [](const Length* l) {
        std::string t[4];
        for (int i = 0; i < 4; ++i)
            t[i] = lengthText(l[i]);
        const int n = t[3] != t[1] ? 4 : t[2] != t[0] ? 3 : t[1] != t[0] ? 2 : 1;
        std::string out = t[0];
        for (int i = 1; i < n; ++i)
            out += " " + t[i];
        return out;
    };
    const auto radius = [](const Length& l) { return l.kind == Length::Auto ? std::string("closest-side") : l.kind == Length::None ? std::string("farthest-side") : lengthText(l); };
    std::string out;
    switch (shape->type) {
    case ClipShape::Box: return kAreas[shape->area];
    case ClipShape::Url: return "url(\"#" + std::string(shape->text) + "\")";
    case ClipShape::Inset: {
        out = "inset(" + four(v);
        const std::string h = four(v + 4), vertical = four(v + 8);
        if (h != "0px" || vertical != "0px")
            out += " round " + h + (vertical != h ? " / " + vertical : "");
        break;
    }
    case ClipShape::Circle:
        out = "circle(" + (v[0].kind == Length::Auto ? "" : radius(v[0]) + " ") + "at " + lengthText(v[1]) + " " + lengthText(v[2]);
        break;
    case ClipShape::Ellipse:
        out = "ellipse(" + (v[0].kind == Length::Auto && v[1].kind == Length::Auto ? "" : radius(v[0]) + " " + radius(v[1]) + " ") + "at " + lengthText(v[2]) + " " + lengthText(v[3]);
        break;
    case ClipShape::Polygon:
        out = shape->evenOdd ? "polygon(evenodd" : "polygon(";
        for (int i = 0; i + 1 < shape->count; i += 2)
            out += (i || shape->evenOdd ? ", " : "") + lengthText(v[i]) + " " + lengthText(v[i + 1]);
        break;
    case ClipShape::Path: out = std::string(shape->evenOdd ? "path(evenodd, \"" : "path(\"") + shape->text + "\""; break;
    }
    return out + ")" + (shape->area == ClipShape::BorderBox ? "" : std::string(" ") + kAreas[shape->area]);
}
#endif

#if WEBKIT_WITH_FILTERS
std::string filterText(const FilterStyle* list)
{
    static const char* const kNames[] = {"blur", "brightness", "contrast", "grayscale", "hue-rotate", "invert", "opacity", "saturate", "sepia", "drop-shadow"};
    std::string out;
    for (int i = 0; list && i < list->count; ++i) {
        const FilterFunction& f = list->functions[i];
        out += (i ? " " : "") + std::string(kNames[f.type]) + "(";
        if (f.type == FilterFunction::DropShadow)
            out += colorText(f.color) + " " + px(f.x) + " " + px(f.y) + " " + px(f.value);
        else
            out += f.type == FilterFunction::Blur ? px(f.value) : formatNumber(f.value) + (f.type == FilterFunction::HueRotate ? "deg" : "");
        out += ")";
    }
    return out.empty() ? "none" : out;
}
#endif

std::string tracksText(const GridTrackList* list)
{
    if (!list || list->count == 0)
        return "none";
    auto one = [](GridTrack::Kind kind, float value) -> std::string {
        switch (kind) {
        case GridTrack::Fixed: return px(value);
        case GridTrack::Percent: return formatNumber(value) + "%";
        case GridTrack::Fr: return formatNumber(value) + "fr";
        case GridTrack::MinContent: return "min-content";
        case GridTrack::MaxContent: return "max-content";
        default: return "auto";
        }
    };
    std::string out;
    for (int i = 0; i < list->count; ++i) {
        const GridTrack& t = list->tracks[i];
        if (i)
            out += " ";
        out += t.hasMin ? "minmax(" + one(t.minKind, t.minValue) + ", " + one(t.kind, t.value) + ")" : one(t.kind, t.value);
    }
    return out;
}

/// The initial values of the properties that the engine does not use.
const std::vector<std::pair<std::string_view, std::string_view>>& unusedInitials()
{
    static const std::vector<std::pair<std::string_view, std::string_view>> table = {
        {"will-change", "auto"},
#if !WEBKIT_WITH_TRANSFORMS_3D
        {"backface-visibility", "visible"}, {"perspective", "none"}, {"perspective-origin", "50% 50%"}, {"transform-style", "flat"},
#endif
#if !WEBKIT_WITH_FILTERS || defined(__APPLE__)
        {"backdrop-filter", "none"},
#endif
        {"mix-blend-mode", "normal"}, {"object-position", "50% 50%"}, {"scroll-behavior", "auto"},
        {"overscroll-behavior", "auto"}, {"overscroll-behavior-x", "auto"}, {"overscroll-behavior-y", "auto"},
        {"touch-action", "auto"}, {"writing-mode", "horizontal-tb"},         {"font-variation-settings", "normal"}, {"font-variant-numeric", "normal"},
        {"font-variant-ligatures", "normal"}, {"font-variant-caps", "normal"}, {"font-stretch", "100%"},
        {"text-underline-offset", "auto"}, {"text-underline-position", "auto"},
        {"text-decoration-thickness", "auto"}, {"text-decoration-skip-ink", "auto"}, {"zoom", "1"},
        {"transform-box", "view-box"}, {"empty-cells", "show"}, {"scrollbar-gutter", "auto"},
        {"scrollbar-color", "auto"}, {"scroll-margin-top", "0px"}, {"scroll-margin-right", "0px"}, {"scroll-margin-bottom", "0px"},
        {"scroll-margin-left", "0px"}, {"scroll-padding-top", "auto"}, {"scroll-padding-right", "auto"},
        {"scroll-padding-bottom", "auto"}, {"scroll-padding-left", "auto"}, {"scroll-snap-type", "none"},
        {"scroll-snap-align", "none"}, {"columns", "auto"}, {"column-width", "auto"}, {"column-rule", "0px none"},
        {"break-inside", "auto"}, {"break-before", "auto"}, {"break-after", "auto"}, {"page-break-inside", "auto"},
        {"orphans", "2"}, {"widows", "2"}, {"unicode-bidi", "normal"}, {"text-align-last", "auto"}, {"text-wrap", "wrap"},
        {"white-space-collapse", "collapse"}, {"line-break", "auto"}, {"image-rendering", "auto"}, {"shape-outside", "none"},
        {"offset-path", "none"}, {"mask-type", "luminance"}, {"paint-order", "normal"},
        {"shape-rendering", "auto"}, {"clip-rule", "nonzero"}, {"-webkit-tap-highlight-color", "rgba(0, 0, 0, 0.4)"},
        {"-webkit-text-size-adjust", "auto"}, {"-webkit-overflow-scrolling", "auto"}, {"-webkit-box-orient", "horizontal"},
        {"-webkit-text-stroke-width", "0px"}, {"-webkit-text-stroke", ""}, {"-webkit-text-stroke-color", ""},
        {"border-image", "none"}, {"-webkit-border-image", "none"}, {"-webkit-mask-image", "none"}, {"-webkit-text-fill-color", ""},
        {"block-size", ""}, {"inline-size", ""}, {"min-block-size", ""}, {"min-inline-size", ""}, {"max-block-size", ""},
        {"max-inline-size", ""}, {"margin-inline-start", ""}, {"margin-inline-end", ""}, {"margin-block-start", ""},
        {"margin-block-end", ""}, {"padding-inline-start", ""}, {"padding-inline-end", ""}, {"padding-block-start", ""},
        {"padding-block-end", ""}, {"inset-inline-start", ""}, {"inset-inline-end", ""}, {"inset-block-start", ""},
        {"inset-block-end", ""}, {"border-inline-start-width", ""}, {"border-inline-end-width", ""},
        {"border-block-start-width", ""}, {"border-block-end-width", ""}, {"border-inline-start-color", ""},
        {"border-inline-end-color", ""}, {"border-block-start-color", ""}, {"border-block-end-color", ""},
        {"border-start-start-radius", ""}, {"border-start-end-radius", ""}, {"border-end-start-radius", ""},
        {"border-end-end-radius", ""},
    };
    return table;
}

}  // namespace

std::vector<std::string_view> computedOnlyNames()
{
    std::vector<std::string_view> out;
    for (const auto& entry : unusedInitials())
        out.push_back(entry.first);
    return out;
}

std::string transformOriginText(const ComputedStyle& s, float width, float height)
{
    std::string out = px(s.transformOriginX.resolve(width, 0)) + " " + px(s.transformOriginY.resolve(height, 0));
#if WEBKIT_WITH_TRANSFORMS_3D
    if (s.transformOriginZ != 0)
        out += " " + px(s.transformOriginZ);
#endif
    return out;
}

std::string otherComputedValue(const ComputedStyle& s, PropertyId id, std::string_view property)
{
    using P = PropertyId;
    auto v = [&](const char* name) { return computedValue(s, name); };
    // What a grid line is when its shorthand leaves it out, after the line `from`: the same name, or auto.
    auto gridLineDefault = [](const std::string& from) {
        const bool name = !from.empty() && from != "auto" && from.rfind("span", 0) != 0 &&
                          !(from[0] >= '0' && from[0] <= '9') && from[0] != '-' && from[0] != '+' && from.find(' ') == std::string::npos;
        return name ? from : std::string("auto");
    };
    // A comma list of text, or its initial value.
    auto items = [](const char* list, std::string_view initial) {
        std::vector<std::string> out;
        std::string_view text = list ? std::string_view(list) : initial;
        int depth = 0;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= text.size(); ++i) {
            if (i < text.size() && text[i] == '(')
                ++depth;
            else if (i < text.size() && text[i] == ')')
                --depth;
            else if (i == text.size() || (text[i] == ',' && depth == 0)) {
                out.emplace_back(trimSpace(text.substr(start, i - start)));
                start = i + 1;
            }
        }
        return out;
    };
    switch (id) {
    // ---- shorthands
    case P::Margin: return sides(v("margin-top"), v("margin-right"), v("margin-bottom"), v("margin-left"));
    case P::Padding: return sides(v("padding-top"), v("padding-right"), v("padding-bottom"), v("padding-left"));
    case P::Inset: return sides(v("top"), v("right"), v("bottom"), v("left"));
    case P::BorderWidth:
        return sides(v("border-top-width"), v("border-right-width"), v("border-bottom-width"), v("border-left-width"));
    case P::BorderStyle:
        return sides(v("border-top-style"), v("border-right-style"), v("border-bottom-style"), v("border-left-style"));
    case P::BorderColor:
        return sides(v("border-top-color"), v("border-right-color"), v("border-bottom-color"), v("border-left-color"));
    case P::BorderRadius:
        return sides(v("border-top-left-radius"), v("border-top-right-radius"), v("border-bottom-right-radius"),
                     v("border-bottom-left-radius"));
    case P::BorderTop: return v("border-top-width") + " " + v("border-top-style") + " " + v("border-top-color");
    case P::BorderRight: return v("border-right-width") + " " + v("border-right-style") + " " + v("border-right-color");
    case P::BorderBottom: return v("border-bottom-width") + " " + v("border-bottom-style") + " " + v("border-bottom-color");
    case P::BorderLeft: return v("border-left-width") + " " + v("border-left-style") + " " + v("border-left-color");
    case P::Border: {
        const std::string top = v("border-top");
        return top == v("border-right") && top == v("border-bottom") && top == v("border-left") ? top : std::string();
    }
    case P::Outline: return v("outline-width") + " " + v("outline-style") + " " + v("outline-color");
    case P::Overflow: return pair(v("overflow-x"), v("overflow-y"));
    case P::Gap:
    case P::GridGap: return pair(v("row-gap"), v("column-gap"));
    case P::Flex: return v("flex-grow") + " " + v("flex-shrink") + " " + v("flex-basis");
    case P::FlexFlow: return v("flex-direction") + " " + v("flex-wrap");
    case P::PlaceItems: return pair(v("align-items"), v("justify-items"));
    case P::PlaceContent: return pair(v("align-content"), v("justify-content"));
    case P::PlaceSelf: return pair(v("align-self"), v("justify-self"));
    case P::GridColumn:
    case P::GridRow: {
        const bool row = id == P::GridRow;
        const std::string a = v(row ? "grid-row-start" : "grid-column-start"), b = v(row ? "grid-row-end" : "grid-column-end");
        return b == gridLineDefault(a) ? a : a + " / " + b;
    }
    case P::GridArea: {
        // The shortest form: a line that is what its absence would give is left out, from the end.
        const std::string a = v("grid-row-start"), b = v("grid-column-start"), c = v("grid-row-end"), d = v("grid-column-end");
        if (d != gridLineDefault(b))
            return a + " / " + b + " / " + c + " / " + d;
        if (c != gridLineDefault(a))
            return a + " / " + b + " / " + c;
        return b == gridLineDefault(a) ? a : a + " / " + b;
    }
    case P::GridTemplate:
    case P::Grid: {
        const std::string rows = v("grid-template-rows"), columns = v("grid-template-columns");
        return rows == "none" && columns == "none" ? "none" : rows + " / " + columns;
    }
    case P::TextDecoration: return v("text-decoration-line");
    case P::ListStyle: return v("list-style-position") + " " + v("list-style-image") + " " + v("list-style-type");
    case P::WordWrap: return v("overflow-wrap");
    case P::Container: return v("container-name") == "none" && v("container-type") == "normal" ? "none" : v("container-name") + " / " + v("container-type");
    case P::Font: {
        std::string out;
        if (s.italic)
            out += "italic ";
        if (s.smallCaps)
            out += "small-caps ";
        if (s.fontWeight != 400)
            out += std::to_string(s.fontWeight) + " ";
        out += v("font-size");
        const std::string line = v("line-height");
        if (line != "normal")
            out += " / " + line;
        return out + " " + v("font-family");
    }
    case P::Background:
        return v("background-color") + " " + v("background-image") + " " + v("background-repeat") + " scroll " +
               v("background-position-x") + " " + v("background-position-y") + " / " + v("background-size") + " padding-box " +
               v("background-clip");
    case P::Mask: return v("mask-image");
    case P::Transition: {
        if (!s.transitionProperty && !s.transitionDuration && !s.transitionDelay && !s.transitionTiming)
            return "all";
        const auto names = items(s.transitionProperty, "all"), times = items(s.transitionDuration, "0s"),
                   curves = items(s.transitionTiming, "ease"), waits = items(s.transitionDelay, "0s");
        std::string out;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i)
                out += ", ";
            out += names[i] + " " + times[i % times.size()];
            const std::string& curve = curves[i % curves.size()];
            const std::string& wait = waits[i % waits.size()];
            if (curve != "ease" || wait != "0s")
                out += " " + curve;
            if (wait != "0s")
                out += " " + wait;
        }
        return out;
    }
    case P::Animation: {
        if (!s.animationName || std::string_view(s.animationName) == "none")
            return "none";
        const auto names = items(s.animationName, "none"), times = items(s.animationDuration, "0s"),
                   curves = items(s.animationTiming, "ease"), waits = items(s.animationDelay, "0s"),
                   counts = items(s.animationIterationCount, "1"), directions = items(s.animationDirection, "normal"),
                   fills = items(s.animationFillMode, "none"), states = items(s.animationPlayState, "running");
        std::string out;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i)
                out += ", ";
            out += times[i % times.size()] + " " + curves[i % curves.size()] + " " + waits[i % waits.size()] + " " +
                   counts[i % counts.size()] + " " + directions[i % directions.size()] + " " + fills[i % fills.size()] + " " +
                   states[i % states.size()] + " " + names[i];
        }
        return out;
    }
    case P::MarginInline: return pair(v("margin-left"), v("margin-right"));
    case P::MarginBlock: return pair(v("margin-top"), v("margin-bottom"));
    case P::PaddingInline: return pair(v("padding-left"), v("padding-right"));
    case P::PaddingBlock: return pair(v("padding-top"), v("padding-bottom"));
    case P::InsetInline: return pair(v("left"), v("right"));
    case P::InsetBlock: return pair(v("top"), v("bottom"));
    // ---- longhands
    case P::BackgroundClip: {
        static const char* n[] = {"border-box", "padding-box", "content-box", "text"};
        return n[int(s.backgroundClip)];
    }
    case P::JustifyItems: return alignText(s.justifyItems);
    case P::GridColumnStart:
    case P::GridColumnEnd:
    case P::GridRowStart:
    case P::GridRowEnd: {
        const GridLine& line = id == P::GridColumnStart ? s.gridColumnStart : id == P::GridColumnEnd ? s.gridColumnEnd
                               : id == P::GridRowStart  ? s.gridRowStart : s.gridRowEnd;
        const char* name = id == P::GridColumnStart ? s.gridColumnStartName : id == P::GridColumnEnd ? s.gridColumnEndName
                           : id == P::GridRowStart  ? s.gridRowStartName : s.gridRowEndName;
        if (line.span)
            return "span " + std::to_string(line.span);
        if (name)
            return line.line > 1 ? std::string(name) + " " + std::to_string(line.line) : std::string(name);
        return line.line ? std::to_string(line.line) : "auto";
    }
    case P::BoxShadow: return shadowText(s.boxShadow);
    case P::TextShadow: return shadowText(s.textShadow);
    case P::StrokeDashoffset: return px(s.svg->dashOffset);
    case P::StrokeDasharray: {
        std::string out;
        for (int i = 0; i < s.svg->dashCount; ++i)
            out += (i ? ", " : "") + px(s.svg->dashes[i]);
        return out.empty() ? "none" : out;
    }
#if WEBKIT_WITH_CLIP_PATH
    case P::ClipPath: return clipText(s.clipPath);
#endif
#if WEBKIT_WITH_FILTERS
    case P::Filter: return filterText(s.filter);
#if !defined(__APPLE__)
    case P::BackdropFilter: return filterText(s.backdropFilter);
#endif
#else
    case P::Filter:
#endif
#if !WEBKIT_WITH_CLIP_PATH
    case P::ClipPath:
#endif
    case P::Resize:
    case P::Contain:
    case P::CounterReset: return s.counterReset ? s.counterReset : "none";
    case P::CounterIncrement: return s.counterIncrement ? s.counterIncrement : "none";
    case P::CounterSet: return s.counterSet ? s.counterSet : "none";
    case P::UserSelect: return s.userSelectNone ? "none" : "auto";
    case P::OverflowWrap: return s.overflowWrapAnywhere ? "anywhere" : "normal";
    case P::Hyphens: return "manual";
    case P::CaretColor: return colorText(s.color);
    case P::AccentColor:
    case P::Isolation:
    case P::Quotes:
    case P::ColumnCount: return "auto";
    case P::ColorScheme: return s.colorScheme == 3 ? "light dark" : s.colorScheme == 2 ? "dark" : s.colorScheme == 1 ? "light" : "normal";
    case P::BorderSpacing: return pair(px(s.borderSpacingH), px(s.borderSpacingV));
    case P::TableLayout: return s.tableLayoutFixed ? "fixed" : "auto";
    case P::CaptionSide: return s.captionBottom ? "bottom" : "top";
    case P::TextOverflow: return s.textOverflow == TextOverflow::Ellipsis ? "ellipsis" : "clip";
    case P::WebkitLineClamp: return s.lineClamp ? std::to_string(int(s.lineClamp)) : "none";
    case P::AspectRatio: return s.aspectRatio > 0 ? formatNumber(s.aspectRatio) + " / 1" : "auto";
    case P::JustifySelf: return alignText(s.justifySelf);
    case P::GridTemplateColumns: return tracksText(s.gridColumns);
    case P::GridTemplateRows: return tracksText(s.gridRows);
    case P::GridAutoFlow: return s.gridAutoFlowColumn ? "column" : "row";
    case P::TextIndent: return lengthText(s.textIndent);
    case P::WordBreak: {
        static const char* n[] = {"normal", "break-all", "keep-all"};
        return n[int(s.wordBreak)];
    }
    case P::Appearance: return s.appearanceNone ? "none" : s.appearanceTextfield ? "textfield" : "auto";
    case P::OutlineOffset: return px(s.outlineOffset);
    case P::BorderCollapse: return s.borderCollapse ? "collapse" : "separate";
    case P::TextBoxTrim: {
        static const char* const names[] = {"none", "trim-start", "trim-end", "trim-both"};
        return names[s.textBoxTrim & 3];
    }
    case P::TextBoxEdge: {
        static const char* const over[] = {"text", "cap", "ex", "text"};
        if (!s.textBoxEdgeOver)
            return "auto";
        return s.textBoxEdgeUnder ? std::string(over[s.textBoxEdgeOver]) + " alphabetic" : over[s.textBoxEdgeOver];
    }
    case P::TabSize: return formatNumber(s.tabSize);
    case P::ObjectFit: {
        static const char* const names[] = {"fill", "contain", "cover", "none", "scale-down"};
        return names[std::size_t(s.objectFit)];
    }
    case P::FontFeatureSettings: {
        if (!s.fontFeatures)
            return "normal";
        std::string out;
        for (std::string_view rest = s.fontFeatures; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view one = rest.substr(0, comma);
            out += (out.empty() ? "\"" : ", \"") + std::string(one.substr(0, 4)) + "\"";
            if (one.substr(5) != "1")
                out += " " + std::string(one.substr(5));
            rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
        }
        return out;
    }
    case P::FontKerning: return s.fontKerningNone ? "none" : "auto";
    case P::TextRendering: {
        static const char* names[] = {"auto", "optimizespeed", "optimizelegibility", "geometricprecision"};
        return names[s.textRendering];
    }
    case P::FontSizeAdjust: return s.fontSizeAdjust > 0 ? formatNumber(std::round(double(s.fontSizeAdjust) * 1e6) / 1e6) : "none";
    case P::FontVariantAlternates: return s.fontAlternatesText ? s.fontAlternatesText : "normal";
    case P::FontOpticalSizing: return s.fontOpticalSizingNone ? "none" : "auto";
    case P::FontVariantNumeric: {
        static const std::pair<const char*, const char*> kNames[] = {
            {"lnum", "lining-nums"}, {"onum", "oldstyle-nums"}, {"pnum", "proportional-nums"}, {"tnum", "tabular-nums"},
            {"frac", "diagonal-fractions"}, {"afrc", "stacked-fractions"}, {"ordn", "ordinal"}, {"zero", "slashed-zero"}};
        std::string out;
        const std::string_view have = s.fontVariantNumeric ? s.fontVariantNumeric : "";
        for (const auto& f : kNames)
            if (have.find(f.first) != std::string_view::npos)
                out += (out.empty() ? "" : " ") + std::string(f.second);
        return out.empty() ? "normal" : out;
    }
    case P::FontVariationSettings: {
        if (!s.fontVariations)
            return "normal";
        std::string out;
        for (std::string_view rest = s.fontVariations; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view one = rest.substr(0, comma);
            out += (out.empty() ? "\"" : ", \"") + std::string(one.substr(1, 4)) + "\" " + std::string(one.substr(6));
            rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
        }
        return out;
    }
    case P::FontSmoothing: return s.fontSmoothing ? "auto" : "antialiased";
    default: break;
    }
    // The logical names of this writing mode, and the properties that the engine does not use.
    static const std::pair<std::string_view, const char*> logical[] = {
        {"block-size", "height"}, {"inline-size", "width"}, {"min-block-size", "min-height"}, {"min-inline-size", "min-width"},
        {"max-block-size", "max-height"}, {"max-inline-size", "max-width"}, {"-webkit-text-fill-color", "color"},
        {"border-start-start-radius", "border-top-left-radius"}, {"border-start-end-radius", "border-top-right-radius"},
        {"border-end-start-radius", "border-bottom-left-radius"}, {"border-end-end-radius", "border-bottom-right-radius"},
    };
    for (const auto& entry : logical)
        if (entry.first == property)
            return computedValue(s, entry.second);
    for (const auto& entry : unusedInitials())
        if (entry.first == property)
            return std::string(entry.second);
    return std::string();
}

}  // namespace webkit
