// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The selection of a page (WEBKIT_WITH_SELECTION): two boundary points that follow the changes of the tree, the places
// of the caret in the boxes, what the mouse selects, and the selected text. js/selection.js has the script side; with
// WEBKIT_WITH_EDITING, js/editing.js changes the content.
//
// The boxes have the text after the white-space rules ("rendered"); textOffsets gives where each byte of it comes from.
// Transforms move no caret, and the selection does not go into shadow trees.

#include <algorithm>
#include <cmath>

#include "base/string.hpp"
#include "dom/rare.hpp"
#include "page/page.hpp"

namespace webkit {

namespace {

/// A piece of content that the caret can be at: a piece of text on a line, a <br>, or a box that the caret goes around.
struct Leaf
{
    enum Kind : std::uint8_t { Text, Break, Atomic };
    Kind kind;
    const LayoutBox* box;
    const LayoutBox* block;  ///< the box with the lines
    Node* node;
    float x, y, w, h;        ///< on the page
    std::uint32_t start = 0, end = 0;  ///< Text: bytes of the rendered text
};

/// A place of the caret: in the text of a leaf, or before or after another leaf.
struct Place
{
    std::size_t leaf = 0;
    std::uint32_t at = 0;  ///< Text: a byte of the rendered text; else 0 before the leaf, 1 after it
};

bool isSpace(char c) { return c == ' ' || c == '\n' || c == '\t'; }
bool isWord(char c) { return std::uint8_t(c) >= 0x80 || std::isalnum(std::uint8_t(c)) || c == '_'; }

/// A code point that belongs to the character before it: marks, variation selectors, skin tones, the joiner.
bool joins(std::uint32_t cp)
{
    return (cp >= 0x300 && cp <= 0x36F) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x20D0 && cp <= 0x20FF) || cp == 0x200D ||
           (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x1F3FB && cp <= 0x1F3FF) || (cp >= 0xE0020 && cp <= 0xE007F);
}

std::uint32_t nextCharacter(std::string_view s, std::uint32_t at)
{
    std::size_t i = at;
    if (i >= s.size())
        return std::uint32_t(s.size());
    std::uint32_t last = nextCodePoint(s, i);
    while (i < s.size()) {
        std::size_t k = i;
        const std::uint32_t cp = nextCodePoint(s, k);
        if (!joins(cp) && last != 0x200D)
            break;
        last = cp;
        i = k;
    }
    return std::uint32_t(i);
}

std::uint32_t previousCharacter(std::string_view s, std::uint32_t at)
{
    // (From a start that is surely one: a space, or 64 bytes before.)
    std::uint32_t from = at > 64 ? at - 64 : 0;
    while (from > 0 && (std::uint8_t(s[from]) & 0xC0) == 0x80)
        --from;
    std::uint32_t last = from;
    for (std::uint32_t i = from; i < at; i = nextCharacter(s, i))
        last = i;
    return last;
}

std::string_view textOf(const Leaf& l) { return std::string_view(l.box->text, l.box->textLength); }
std::string_view dataOf(const Node& n) { return static_cast<const CharacterData&>(n).data(); }

std::uint32_t endOf(const Leaf& l) { return l.kind == Leaf::Text ? l.end : l.kind == Leaf::Break ? 0 : 1; }
std::uint32_t startOf(const Leaf& l) { return l.start; }

std::size_t byteOfUnit(std::string_view s, std::uint32_t unit)
{
    std::size_t i = 0;
    std::uint32_t u = 0;
    while (i < s.size() && u < unit)
        u += nextCodePoint(s, i) >= 0x10000 ? 2 : 1;
    return i;
}

/// The byte of the rendered text of `box` for the UTF-16 offset in its node, and back.
std::uint32_t renderedOf(const LayoutBox& box, const Node& text, std::uint32_t unit)
{
    const std::size_t byte = byteOfUnit(dataOf(text), unit);
    const std::vector<std::uint32_t> from = textOffsets(dataOf(text), *box.style);
    const auto it = std::lower_bound(from.begin(), from.end(), std::uint32_t(byte));
    return std::min(std::uint32_t(it - from.begin()), box.textLength);
}

std::uint32_t unitOf(const LayoutBox& box, const Node& text, std::uint32_t rendered)
{
    const std::string_view data = dataOf(text);
    const std::vector<std::uint32_t> from = textOffsets(data, *box.style);
    return std::uint32_t(utf16Length(data.substr(0, rendered < from.size() ? from[rendered] : data.size())));
}

class Leaves
{
public:
    /// The leaves in the box, in tree order. `editing`: the box is in an editing host (user-select has no effect).
    Leaves(const LayoutBox* scope, bool editing, platform::Platform& platform) : platform_(platform), editing_(editing)
    {
        if (!scope)
            return;
        float ox = 0, oy = 0;
        if (scope->parent) {
            boxOrigin(scope->parent, ox, oy);
            shift(scope->parent, ox, oy);
        }
        const LayoutBox* block = scope;
        while (block->parent && (block->kind == BoxKind::Inline || block->kind == BoxKind::Text))
            block = block->parent;
        walk(scope, ox, oy, block, true);
    }

