// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/node.hpp"

#include <algorithm>
#include <cmath>

#include "css/parser.hpp"
#include "dom/document.hpp"
#include "dom/event.hpp"
#include "dom/rare.hpp"

namespace webkit {

// ------------------------------------------------------------------------------------------------ EventTarget ---

EventTarget::~EventTarget()
{
    if (listeners_)
        domDelete(listeners_);
}

HVec<Listener>& EventTarget::listeners()
{
    if (!listeners_)
        listeners_ = domNew<HVec<Listener>>();
    return *listeners_;
}

bool EventTarget::hasListenerFor(Atom type) const
{
    if (!listeners_)
        return false;
    for (const Listener& l : *listeners_)
        if (l.type == type && !l.removed)
            return true;
    return false;
}

// ------------------------------------------------------------------------------------------------------- Node ---

Node::Node(Document* doc, NodeType type) : doc_(doc), type_(type)
{
    if (doc && static_cast<Node*>(doc) != this)
        doc->guardRef();
}

Node::~Node()
{
    if (doc_ && static_cast<Node*>(doc_) != this)
        doc_->guardDeref();
}

void Node::deref()
{
    if (--refs_ != 0 || parent_)
        return;
    if (isDocument())
        static_cast<Document*>(this)->lastRefGone();
    else
        destroyTree(this);
}

void Node::destroyTree(Node* root)
{
    // Without recursion: a page can nest elements deeper than the stack allows.
    HVec<Node*> stack;
    stack.push(root);
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop();
        for (Node* c = n->first_; c;) {
            Node* next = c->next_;
            c->parent_ = c->next_ = c->prev_ = nullptr;
            c->connected_ = false;
            if (c->refs_ == 0)
                stack.push(c);
            c = next;
        }
        n->first_ = n->last_ = nullptr;
        delete n;
    }
}

Element* Node::parentElement() const noexcept { return toElement(parent_); }

Node* Node::root() noexcept
{
    Node* n = this;
    while (n->parent_)
        n = n->parent_;
    return n;
}

std::uint32_t Node::childCount() const noexcept
{
    std::uint32_t n = 0;
    for (Node* c = first_; c; c = c->next_)
        ++n;
    return n;
}

Node* Node::childAt(std::uint32_t index) const noexcept
{
    Node* c = first_;
    while (c && index--)
        c = c->next_;
    return c;
}

std::uint32_t Node::indexInParent() const noexcept
{
    std::uint32_t i = 0;
    for (Node* c = prev_; c; c = c->prev_)
        ++i;
    return i;
}

Node* Node::traverseNext(const Node* stayWithin) const noexcept
{
    if (first_)
        return first_;
    return traverseNextSkippingChildren(stayWithin);
}

Node* Node::traverseNextSkippingChildren(const Node* stayWithin) const noexcept
{
    for (const Node* n = this; n && n != stayWithin; n = n->parent_)
        if (n->next_)
            return n != stayWithin ? n->next_ : nullptr;
    return nullptr;
}

Node* Node::traverseNextShadowIncluding(const Node* stayWithin) const noexcept
{
    if (const Element* e = toElement(this))
        if (DocumentFragment* shadow = e->shadowRoot())
            return shadow;
    if (first_)
        return first_;
    for (const Node* n = this; n && n != stayWithin;) {
        if (n->next_)
            return n->next_;
        if (n->isShadowRoot()) {
            // After the shadow tree: the host's children.
            const Element* host = static_cast<const DocumentFragment*>(n)->host();
            if (host->first_)
                return host->first_;
            n = host;
            continue;
        }
        n = n->parent_;
    }
    return nullptr;
}

bool Node::isShadowRoot() const noexcept
{
    return isFragment() && static_cast<const DocumentFragment*>(this)->host() != nullptr;
}

bool Node::contains(const Node* other) const noexcept
{
    for (; other; other = other->parent_)
        if (other == this)
            return true;
    return false;
}

EventTarget* Node::eventParent(const Event& event)
{
    if (parent_)
        return parent_;
    if (isShadowRoot())
        return event.composed ? static_cast<DocumentFragment*>(this)->host() : nullptr;
    if (isDocument())
        return static_cast<Document*>(this)->window;  // load events stop at the document
    return nullptr;
}

bool Node::canHaveChild(const Node* child) const noexcept
{
    if (!isContainer() || !child)
        return false;
    switch (child->nodeType()) {
    case NodeType::Document:
        return false;
    case NodeType::DocumentType:
        return isDocument();
    case NodeType::Text:
        return !isDocument();
    default:
        return true;
    }
}

