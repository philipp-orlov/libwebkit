// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The accessibility tree of a page (stage 1): the headings, links, buttons, form fields, images with a text
// alternative, and the text between them, in document order, for a screen reader.

#include "base/string.hpp"
#include "layout/layout.hpp"
#include "page/page.hpp"

namespace webkit {

const char* accessibilityRoleName(AccessibilityNode::Role role)
{
    using R = AccessibilityNode::Role;
    switch (role) {
    case R::Page: return "page";
    case R::Heading: return "heading";
    case R::Link: return "link";
    case R::Button: return "button";
    case R::TextField: return "textfield";
    case R::CheckBox: return "checkbox";
    case R::RadioButton: return "radio";
    case R::PopUpButton: return "popup";
    case R::Image: return "image";
    case R::Text: return "text";
    }
    return "text";
}

namespace {

using Role = AccessibilityNode::Role;

/// An attribute whose name is not one of the engine's names (aria-label): empty when the document never had it.
std::string_view attr(const Element& e, std::string_view name)
{
    const Atom a = e.document().atoms().find(name);
    return a ? e.attribute(a) : std::string_view();
}

/// `text` with each run of white space as one space, without space at the ends.
std::string collapse(std::string_view text)
{
    std::string out;
    bool space = false;
    for (char c : text) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f') {
            space = !out.empty();
            continue;
        }
        if (space)
            out += ' ';
        space = false;
        out += c;
    }
    return out;
}

bool shows(const Element& e)
{
    return e.style && e.style->display != Display::None && !equalsIgnoringCase(attr(e, "aria-hidden"), "true");
}

/// The text of an element as a name: its text and the alt of its images, without what does not show.
void textOf(const Node& n, std::string& out)
{
    for (Node* c = n.firstChild(); c; c = c->nextSibling()) {
        if (c->isText()) {
            out += static_cast<const Text*>(c)->data();
        } else if (const Element* e = toElement(c); e && shows(*e)) {
            if (e->hasTag(names::img))
                out += " " + std::string(e->attribute(names::alt)) + " ";
            else
                textOf(*e, out);
        }
    }
}

std::string type(const Element& e) { return asciiLower(e.attribute(names::type)); }

Role roleOf(const Element& e, int& level)
{
    const std::string role = asciiLower(attr(e, "role"));
    if (role == "heading") {
        long v = 2;
        parseHtmlInteger(attr(e, "aria-level"), v);
        level = int(v);
        return Role::Heading;
    }
    if (role == "button")
        return Role::Button;
    if (role == "link")
        return Role::Link;
    if (role == "checkbox")
        return Role::CheckBox;
    if (role == "radio")
        return Role::RadioButton;
    if (role == "textbox")
        return Role::TextField;
    if (role == "img")
        return Role::Image;
    if (!e.isHtml())
        return Role::Page;  // (no item)
    static const Atom headings[] = {names::h1, names::h2, names::h3, names::h4, names::h5, names::h6};
    for (int i = 0; i < 6; ++i)
        if (e.localName() == headings[i]) {
            level = i + 1;
            return Role::Heading;
        }
    if (e.hasTag(names::a) && e.hasAttribute(names::href))
        return Role::Link;
    if (e.hasTag(names::button))
        return Role::Button;
    if (e.hasTag(names::textarea))
        return Role::TextField;
    if (e.hasTag(names::select))
        return Role::PopUpButton;
    if (e.hasTag(names::img))
        return e.attribute(names::alt).empty() ? Role::Page : Role::Image;
    if (e.hasTag(names::input)) {
        const std::string t = type(e);
        if (t == "checkbox")
            return Role::CheckBox;
        if (t == "radio")
            return Role::RadioButton;
        if (t == "submit" || t == "reset" || t == "button" || t == "image")
            return Role::Button;
        if (t == "hidden" || t == "range" || t == "color" || t == "file")
            return Role::Page;  // (stage 1: no item)
        return Role::TextField;
    }
    return Role::Page;
}

/// The name of a form field: its <label> (by for= or around it), else its placeholder, else its title.
std::string fieldName(const Element& e)
{
    std::string text;
    const Atom id = e.id();
    for (Node* n = e.document().firstChild(); n && text.empty() && id; n = n->traverseNext())
        if (const Element* l = toElement(n); l && l->hasTag(names::label) && l->attribute(names::for_) == id.view())
            textOf(*l, text);
    for (const Element* p = e.parentElement(); p && text.empty(); p = p->parentElement())
        if (p->hasTag(names::label))
            textOf(*p, text);
    text = collapse(text);
    if (text.empty())
        text = collapse(e.attribute(names::placeholder));
    if (text.empty())
        text = collapse(attr(e, "title"));
    return text;
}

std::string nameOf(const Element& e, Role role)
{
    if (std::string label = collapse(attr(e, "aria-label")); !label.empty())
        return label;
    if (std::string_view ids = attr(e, "aria-labelledby"); !ids.empty()) {
        std::string text;
        for (std::size_t at = 0; at < ids.size();) {
            const std::size_t end = std::min(ids.find_first_of(" \t\n\r\f", at), ids.size());
            if (end > at)
                if (const Element* l = e.document().getElementById(ids.substr(at, end - at))) {
                    textOf(*l, text);
                    text += ' ';
                }
            at = end + 1;
        }
        if (std::string name = collapse(text); !name.empty())
            return name;
    }
    switch (role) {
    case Role::Image:
        return collapse(e.attribute(names::alt));
    case Role::TextField:
    case Role::CheckBox:
    case Role::RadioButton:
    case Role::PopUpButton:
        return fieldName(e);
    default:
        break;
    }
    if (e.hasTag(names::input)) {  // a button of a form
        std::string value(e.attribute(names::value));
        if (value.empty())
            value = type(e) == "reset" ? "Reset" : type(e) == "submit" ? "Submit" : std::string(e.attribute(names::alt));
        return collapse(value);
    }
    std::string text;
    textOf(e, text);
    text = collapse(text);
    return text.empty() ? collapse(attr(e, "title")) : text;
}