    std::vector<Leaf> list;

    Rect rect(const Place& p) const
    {
        const Leaf& l = list[p.leaf];
        Rect r{l.x, l.y, 1, l.h};
        if (l.kind == Leaf::Atomic) {
            r.x += p.at ? l.w : 0;
        } else if (l.kind == Leaf::Text && p.at > l.start) {
            if (platform::Font* font = fontFor(*l.box->style, platform_))
                r.x += p.at >= l.end ? l.w : measureText(*font, textOf(l).substr(l.start, p.at - l.start), *l.box->style);
        }
        return r;
    }

    /// The place in `leaf` that is nearest to x.
    Place placeAt(std::size_t leaf, float x) const
    {
        const Leaf& l = list[leaf];
        if (l.kind == Leaf::Break)
            return Place{leaf, 0};
        if (l.kind == Leaf::Atomic)
            return Place{leaf, x > l.x + l.w / 2 ? 1u : 0u};
        platform::Font* font = fontFor(*l.box->style, platform_);
        const std::size_t n = font ? font->offsetForX(textOf(l).substr(l.start, l.end - l.start), std::max(0.f, x - l.x)) : 0;
        return Place{leaf, l.start + std::uint32_t(n)};
    }

    /// The place that is nearest to the point: first by the line, then in it.
    bool nearest(float x, float y, Place& out) const
    {
        std::size_t best = list.size();
        float bestY = 0, bestX = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            const Leaf& l = list[i];
            const float dy = y < l.y ? l.y - y : y >= l.y + l.h ? y - (l.y + l.h) + 0.01f : 0;
            const float dx = x < l.x ? l.x - x : x > l.x + l.w ? x - (l.x + l.w) : 0;
            if (best == list.size() || dy < bestY || (dy == bestY && dx < bestX))
                best = i, bestY = dy, bestX = dx;
        }
        if (best == list.size())
            return false;
        out = placeAt(best, x);
        return true;
    }

    SelectionPoint point(const Place& p) const
    {
        const Leaf& l = list[p.leaf];
        if (l.kind == Leaf::Text)
            return SelectionPoint{l.node, unitOf(*l.box, *l.node, p.at)};
        return SelectionPoint{l.node->parent(), l.node->indexInParent() + p.at};
    }

    bool find(const SelectionPoint& p, Place& out) const
    {
        if (!p.node)
            return false;
        if (p.node->isText()) {
            bool found = false;
            std::uint32_t at = 0;
            for (std::size_t i = 0; i < list.size(); ++i) {
                const Leaf& l = list[i];
                if (l.node != p.node.get() || l.kind != Leaf::Text)
                    continue;
                if (!found)
                    at = renderedOf(*l.box, *l.node, p.offset);
                // (At the end of one piece and the start of the next: the start.)
                if (!found || at >= l.start)
                    out = Place{i, std::clamp(at, l.start, l.end)};
                found = true;
            }
            return found;
        }
        // The first leaf after the point, else the last one before it.
        const Node* child = p.node->childAt(p.offset);
        bool found = false;
        for (std::size_t i = 0; i < list.size(); ++i) {
            const Leaf& l = list[i];
            if (child && child->contains(l.node)) {
                out = Place{i, startOf(l)};
                return true;
            }
            if (p.node->contains(l.node)) {
                const Node* top = l.node;
                while (top->parent() != p.node.get() && top->parent())
                    top = top->parent();
                if (top->parent() == p.node.get() && top->indexInParent() < p.offset) {
                    out = Place{i, endOf(l)};
                    found = true;
                }
            }
        }
        return found;
    }