void Node::setConnected(Node* subtree, bool connected)
{
    for (Node* n = subtree; n; n = n->traverseNextShadowIncluding(subtree))
        n->connected_ = connected;
}

void Node::link(Node* child, Node* before)
{
    child->parent_ = this;
    child->next_ = before;
    child->prev_ = before ? before->prev_ : last_;
    if (child->prev_)
        child->prev_->next_ = child;
    else
        first_ = child;
    if (before)
        before->prev_ = child;
    else
        last_ = child;
    if (connected_)
        setConnected(child, true);
}

void Node::unlink(Node* child)
{
    if (child->prev_)
        child->prev_->next_ = child->next_;
    else
        first_ = child->next_;
    if (child->next_)
        child->next_->prev_ = child->prev_;
    else
        last_ = child->prev_;
    child->parent_ = child->next_ = child->prev_ = nullptr;
    if (child->connected_)
        setConnected(child, false);
}

bool Node::insertBefore(Node* child, Node* before)
{
    if (!child || (before && before->parent_ != this) || !canHaveChild(child) || child->contains(this))
        return false;
    if (child == before)
        before = before->next_;
    Ref<Node> keep(child);
    if (child->isFragment()) {
        // A fragment gives its children and stays empty.
        while (Node* c = child->first_) {
            child->removeChild(c);
            insertBefore(c, before);
        }
        return true;
    }
    if (child->parent_)
        child->parent_->removeChild(child);
    if (child->doc_ != doc_)
        child->adoptInto(*doc_);
    link(child, before);
    doc_->nodeInserted(*child);
    return true;
}

void Node::adoptInto(Document& to)
{
    // Each node takes the atoms of `to` before it lets go of its old document, whose table holds the old ones.
    auto again = [&](Atom a) { return a ? to.atoms().intern(a.view()) : a; };
    for (Node* n = this; n; n = n->traverseNextShadowIncluding(this)) {
        if (n->hasListeners())
            for (Listener& l : n->listeners())
                l.type = again(l.type);
        if (n->isElement()) {
            auto* e = static_cast<Element*>(n);
            e->localName_ = again(e->localName_);
            for (Attribute& a : e->attrs_)
                a.name = again(a.name);
            e->id_ = again(e->id_);
            for (Atom& c : e->classes_)
                c = again(c);
            if (e->inlineStyle_) {
                css::destroyDeclarationBlock(e->inlineStyle_);
                e->inlineStyle_ = nullptr;
                if (const DomString* style = e->findAttribute(names::style_attr); style && !style->view().empty())
                    e->inlineStyle_ = css::parseDeclarationBlock(style->view(), to);
            }
        }
        Document* from = n->doc_;
        n->doc_ = &to;
        to.guardRef();
        from->guardDeref();
    }
}

bool Node::appendChild(Node* child) { return insertBefore(child, nullptr); }

bool Node::removeChild(Node* child)
{
    if (!child || child->parent_ != this)
        return false;
    Ref<Node> keep(child);
    Node *const previous = child->prev_, *const next = child->next_;
    unlink(child);
    doc_->removedPrevious = previous;
    doc_->removedNext = next;
    doc_->nodeRemoved(*child, *this);
    doc_->removedPrevious = doc_->removedNext = nullptr;
    return true;
}

bool Node::replaceChild(Node* newChild, Node* oldChild)
{
    if (!oldChild || oldChild->parent_ != this || !canHaveChild(newChild) || newChild->contains(this))
        return false;
    if (newChild == oldChild)
        return true;
    Ref<Node> keep(oldChild);
    Node* before = oldChild->next_ == newChild ? newChild->next_ : oldChild->next_;
    removeChild(oldChild);
    return insertBefore(newChild, before);
}

void Node::remove()
{
    if (parent_)
        parent_->removeChild(this);
}

void Node::removeAllChildren()
{
    while (first_)
        removeChild(first_);
}

std::string Node::textContent() const
{
    if (isCharacterData())
        return std::string(static_cast<const CharacterData*>(this)->data());
    if (isDocument() || type_ == NodeType::DocumentType)
        return std::string();
    std::string out;
    for (const Node* n = first_; n; n = n->traverseNext(this))
        if (n->isText())
            out += static_cast<const Text*>(n)->data();
    return out;
}

