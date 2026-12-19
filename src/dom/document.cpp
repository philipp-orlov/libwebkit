// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/document.hpp"

namespace webkit {

Document::Document() : Node(this, NodeType::Document), atoms_(&staticAtoms())
{
    // A document is in its own tree: it is always connected.
    connected_ = true;
    url = Url::parse("about:blank");
}

Document::~Document() = default;

void Document::lastRefGone()
{
    tornDown_ = true;
    client = nullptr;
    // The guard keeps the document while its children go (each one releases a guard as it is deleted).
    guardRef();
    // The children with no count go now; a child that someone holds stays as a root of its own.
    while (Node* c = firstChild()) {
        c->ref();
        unlink(c);
        c->deref();
    }
    guardDeref();
}

void Document::guardDeref()
{
    if (--guards_ == 0 && tornDown_ && refCount() == 0)
        delete this;
}

Element* Document::documentElement() const noexcept
{
    for (Node* c = firstChild(); c; c = c->nextSibling())
        if (c->isElement())
            return static_cast<Element*>(c);
    return nullptr;
}

static Element* childWithTag(Node* parent, Atom tag)
{
    if (!parent)
        return nullptr;
    for (Node* c = parent->firstChild(); c; c = c->nextSibling())
        if (Element* e = toElement(c); e && e->hasTag(tag))
            return e;
    return nullptr;
}

Element* Document::head() const noexcept { return childWithTag(documentElement(), names::head); }

Element* Document::body() const noexcept
{
    Element* html = documentElement();
    if (!html)
        return nullptr;
    for (Node* c = html->firstChild(); c; c = c->nextSibling())
        if (Element* e = toElement(c); e && (e->hasTag(names::body) || e->hasTag(names::frameset)))
            return e;
    return nullptr;
}

std::string Document::title() const
{
    for (Node* n = firstChild(); n; n = n->traverseNext(this)) {
        Element* e = toElement(n);
        // An SVG <title> names the document only as a child of an <svg> root; in a page it describes its shape.
        if (e && e->localName() == names::title &&
            (e->isHtml() || (e->ns() == Namespace::Svg && e->parent() == documentElement() && documentElement()->ns() == Namespace::Svg))) {
            // Strip and collapse ASCII white space.
            std::string text = e->textContent(), out;
            forEachToken(text, [&](std::string_view t) {
                if (!out.empty())
                    out += ' ';
                out += t;
            });
            return out;
        }
    }
    return std::string();
}

void Document::setTitle(std::string_view title)
{
    for (Node* n = firstChild(); n; n = n->traverseNext(this)) {
        Element* e = toElement(n);
        if (e && e->hasTag(names::title)) {
            e->setTextContent(title);
            return;
        }
    }
    if (Element* h = head()) {
        Element* t = createElement("title");
        h->appendChild(t);
        t->setTextContent(title);
    }
}

Element* Document::getElementById(std::string_view id) const
{
    Atom a = const_cast<AtomTable&>(atoms_).find(id);
    if (!a)
        return nullptr;
    for (Node* n = firstChild(); n; n = n->traverseNext(this))
        if (Element* e = toElement(n); e && e->id() == a)
            return e;
    return nullptr;
}

Url Document::baseUrl() const
{
    for (Node* n = firstChild(); n; n = n->traverseNext(this)) {
        Element* e = toElement(n);
        if (e && e->hasTag(names::base) && e->hasAttribute(names::href)) {
            Url u = Url::parse(e->attribute(names::href), &url);
            if (u.valid && (!baseUrlAllowed || baseUrlAllowed(u)))
                return u;
            break;
        }
        if (e && e->hasTag(names::body))
            break;
    }
    return url;
}

Url Document::completeUrl(std::string_view relative) const
{
    Url base = baseUrl();
    return Url::parse(relative, &base);
}

Element* Document::createElement(std::string_view name) { return new Element(this, atoms_.internLower(name)); }

Element* Document::createElementNS(Namespace ns, std::string_view name)
{
    return new Element(this, ns == Namespace::Html ? atoms_.internLower(name) : atoms_.intern(name), ns);
}

void Document::nodeInserted(Node& node)
{
    ++version;
    if (client)
        client->nodeInserted(node);
}

void Document::nodeRemoved(Node& node, Node& oldParent)
{
    ++version;
    // Styles and boxes live in arenas that the next passes reset: a detached tree must not point into them.
    for (Node* n = &node; n; n = n->traverseNext(&node)) {
        if (Element* e = toElement(n)) {
            e->style = e->beforeStyle = e->afterStyle = nullptr;
            e->box = nullptr;
        }
    }
    if (client)
        client->nodeRemoved(node, oldParent);
}

void Document::attributeChanged(Element& element, Atom name, const std::string* oldValue)
{
    ++version;
    if (client)
        client->attributeChanged(element, name, oldValue);
}

void Document::characterDataChanged(CharacterData& node, const std::string& oldValue)
{
    ++version;
    if (client)
        client->characterDataChanged(node, oldValue);
}

void Document::stateChanged(Element& element)
{
    if (client)
        client->stateChanged(element);
}

void Document::pointerStateChanged(Element& element, bool read, bool readInHas)
{
    if (client)
        client->pointerStateChanged(element, read, readInHas);
}

Node* Document::cloneSelf(Document&) const
{
    auto* d = new Document();
    d->url = url;
    d->contentType = contentType;
    return d;
}

}  // namespace webkit