    bool sameLine(const Leaf& a, const Leaf& b) const
    {
        const float middle = b.y + b.h / 2;
        return a.block == b.block && middle >= a.y && middle < a.y + a.h;
    }

    /// One character on (or back). False at the end. `crossed`: the first byte of the character; '\n' between blocks.
    bool step(Place& p, bool forward, char& crossed) const { return forward ? next(p, crossed) : previous(p, crossed); }

private:
    void shift(const LayoutBox* parent, float& ox, float& oy) const
    {
        if (parent->kind == BoxKind::Inline || parent->kind == BoxKind::Text || !parent->element)
            return;
        if (const ElementRare* r = parent->scrolls() ? parent->element->rareIfExists() : nullptr)
            ox -= r->scrollLeft, oy -= r->scrollTop;
    }

    void walk(const LayoutBox* b, float ox, float oy, const LayoutBox* block, bool root)
    {
        if (!b->style || b->style->display == Display::None)
            return;
        ox += b->x;
        oy += b->y;
        const bool visible = b->style->visibility == Visibility::Visible && (editing_ || !b->style->userSelectNone);
        if (b->kind == BoxKind::Text) {
            if (!b->node || !visible)
                return;
            for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
                const Fragment& f = b->fragments[i];
                list.push_back(Leaf{Leaf::Text, b, block, b->node, ox + f.x, oy + f.y, f.w, f.h, f.start, f.start + f.length});
            }
            return;
        }
        if (b->kind == BoxKind::LineBreak) {
            if (b->element && visible)
                list.push_back(Leaf{Leaf::Break, b, block, b->element, ox, oy, 0, b->h});
            return;
        }
        const bool fixed = !root && editing_ && b->element && equalsIgnoringCase(b->element->attribute(names::contenteditable), "false");
        if (b->kind == BoxKind::Replaced || b->control != Control::None || fixed) {
            Rect r{ox, oy, b->w, b->h};
            if (b->kind == BoxKind::Inline && b->element && !elementRect(*b->element, r))
                return;
            if (b->element && visible)
                list.push_back(Leaf{Leaf::Atomic, b, block, b->element, r.x, r.y, r.w, r.h});
            return;
        }
        const LayoutBox* lines = b->kind == BoxKind::Inline ? block : b;
        shift(b, ox, oy);
        for (const LayoutBox* c = b->first; c; c = c->next)
            walk(c, ox, oy, lines, false);
    }

    bool next(Place& p, char& crossed) const
    {
        const Leaf* l = &list[p.leaf];
        if (l->kind == Leaf::Text && p.at < l->end) {
            crossed = textOf(*l)[p.at];
            p.at = std::min(nextCharacter(textOf(*l), p.at), l->end);
            return true;
        }
        if (l->kind == Leaf::Atomic && p.at == 0) {
            crossed = ' ';
            p.at = 1;
            return true;
        }
        if (p.leaf + 1 >= list.size())
            return false;
        const Leaf& n = list[p.leaf + 1];
        const bool line = l->kind == Leaf::Break || l->block != n.block;
        const std::uint32_t before = p.at;
        const bool gap = l->node == n.node && n.start > before;
        p = Place{p.leaf + 1, startOf(n)};
        if (line || gap || n.kind == Leaf::Break) {
            crossed = line ? '\n' : ' ';
            // (The end of the text before a <br> is the place before the <br>.)
            return line || gap ? true : next(p, crossed);
        }
        return next(p, crossed);
    }

    bool previous(Place& p, char& crossed) const
    {
        const Leaf* l = &list[p.leaf];
        if (l->kind == Leaf::Text && p.at > l->start) {
            p.at = std::max(previousCharacter(textOf(*l), p.at), l->start);
            crossed = textOf(*l)[p.at];
            return true;
        }
        if (l->kind == Leaf::Atomic && p.at == 1) {
            crossed = ' ';
            p.at = 0;
            return true;
        }
        if (p.leaf == 0)
            return false;
        const Leaf& n = list[p.leaf - 1];
        const bool line = n.kind == Leaf::Break || n.block != l->block;
        const bool gap = l->node == n.node && n.end < p.at;
        p = Place{p.leaf - 1, endOf(n)};
        crossed = line ? '\n' : ' ';
        return line || gap ? true : previous(p, crossed);
    }

    platform::Platform& platform_;
    bool editing_;
};