bool checkedOf(const Element& e)
{
    if (const std::string_view aria = attr(e, "aria-checked"); !aria.empty())
        return equalsIgnoringCase(aria, "true");
    const ElementRare* r = e.rareIfExists();
    return r && r->checkedDirty ? r->checked : e.hasAttribute(names::checked);
}

std::string selectedOption(const Element& select)
{
    Element& s = const_cast<Element&>(select);
    const std::vector<Element*> options = selectOptions(s);
    const int i = selectedIndexOf(s);
    std::string text;
    if (i >= 0 && i < int(options.size()))
        textOf(*options[i], text);
    return collapse(text);
}

bool isInline(const Element& e)
{
    const Display d = e.style->display;
    return d == Display::Inline || d == Display::InlineBlock || d == Display::InlineFlex || d == Display::InlineGrid ||
           d == Display::InlineTable;
}

}  // namespace

struct Page::AccessibilityBuilder
{
    Page& page;
    AccessibilityNode& root;
    std::string text;            // the text of the current block so far
    const Element* textBlock = nullptr;

    void place(AccessibilityNode& n, const Element& e)
    {
        Rect r;
        if (!elementRect(e, r, true))
            return;
        n.x = (r.x - page.pageScrollX) * page.zoom;
        n.y = (r.y - page.pageScrollY) * page.zoom;
        n.w = r.w * page.zoom;
        n.h = r.h * page.zoom;
    }

    void flush()
    {
        std::string t = collapse(text);
        text.clear();
        if (t.empty())
            return;
        AccessibilityNode n;
        n.role = Role::Text;
        n.name = std::move(t);
        if (textBlock)
            place(n, *textBlock);
        root.children.push_back(std::move(n));
    }

    void walk(const Node& parent, const Element* block)
    {
        for (Node* c = parent.firstChild(); c; c = c->nextSibling()) {
            if (c->isText()) {
                if (text.empty())
                    textBlock = block;
                text += static_cast<const Text*>(c)->data();
                continue;
            }
            const Element* e = toElement(c);
            if (!e || !shows(*e))
                continue;
            if (e->hasTag(names::iframe) || e->hasTag(names::script) || e->hasTag(names::style) || e->hasTag(names::template_))
                continue;
            int level = 0;
            const Role role = roleOf(*e, level);
            if (role != Role::Page) {
                flush();
                if (e->style->visibility != Visibility::Visible)
                    continue;
                AccessibilityNode n;
                n.role = role;
                n.level = level;
                n.name = nameOf(*e, role);
                if (role == Role::TextField && type(*e) != "password")
                    n.value = fieldValue(*e);
                else if (role == Role::PopUpButton)
                    n.value = selectedOption(*e);
                n.checked = (role == Role::CheckBox || role == Role::RadioButton) && checkedOf(*e);
                n.disabled = isDisabled(*e);
                n.focused = page.focused_.get() == e;
                place(n, *e);
                ElementRare& rare = const_cast<Element*>(e)->rare();
                if (!rare.accessibilityId)
                    rare.accessibilityId = page.nextAccessibilityId_++;
                n.id = rare.accessibilityId;
                page.accessibilityElements_.emplace(n.id, Ref<Element>(const_cast<Element*>(e)));
                root.children.push_back(std::move(n));
                continue;  // (its content is its name)
            }
            const bool inlineBox = isInline(*e);
            if (!inlineBox)
                flush();
            walk(*e, inlineBox ? block : e);
            if (!inlineBox)
                flush();
        }
    }
};

AccessibilityNode Page::accessibilityTree()
{
    AccessibilityNode root;
    root.role = Role::Page;
    accessibilityElements_.clear();
    if (!doc_)
        return root;
    updateLayout();
    root.name = doc_->title();
    root.w = viewWidth * zoom;
    root.h = viewHeight * zoom;
    AccessibilityBuilder b{*this, root, std::string(), nullptr};
    b.walk(*doc_, nullptr);
    b.flush();
    return root;
}

Element* Page::accessibilityElement(std::uint64_t id)
{
    const auto it = accessibilityElements_.find(id);
    if (it == accessibilityElements_.end())
        return nullptr;
    Element* e = it->second.get();
    return e && e->isConnected() && &e->document() == doc_.get() ? e : nullptr;
}

bool Page::accessibilityPress(std::uint64_t id)
{
    Ref<Element> e(accessibilityElement(id));
    if (!e)
        return false;
    updateLayout();
    if (isFocusable(*e))
        setFocus(e.get(), true);
    Rect r;
    elementRect(*e, r);
    userGesture_ = true;
    gestureTime_ = monotonicMilliseconds();
    click(*e, r.x + r.w / 2 - pageScrollX, r.y + r.h / 2 - pageScrollY, 1, 0, true);
    userGesture_ = false;
    return true;
}

bool Page::accessibilityFocus(std::uint64_t id)
{
    Element* e = accessibilityElement(id);
    if (!e)
        return false;
    focusElement(e);
    return focused_.get() == e;
}

}  // namespace webkit