void Node::setTextContent(std::string_view text)
{
    if (isCharacterData()) {
        static_cast<CharacterData*>(this)->setData(text);
        return;
    }
    if (!isContainer() || isDocument())
        return;
    removeAllChildren();
    if (!text.empty())
        appendChild(new Text(doc_, text));
}

Node* Node::clone(bool deep, Document* into) const
{
    Document& target = into ? *into : *doc_;
    Node* copy = cloneSelf(target);
    if (deep) {
        Ref<Node> keep(copy);
        for (Node* c = first_; c; c = c->next_)
            copy->appendChild(c->clone(true, &target));
        if (const Element* e = toElement(this)) {
            if (e->rareIfExists() && e->rareIfExists()->templateContent) {
                Node* content = e->rareIfExists()->templateContent->clone(true, &target);
                static_cast<Element*>(copy)->rare().templateContent = static_cast<DocumentFragment*>(content);
                static_cast<DocumentFragment*>(content)->ofTemplate = true;
            }
        }
        // The caller gets the node with no count; `keep` must not free it.
        copy->refs_++;
        keep.reset();
        copy->refs_--;
    }
    return copy;
}

std::string Node::nodeName() const
{
    switch (type_) {
    case NodeType::Element:
        return static_cast<const Element*>(this)->tagName();
    case NodeType::Text:
        return "#text";
    case NodeType::Comment:
        return "#comment";
    case NodeType::Document:
        return "#document";
    case NodeType::DocumentFragment:
        return "#document-fragment";
    case NodeType::DocumentType:
        return std::string(static_cast<const DocumentType*>(this)->name());
    }
    return std::string();
}

// ------------------------------------------------------------------------------------------ CharacterData ---

void CharacterData::setData(std::string_view text)
{
    const std::string oldValue(data_.view());
    data_.assign(text);
    document().characterDataChanged(*this, oldValue);
}

void CharacterData::appendData(std::string_view text) { data_.append(text); }

Node* Text::cloneSelf(Document& into) const { return new Text(&into, data()); }
Node* Comment::cloneSelf(Document& into) const { return new Comment(&into, data()); }
Node* DocumentType::cloneSelf(Document& into) const { return new DocumentType(&into, name()); }
Node* DocumentFragment::cloneSelf(Document& into) const { return new DocumentFragment(&into); }

// ---------------------------------------------------------------------------------------------------- Element ---

Element::Element(Document* doc, Atom localName, Namespace ns) : Node(doc, NodeType::Element), localName_(localName), ns_(ns) {}

Element::~Element()
{
    if (inlineStyle_)
        css::destroyDeclarationBlock(inlineStyle_);
    if (rare_) {
        if (rare_->shadowRoot)
            rare_->shadowRoot->host_ = nullptr;
        domDelete(rare_);
    }
}

DocumentFragment* Element::shadowRoot() const noexcept { return rare_ ? rare_->shadowRoot.get() : nullptr; }

DocumentFragment* Element::attachShadow(bool open)
{
    if (shadowRoot())
        return nullptr;
    auto* shadow = new DocumentFragment(&document());
    shadow->host_ = this;
    shadow->open_ = open;
    rare().shadowRoot = shadow;
    if (isConnected())
        setConnected(shadow, true);
    document().stateChanged(*this);  // the light children are no longer shown
    return shadow;
}

std::string Element::tagName() const
{
    if (ns_ == Namespace::Html)
        return asciiUpper(localName_.view());
    return localName_.str();
}

ElementRare& Element::rare()
{
    if (!rare_)
        rare_ = domNew<ElementRare>();
    return *rare_;
}

const DomString* Element::findAttribute(Atom name) const noexcept
{
    for (const Attribute& a : attrs_)
        if (a.name == name)
            return &a.value;
    return nullptr;
}

std::string_view Element::attribute(Atom name) const noexcept
{
    const DomString* v = findAttribute(name);
    return v ? v->view() : std::string_view();
}

bool Element::hasClass(Atom name) const noexcept
{
    for (Atom c : classes_)
        if (c == name)
            return true;
    return false;
}

void Element::setState(ElementState s, bool on)
{
    const std::uint16_t next = on ? std::uint16_t(state_ | s) : std::uint16_t(state_ & ~s);
    if (next == state_)
        return;
    state_ = next;
    // The states of the pointer and the focus change often, and most elements have no rule for them: when no
    // selector read the state of this element, no style can change, and the page only draws again.
    const std::uint16_t frequent = StateHover | StateActive | StateFocus | StateFocusVisible | StateFocusWithin;
    if (s & frequent)
        document().pointerStateChanged(*this, (statesRead_ & s) != 0, (statesReadInHas_ & s) != 0);
    else
        document().stateChanged(*this);
}