/// -1, 0, 1: the order of two boundary points in one tree.
int comparePoints(const SelectionPoint& a, const SelectionPoint& b)
{
    if (a.node.get() == b.node.get())
        return a.offset < b.offset ? -1 : a.offset > b.offset;
    // A point in an ancestor against the child that holds the other point.
    const auto against = [](const SelectionPoint& up, const Node* inner) {
        const Node* child = inner;
        while (child->parent() != up.node.get())
            child = child->parent();
        return up.offset <= child->indexInParent() ? -1 : 1;
    };
    if (a.node->contains(b.node.get()))
        return against(a, b.node.get());
    if (b.node->contains(a.node.get()))
        return -against(b, a.node.get());
    std::vector<const Node*> up;
    for (const Node* n = a.node.get(); n; n = n->parent())
        up.push_back(n);
    const Node* y = b.node.get();
    for (const Node* n = y->parent(); n; y = n, n = n->parent()) {
        const auto it = std::find(up.begin(), up.end(), n);
        if (it != up.end() && it != up.begin())
            return (*(it - 1))->indexInParent() < y->indexInParent() ? -1 : 1;
    }
    return 0;
}

bool pointValid(const SelectionPoint& p) { return p.node && p.node->isConnected(); }

std::uint32_t lengthOf(const Node& n) { return n.isCharacterData() ? std::uint32_t(utf16Length(dataOf(n))) : n.childCount(); }

}  // namespace

// ---------------------------------------------------------------------------------------------- the points ---

Element* Page::editingHostOf(const Node* node)
{
#if WEBKIT_WITH_EDITING
    Element* host = nullptr;
    for (const Node* n = node; n; n = n->parent()) {
        const Element* e = toElement(n);
        if (!e || !e->hasAttribute(names::contenteditable))
            continue;
        if (equalsIgnoringCase(e->attribute(names::contenteditable), "false"))
            break;
        host = const_cast<Element*>(e);
    }
    return host;
#else
    (void)node;
    return nullptr;
#endif
}

void Page::getSelection(SelectionPoint& anchor, SelectionPoint& focus)
{
    anchor = selectionAnchor_;
    focus = selectionFocus_;
}

void Page::setSelection(const SelectionPoint& anchor, const SelectionPoint& focus)
{
    SelectionPoint a = anchor, f = focus;
    if (!pointValid(a) || !pointValid(f))
        a = f = SelectionPoint();
    for (SelectionPoint* p : {&a, &f})
        if (p->node)
            p->offset = std::min(p->offset, lengthOf(*p->node));
    caretGoalX_ = -1;
    if (a == selectionAnchor_ && f == selectionFocus_)
        return;
    selectionAnchor_ = a;
    selectionFocus_ = f;
    selectionChanged();
    // (A caret in an editing host: the host has the focus.)
    if (Element* host = f.node ? editingHostOf(f.node.get()) : nullptr; host && focused_.get() != host && isFocusable(*host))
        setFocus(host, true);
}

void Page::selectionChanged()
{
    caretOn_ = true;
    needsPaint_ = true;
    scheduleFrame();
    if (selectionEvent_)
        return;
    selectionEvent_ = true;
    platform_.runLoop().post([this, alive = alive_, gen = generation_] {
        if (!*alive)
            return;
        selectionEvent_ = false;
        if (gen == generation_ && doc_ && bindings_)
            fireSimpleEvent(*doc_, "selectionchange");
    });
}

void Page::selectionNodeInserted(Node& node)
{
    for (SelectionPoint* p : {&selectionAnchor_, &selectionFocus_})
        if (p->node && p->node.get() == node.parent() && node.indexInParent() < p->offset)
            ++p->offset;
}

void Page::selectionNodeRemoved(Node& node, Node& oldParent, const Node* next)
{
    const std::uint32_t index = next ? next->indexInParent() : oldParent.childCount();
    for (SelectionPoint* p : {&selectionAnchor_, &selectionFocus_}) {
        if (!p->node)
            continue;
        if (node.contains(p->node.get()))
            *p = SelectionPoint{&oldParent, index};
        else if (p->node.get() == &oldParent && p->offset > index)
            --p->offset;
        else
            continue;
        selectionChanged();
    }
}

