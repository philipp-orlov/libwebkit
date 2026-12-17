// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/selector_query.hpp"

#include "base/string.hpp"
#include "css/selector.hpp"
#include "dom/document.hpp"

namespace webkit {

namespace {

AtomTable& atomsOf(Node& node) { return node.isDocument() ? static_cast<Document&>(node).atoms() : node.document().atoms(); }

bool parse(Node& root, std::string_view text, css::SelectorList& list)
{
    if (trimSpace(text).empty())
        return false;
    if (!css::parseSelectorList(text, atomsOf(root), list))
        return false;
    // A pseudo-element never matches an element.
    for (const css::Selector& s : list)
        if (s.pseudoElement != css::Pseudo::None)
            return false;
    return true;
}

css::MatchContext scopeOf(Node& root)
{
    css::MatchContext context;
    context.scope = toElement(&root);
    if (!context.scope && root.isDocument())
        context.scope = static_cast<Document&>(root).documentElement();
    return context;
}

template <class F>
void forEachDescendant(Node& root, F&& f)
{
    for (Node* n = root.firstChild(); n; n = n->traverseNext(&root)) {
        if (Element* e = toElement(n))
            if (!f(*e))
                return;
    }
}

}  // namespace

bool querySelector(Node& root, std::string_view selectors, Element*& out)
{
    out = nullptr;
    css::SelectorList list;
    if (!parse(root, selectors, list))
        return false;
    // "#id" alone on a connected root: the id map would be faster, but tree order and scope rules still apply.
    const css::MatchContext context = scopeOf(root);
    forEachDescendant(root, [&](Element& e) {
        if (css::matchesAny(list, e, context)) {
            out = &e;
            return false;
        }
        return true;
    });
    return true;
}

bool querySelectorAll(Node& root, std::string_view selectors, std::vector<Element*>& out)
{
    out.clear();
    css::SelectorList list;
    if (!parse(root, selectors, list))
        return false;
    const css::MatchContext context = scopeOf(root);
    forEachDescendant(root, [&](Element& e) {
        if (css::matchesAny(list, e, context))
            out.push_back(&e);
        return true;
    });
    return true;
}

bool elementMatches(Element& element, std::string_view selectors, bool& out)
{
    css::SelectorList list;
    if (!parse(element, selectors, list))
        return false;
    css::MatchContext context;
    context.scope = &element;
    out = css::matchesAny(list, element, context);
    return true;
}

bool closest(Element& element, std::string_view selectors, Element*& out)
{
    out = nullptr;
    css::SelectorList list;
    if (!parse(element, selectors, list))
        return false;
    css::MatchContext context;
    context.scope = &element;
    for (Element* e = &element; e; e = e->parentElement()) {
        if (css::matchesAny(list, *e, context)) {
            out = e;
            break;
        }
    }
    return true;
}

void elementsByTagName(Node& root, std::string_view name, std::vector<Element*>& out)
{
    out.clear();
    if (name == "*") {
        forEachDescendant(root, [&](Element& e) {
            out.push_back(&e);
            return true;
        });
        return;
    }
    // HTML elements compare in lower case; others exactly.
    Atom lower = atomsOf(root).find(asciiLower(name));
    Atom exact = atomsOf(root).find(name);
    if (!lower && !exact)
        return;
    forEachDescendant(root, [&](Element& e) {
        if (e.isHtml() ? e.localName() == lower : e.localName() == exact)
            out.push_back(&e);
        return true;
    });
}

void elementsByClassName(Node& root, std::string_view classNames, std::vector<Element*>& out)
{
    out.clear();
    std::vector<Atom> wanted;
    bool missing = false;
    forEachToken(classNames, [&](std::string_view token) {
        Atom a = atomsOf(root).find(token);
        if (!a)
            missing = true;
        wanted.push_back(a);
    });
    if (wanted.empty() || missing)
        return;
    forEachDescendant(root, [&](Element& e) {
        for (Atom a : wanted)
            if (!e.hasClass(a))
                return true;
        out.push_back(&e);
        return true;
    });
}

void elementsByName(Node& root, std::string_view name, std::vector<Element*>& out)
{
    out.clear();
    forEachDescendant(root, [&](Element& e) {
        if (e.hasAttribute(names::name) && e.attribute(names::name) == name)
            out.push_back(&e);
        return true;
    });
}

}  // namespace webkit