void Element::addParsedAttribute(Atom name, std::string_view value)
{
    if (findAttribute(name))
        return;
    Attribute& a = attrs_.emplace();
    a.name = name;
    a.value.assign(value);
    attributeChanged(name, value, false);
}

void Element::setAttribute(Atom name, std::string_view value)
{
    DomString* existing = nullptr;
    for (Attribute& a : attrs_)
        if (a.name == name)
            existing = &a.value;
    std::string old;
    const bool had = existing != nullptr;
    if (existing) {
        old = existing->str();
        existing->assign(value);
    } else {
        Attribute& a = attrs_.emplace();
        a.name = name;
        a.value.assign(value);
    }
    attributeChanged(name, value, false);
    document().attributeChanged(*this, name, had ? &old : nullptr);
}

bool Element::removeAttribute(Atom name)
{
    for (std::uint32_t i = 0; i < attrs_.size(); ++i) {
        if (attrs_[i].name == name) {
            std::string old = attrs_[i].value.str();
            attrs_.erase(i);
            attributeChanged(name, std::string_view(), true);
            document().attributeChanged(*this, name, &old);
            return true;
        }
    }
    return false;
}

void Element::attributeChanged(Atom name, std::string_view value, bool removed)
{
    if (name == names::id) {
        id_ = removed || value.empty() ? Atom() : document().atoms().intern(value);
    } else if (name == names::class_) {
        classes_.clear();
        if (!removed) {
            forEachToken(value, [&](std::string_view token) {
                Atom a = document().atoms().intern(token);
                if (!hasClass(a))
                    classes_.push(a);
            });
        }
    } else if (name == names::style_attr && !syncingStyle_) {
        if (inlineStyle_) {
            css::destroyDeclarationBlock(inlineStyle_);
            inlineStyle_ = nullptr;
        }
        if (!removed && !value.empty() && !document().styleAttributesBlocked)
            inlineStyle_ = css::parseDeclarationBlock(value, document());
    }
}

css::DeclarationBlock& Element::ensureInlineStyle()
{
    if (!inlineStyle_)
        inlineStyle_ = css::parseDeclarationBlock(std::string_view(), document());
    return *inlineStyle_;
}

void Element::syncStyleAttribute()
{
    syncingStyle_ = true;
    setAttribute(names::style_attr, inlineStyle_ ? css::serializeDeclarationBlock(*inlineStyle_) : std::string());
    syncingStyle_ = false;
}

Node* Element::cloneSelf(Document& into) const
{
    auto* e = new Element(&into, &into == &document() ? localName_ : into.atoms().intern(localName_.view()), ns_);
    for (const Attribute& a : attrs_)
        e->addParsedAttribute(&into == &document() ? a.name : into.atoms().intern(a.name.view()), a.value.view());
    if (rare_ && rare_->valueDirty) {
        e->rare().value = rare_->value;
        e->rare().valueDirty = true;
    }
    if (rare_ && rare_->checkedDirty) {
        e->rare().checked = rare_->checked;
        e->rare().checkedDirty = true;
    }
    return e;
}

double RangeState::snap(double v) const
{
    v = std::clamp(v, min, max);
    if (step > 0) {
        v = min + std::round((v - min) / step) * step;
        if (v > max)
            v -= step;
    }
    return v;
}

RangeState rangeState(const Element& input)
{
    RangeState s;
    parseHtmlFloat(input.attribute(names::min_attr), s.min);
    parseHtmlFloat(input.attribute(names::max_attr), s.max);
    s.max = std::max(s.max, s.min);
    if (equalsIgnoringCase(input.attribute(names::step_attr), "any"))
        s.step = 0;
    else if (double step = 0; parseHtmlFloat(input.attribute(names::step_attr), step) && step > 0)
        s.step = step;
    const ElementRare* r = input.rareIfExists();
    double v = 0;
    if (!parseHtmlFloat(r && r->valueDirty ? r->value.view() : input.attribute(names::value), v))
        v = s.min + (s.max - s.min) / 2;
    s.value = s.snap(v);
    return s;
}

bool isVoidElement(Atom n)
{
    using namespace names;
    return n == area || n == base || n == br || n == col || n == embed || n == hr || n == img || n == input ||
           n == link || n == meta || n == source || n == track || n == wbr || n == param || n == keygen ||
           n == basefont || n == bgsound || n == frame;
}

}  // namespace webkit