void Page::selectionTextChanged(CharacterData& node)
{
    for (SelectionPoint* p : {&selectionAnchor_, &selectionFocus_})
        if (p->node.get() == &node)
            p->offset = std::min(p->offset, lengthOf(node));
}

bool Page::selectionRange(SelectionPoint& start, SelectionPoint& end) const
{
    if (!pointValid(selectionAnchor_) || !pointValid(selectionFocus_) || selectionAnchor_ == selectionFocus_)
        return false;
    const bool ordered = comparePoints(selectionAnchor_, selectionFocus_) <= 0;
    start = ordered ? selectionAnchor_ : selectionFocus_;
    end = ordered ? selectionFocus_ : selectionAnchor_;
    return true;
}

// ------------------------------------------------------------------------------------------------ the caret ---

namespace {

/// The box where the caret of a point stays: that of the editing host, else the root.
const LayoutBox* scopeOf(const Element* host, const LayoutBox* root) { return host && host->box ? host->box : root; }

}  // namespace

SelectionPoint Page::caretFromPoint(float x, float y)
{
    HitResult hit;
    Element* e = elementAt(x, y, &hit);
    if (!e || !layoutResult.root)
        return {};
    Element* host = editingHostOf(e);
    // The nearest text of the block at the point, else of the host or the page.
    const LayoutBox* near = hit.box;
    while (near && near->parent && !near->first)
        near = near->parent;
    Place p;
    for (const LayoutBox* scope : {near, scopeOf(host, layoutResult.root)}) {
        const Leaves leaves(scope, host != nullptr, platform_);
        if (leaves.nearest(hit.x, hit.y, p))
            return leaves.point(p);
        if (host && scope && scope->element && host->contains(scope->element))
            return SelectionPoint{scope->element, 0};  // (an empty block)
    }
    return host ? SelectionPoint{host, 0} : SelectionPoint{};
}

bool Page::caretRect(const SelectionPoint& point, Rect& out)
{
    if (!pointValid(point) || !updateLayout())
        return false;
    Element* host = editingHostOf(point.node.get());
    const Leaves leaves(scopeOf(host, layoutResult.root), host != nullptr, platform_);
    Place p;
    if (leaves.find(point, p)) {
        out = leaves.rect(p);
        return true;
    }
    // No text here: the start of the content of the element.
    const Element* e = point.node->isElement() ? toElement(point.node.get()) : point.node->parentElement();
    while (e && !e->box)
        e = e->parentElement();
    if (!e || !elementRect(*e, out))
        return false;
    const platform::Font* font = fontFor(*e->box->style, platform_);
    out = Rect{out.x + e->box->contentX(), out.y + e->box->contentY(), 1, font ? font->metrics.lineSpacing() : e->box->style->fontSize * 1.2f};
    return true;
}

SelectionPoint Page::moveCaret(const SelectionPoint& from, CaretUnit unit, bool forward)
{
    if (!pointValid(from) || !updateLayout())
        return from;
    Element* host = editingHostOf(from.node.get());
    const Leaves leaves(scopeOf(host, layoutResult.root), host != nullptr, platform_);
    if (leaves.list.empty())
        return from;
    Place p;
    if (!leaves.find(from, p))
        p = Place{0, startOf(leaves.list[0])};
    char crossed = 0;
    switch (unit) {
    case CaretUnit::Character:
        if (!leaves.step(p, forward, crossed))
            return from;
        break;
    case CaretUnit::Word: {
        // To the end of the word (forward) or its start (back); a new line ends the way there.
        bool word = false, moved = false;
        for (Place q = p; leaves.step(q, forward, crossed); p = q, moved = true) {
            if (crossed == '\n' && moved)
                break;
            if (word && !isWord(crossed))
                break;
            word = word || isWord(crossed);
        }
        break;
    }
    case CaretUnit::LineEdge: {
        const std::size_t at = p.leaf;
        for (std::size_t i = forward ? at + 1 : at; forward ? i < leaves.list.size() : i-- > 0; forward ? ++i : i) {
            if (!leaves.sameLine(leaves.list[at], leaves.list[i]))
                break;
            p.leaf = i;
        }
        p.at = forward ? endOf(leaves.list[p.leaf]) : startOf(leaves.list[p.leaf]);
        break;
    }
    case CaretUnit::Line: {
        const Rect r = leaves.rect(p);
        const float x = caretGoalX_ >= 0 ? caretGoalX_ : r.x;
        // The next line in this direction, and in it the leaf that is nearest to x.
        const Leaf* line = nullptr;
        for (const Leaf& l : leaves.list) {
            const bool there = forward ? l.y >= r.y + r.h - 1 : l.y + l.h <= r.y + 1;
            if (there && (!line || (forward ? l.y < line->y : l.y + l.h > line->y + line->h)))
                line = &l;
        }
        if (line) {
            float best = 1e30f;
            const float middle = line->y + line->h / 2;
            for (std::size_t i = 0; i < leaves.list.size(); ++i) {
                const Leaf& l = leaves.list[i];
                if (middle < l.y || middle >= l.y + l.h || (forward ? l.y + l.h <= r.y + r.h : l.y >= r.y))
                    continue;
                const float dx = x < l.x ? l.x - x : x > l.x + l.w ? x - l.x - l.w : 0;
                if (dx < best)
                    best = dx, p = leaves.placeAt(i, x);
            }
        } else {
            p.leaf = forward ? leaves.list.size() - 1 : 0;
            p.at = forward ? endOf(leaves.list[p.leaf]) : startOf(leaves.list[p.leaf]);
        }
        nextGoalX_ = x;
        break;
    }
    case CaretUnit::All:
        p.leaf = forward ? leaves.list.size() - 1 : 0;
        p.at = forward ? endOf(leaves.list[p.leaf]) : startOf(leaves.list[p.leaf]);
        break;
    }
    return leaves.point(p);
}

void Page::extendSelection(const SelectionPoint& anchor, const SelectionPoint& focus, bool keepGoal)
{
    const float goal = nextGoalX_;
    setSelection(anchor, focus);
    caretGoalX_ = keepGoal ? goal : -1;
}

bool Page::selectionCaret(Rect& out)
{
    Element* host = focused_ && viewFocused_ && caretOn_ && selectionFocus_ == selectionAnchor_ ? editingHostOf(selectionFocus_.node.get()) : nullptr;
    if (!host || host != focused_.get() || !caretRect(selectionFocus_, out))
        return false;
    // (Not outside a box that scrolls.)
    for (const Element* e = toElement(selectionFocus_.node.get()) ? toElement(selectionFocus_.node.get()) : selectionFocus_.node->parentElement(); e;
         e = e->parentElement()) {
        Rect port;
        if (e->box && e->box->scrolls() && e != doc_->documentElement() && e != doc_->body() && elementRect(*e, port) &&
            (out.y + out.h <= port.y || out.y >= port.y + port.h || out.x < port.x || out.x > port.x + port.w))
            return false;
    }
    return true;
}

void Page::revealCaret()
{
    Rect r;
    if (!caretRect(selectionFocus_, r))
        return;
    for (Element* e = toElement(selectionFocus_.node.get()) ? toElement(selectionFocus_.node.get()) : selectionFocus_.node->parentElement(); e;
         e = e->parentElement()) {
        Rect port;
        if (!e->box || !e->box->scrolls() || e == doc_->documentElement() || e == doc_->body() || !elementRect(*e, port))
            continue;
        const float dy = r.y < port.y ? r.y - port.y : std::max(0.f, r.y + r.h - port.y - port.h);
        if (dy != 0) {
            ElementRare& rare = e->rare();
            rare.scrollTop = std::clamp(rare.scrollTop + dy, 0.f, std::max(0.f, e->box->scrollHeight - e->box->portHeight()));
            elementScrolled(*e);
            r.y -= dy;
        }
    }
    if (r.y < pageScrollY)
        scrollTo(pageScrollX, r.y);
    else if (r.y + r.h > pageScrollY + viewportHeight())
        scrollTo(pageScrollX, r.y + r.h - viewportHeight());
}

// ------------------------------------------------------------------------------------------ what is selected ---

SelectedText Page::selectedNodes() const
{
    SelectedText out;
    SelectionPoint start, end;
    if (!selectionRange(start, end))
        return out;
    const bool inHost = const_cast<Page*>(this)->editingHostOf(start.node.get()) != nullptr;
    const Node* n = start.node.get();
    if (!n->isCharacterData()) {
        const Node* child = n->childAt(start.offset);
        n = child ? child : n->traverseNextSkippingChildren();
    }
    const Node* stop = nullptr;  // (the first node after the selection)
    if (!end.node->isCharacterData()) {
        const Node* child = end.node->childAt(end.offset);
        stop = child ? child : end.node->traverseNextSkippingChildren();
    } else {
        stop = end.node->traverseNextSkippingChildren();
    }
    for (; n && n != stop; n = n->traverseNext()) {
        const Element* parent = n->isText() ? n->parentElement() : nullptr;
        if (!parent || !parent->style || (!inHost && parent->style->userSelectNone))
            continue;
        const auto rendered = [&](std::uint32_t unit) {
            const std::vector<std::uint32_t> from = textOffsets(dataOf(*n), *parent->style);
            return std::uint32_t(std::lower_bound(from.begin(), from.end(), std::uint32_t(byteOfUnit(dataOf(*n), unit))) - from.begin());
        };
        const std::uint32_t from = n == start.node.get() ? rendered(start.offset) : 0;
        const std::uint32_t to = n == end.node.get() ? rendered(end.offset) : ~std::uint32_t(0);
        if (from < to)
            out.emplace(n, std::make_pair(from, to));
    }
    return out;
}

std::string Page::selectionText()
{
    SelectionPoint start, end;
    if (!selectionRange(start, end) || !updateLayout())
        return {};
    const SelectedText nodes = selectedNodes();
    const Leaves leaves(layoutResult.root, editingHostOf(start.node.get()) != nullptr, platform_);
    const auto cellOf = [](const LayoutBox* b) {
        while (b && b->kind != BoxKind::TableCell)
            b = b->parent;
        return b;
    };
    std::string out, breaks;
    const Leaf* last = nullptr;
    for (const Leaf& l : leaves.list) {
        if (l.kind == Leaf::Break) {
            if (last && last->block == l.block)
                breaks += '\n';
            continue;
        }
        const auto it = l.kind == Leaf::Text ? nodes.find(l.node) : nodes.end();
        if (it == nodes.end())
            continue;
        const std::uint32_t from = std::max(l.start, it->second.first), to = std::min(l.end, it->second.second);
        if (from >= to)
            continue;
        if (last && last->block != l.block) {
            const LayoutBox *a = cellOf(last->block), *b = cellOf(l.block);
            breaks = a && b && a != b && a->parent == b->parent ? "\t"
                     : last->block->element && last->block->element->hasTag(names::p) ? "\n\n" : "\n";
        } else if (last && last->node == l.node && l.start > last->end) {
            breaks = std::string(textOf(l).substr(last->end, l.start - last->end));  // (the space at the end of a line)
        }
        out += breaks;
        breaks.clear();
        out += textOf(l).substr(from, to - from);
        last = &l;
    }
    // (A no-break space holds a space of the editor in place.)
    for (std::size_t at = 0; (at = out.find("\xC2\xA0", at)) != std::string::npos; ++at)
        out.replace(at, 2, " ");
    return out;
}

// --------------------------------------------------------------------------------------------- the clipboard ---

bool Page::clipboardCommand(const char* type, Element* field)
{
    if (!doc_ || !bindings_ || !view_.host)
        return false;
    const std::string_view what(type);
    const bool password = field && equalsIgnoringCase(field->attribute(names::type), "password");
    Node* node = field ? static_cast<Node*>(field) : selectionFocus_.node ? selectionFocus_.node.get() : focused_ ? focused_.get() : doc_->body();
    if (node && !node->isElement())
        node = node->parentElement();
    if (!node)
        return false;
    Ref<Node> target(node);
    Ref<Element> keep(field);
    const std::uint64_t gen = generation_;
    std::string text = what == "paste" ? view_.host->readClipboard() : password ? std::string() : field ? selectedText() : selectionText();
    std::string out;
    if (what == "paste") {
        if (!pasteEvent(static_cast<Element&>(*target), text))
            return true;
    } else if (bindings_->clipboardEvent(type, *target, out)) {
        if (!out.empty())
            view_.host->writeClipboard(out);
        return true;
    }
    if (gen != generation_ || text.empty())
        return false;
    if (what != "paste")
        view_.host->writeClipboard(text);
    if (what == "copy")
        return true;
    if (field) {
        insertIntoField(*keep, what == "paste" ? text : std::string(), what == "paste" ? "insertFromPaste" : "deleteByCut");
        return true;
    }
#if WEBKIT_WITH_EDITING
    if (editingHostOf(selectionFocus_.node.get()))
        return bindings_->edit(type, text);
#endif
    return what == "cut";
}

// ------------------------------------------------------------------------------------------------- the mouse ---

void Page::selectUnit(const SelectionPoint& at, int clicks, SelectionPoint& start, SelectionPoint& end)
{
    start = end = at;
    if (clicks < 2 || !at.node)
        return;
    Element* host = editingHostOf(at.node.get());
    const Leaves leaves(scopeOf(host, layoutResult.root), host != nullptr, platform_);
    Place p;
    if (!leaves.find(at, p))
        return;
    if (clicks == 2) {
        const Leaf& l = leaves.list[p.leaf];
        if (l.kind != Leaf::Text || l.start == l.end)
            return;
        const std::string_view t = textOf(l);
        // The run of characters of one kind at the place: a word, spaces, or one other character.
        const std::uint32_t i = p.at < l.end ? p.at : previousCharacter(t, p.at);
        const auto kind = [&](std::uint32_t k) { return isWord(t[k]) ? 1 : isSpace(t[k]) ? 2 : 3; };
        std::uint32_t from = i, to = nextCharacter(t, i);
        while (kind(i) != 3 && from > l.start && kind(previousCharacter(t, from)) == kind(i))
            from = previousCharacter(t, from);
        while (kind(i) != 3 && to < l.end && kind(to) == kind(i))
            to = nextCharacter(t, to);
        start = leaves.point(Place{p.leaf, from});
        end = leaves.point(Place{p.leaf, to});
        return;
    }
    // The block.
    std::size_t first = p.leaf, last = p.leaf;
    const LayoutBox* block = leaves.list[p.leaf].block;
    while (first > 0 && leaves.list[first - 1].block == block)
        --first;
    while (last + 1 < leaves.list.size() && leaves.list[last + 1].block == block)
        ++last;
    start = leaves.point(Place{first, startOf(leaves.list[first])});
    end = leaves.point(Place{last, endOf(leaves.list[last])});
}

void Page::selectionMouseDown(Element* target, float x, float y, int clicks, int modifiers)
{
    selecting_ = false;
    // (Controls have their own press; a click on them keeps the selection, as the button of an editor needs.)
    for (const Element* e = target; e; e = e->parentElement())
        if (e->hasTag(names::button) || e->hasTag(names::select) || e->hasTag(names::input) || e->hasTag(names::textarea) ||
            e->hasTag(names::video) || e->hasTag(names::audio))
            return;
    const Element* host = editingHostOf(target);
    if (!host && target && target->style && target->style->userSelectNone)
        return;
    const SelectionPoint at = caretFromPoint(x, y);
    if (!at.node) {
        setSelection({}, {});
        return;
    }
    // (A drag of a link selects nothing: the release is a click on it.)
    bool link = false;
    for (const Element* e = target; e && !host; e = e->parentElement())
        link = link || (e->hasTag(names::a) && e->hasAttribute(names::href));
    if (link && clicks < 2 && !(modifiers & ModifierShift)) {
        setSelection(at, at);
        return;
    }
    selecting_ = true;
    selectClicks_ = clicks;
    if ((modifiers & ModifierShift) && selectionAnchor_.node) {
        selectStart_ = selectEnd_ = selectionAnchor_;
        setSelection(selectionAnchor_, at);
        return;
    }
    selectUnit(at, clicks, selectStart_, selectEnd_);
    setSelection(selectStart_, selectEnd_);
}

void Page::selectionMouseMove(float x, float y)
{
    if (!selecting_ || !pointValid(selectStart_) || !pointValid(selectEnd_))
        return;
    const SelectionPoint at = caretFromPoint(x, y);
    // (A selection that began in an editing host stays in it.)
    if (!at.node || editingHostOf(at.node.get()) != editingHostOf(selectStart_.node.get()))
        return;
    SelectionPoint from, to;
    selectUnit(at, selectClicks_, from, to);
    if (comparePoints(from, selectStart_) < 0)
        setSelection(selectEnd_, from);
    else
        setSelection(selectStart_, comparePoints(to, selectEnd_) > 0 ? to : selectEnd_);
}

void Page::selectAllText()
{
    Node* scope = focused_ ? editingHostOf(focused_.get()) : nullptr;
    if (!scope)
        scope = doc_->body();
    if (scope)
        setSelection(SelectionPoint{scope, 0}, SelectionPoint{scope, scope->childCount()});
}

}  // namespace webkit
