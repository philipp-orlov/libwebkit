// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The DOM tree. Nodes live in the DOM heap (domHeap). A parent owns its children; a reference count keeps a node
// alive while something else holds it (a script wrapper, the page). A node with no parent and no reference is freed
// with its subtree; a child that someone still holds survives as the root of its own tree.
//
// Script wrappers: a node knows the identity of its wrapper, if it has one. The wrapper holds a reference to the
// node. The wrappers of a tree are held by the wrapper of the tree's root (for a document, the document's wrapper),
// so a property that a script put on an element, or a listener it added, stays as long as the tree can be reached.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "base/atom.hpp"
#include "base/heap.hpp"
#include "base/string.hpp"

namespace webkit {

class Document;
class Element;
class Node;
struct Event;
struct ComputedStyle;
struct LayoutBox;
namespace css {
struct DeclarationBlock;
struct StyleSheet;
}

/// A constructed style sheet (new CSSStyleSheet()): the rules of its text as parsed last. Documents and shadow roots
/// adopt it.
struct ConstructedSheet
{
    std::shared_ptr<css::StyleSheet> sheet;
};
using AdoptedSheets = std::vector<std::shared_ptr<ConstructedSheet>>;

enum class NodeType : std::uint8_t
{
    Element = 1,
    Text = 3,
    Comment = 8,
    Document = 9,
    DocumentType = 10,
    DocumentFragment = 11,
};

/// The state of a custom element. Failed: its constructor threw.
enum class CustomState : std::uint8_t
{
    None,
    Custom,
    Failed,
};

enum class Namespace : std::uint8_t
{
    Html,
    Svg,
    MathMl,
};

/// One event listener. `callback` is the identity of a script function or object (held by the target's wrapper).
struct Listener
{
    Atom type;
    const void* callback = nullptr;
    std::uint32_t place = 0;    ///< the hold of the callback on the wrapper
    std::uint8_t valueType = 0; ///< script::Type of the callback
    bool capture = false;
    bool once = false;
    bool passive = false;
    bool attribute = false;     ///< an "onclick" handler: from the attribute (callback null) or the property
    bool removed = false;
};

/// Something events go to: a node, the window, an XMLHttpRequest.
class EventTarget
{
public:
    EventTarget() = default;
    EventTarget(const EventTarget&) = delete;
    EventTarget& operator=(const EventTarget&) = delete;

    virtual void ref() = 0;
    virtual void deref() = 0;
    /// The next target on the propagation path.
    virtual EventTarget* eventParent(const Event&) { return nullptr; }
    virtual Node* asNode() { return nullptr; }

    HVec<Listener>& listeners();
    bool hasListeners() const { return listeners_ && !listeners_->empty(); }
    bool hasListenerFor(Atom type) const;

    const void* wrapper = nullptr;  ///< the identity of the script wrapper, or null

protected:
    virtual ~EventTarget();

private:
    HVec<Listener>* listeners_ = nullptr;
};

/// The side data of elements that need it: form controls, images, scripts, style sheets, scroll positions.
struct ElementRare;

class Node : public EventTarget
{
public:
    static void* operator new(std::size_t bytes) { return domAllocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) { domFree(p, bytes); }

    NodeType nodeType() const noexcept { return type_; }
    bool isElement() const noexcept { return type_ == NodeType::Element; }
    bool isText() const noexcept { return type_ == NodeType::Text; }
    bool isCharacterData() const noexcept { return type_ == NodeType::Text || type_ == NodeType::Comment; }
    bool isDocument() const noexcept { return type_ == NodeType::Document; }
    bool isFragment() const noexcept { return type_ == NodeType::DocumentFragment; }
    bool isShadowRoot() const noexcept;
    bool isContainer() const noexcept
    {
        return type_ == NodeType::Element || type_ == NodeType::Document || type_ == NodeType::DocumentFragment;
    }

    void ref() override { ++refs_; }
    void deref() override;
    std::uint32_t refCount() const noexcept { return refs_; }
    Node* asNode() override { return this; }
    EventTarget* eventParent(const Event&) override;

    Document& document() const noexcept { return *doc_; }
    Node* parent() const noexcept { return parent_; }
    Element* parentElement() const noexcept;
    Node* firstChild() const noexcept { return first_; }
    Node* lastChild() const noexcept { return last_; }
    Node* nextSibling() const noexcept { return next_; }
    Node* previousSibling() const noexcept { return prev_; }
    Node* root() noexcept;
    bool isConnected() const noexcept { return connected_; }
    std::uint32_t childCount() const noexcept;
    Node* childAt(std::uint32_t index) const noexcept;
    std::uint32_t indexInParent() const noexcept;

    /// Next node in tree order, staying inside `stayWithin` when given.
    Node* traverseNext(const Node* stayWithin = nullptr) const noexcept;
    Node* traverseNextSkippingChildren(const Node* stayWithin = nullptr) const noexcept;
    /// Next node in shadow-including tree order: an element's shadow root comes before its children.
    Node* traverseNextShadowIncluding(const Node* stayWithin = nullptr) const noexcept;
    bool contains(const Node* other) const noexcept;  ///< inclusive

    /// Tree changes. They return false (and change nothing) for an insertion that would make a cycle or put a node
    /// where it cannot go; the bindings throw HierarchyRequestError then.
    bool appendChild(Node* child);
    bool insertBefore(Node* child, Node* before);
    bool removeChild(Node* child);
    bool replaceChild(Node* newChild, Node* oldChild);
    void remove();
    void removeAllChildren();

    std::string textContent() const;
    void setTextContent(std::string_view text);
    /// A copy. Its document is `into` (this node's document when null).
    Node* clone(bool deep, Document* into = nullptr) const;
    /// This subtree, out of any tree, moves to the document `to`: its names become atoms of that document.
    void adoptInto(Document& to);
    std::string nodeName() const;

    // For the bindings: the root whose wrapper holds this node's wrapper, and the place of that hold; this node's
    // wrapper holds the root's wrapper in turn, at `rootPlace` (a node that a script keeps keeps its tree).
    Node* heldBy = nullptr;
    std::uint32_t heldPlace = 0;
    std::uint32_t rootPlace = 0;

    // Used by the parser and by tree changes.
    bool canHaveChild(const Node* child) const noexcept;

protected:
    Node(Document* doc, NodeType type);
    ~Node() override;
    virtual Node* cloneSelf(Document& into) const = 0;
    static void destroyTree(Node* root);
    void setConnected(Node* subtree, bool connected);
    friend class Document;

private:
    void link(Node* child, Node* before);
    void unlink(Node* child);

    Document* doc_;
    Node* parent_ = nullptr;
    Node* first_ = nullptr;
    Node* last_ = nullptr;
    Node* next_ = nullptr;
    Node* prev_ = nullptr;
    std::uint32_t refs_ = 0;
    NodeType type_;
    bool connected_ = false;

public:
    bool hasLiveLists = false;  ///< for the bindings: the wrapper holds the `childNodes` or `children` a script read
};

class CharacterData : public Node
{
public:
    std::string_view data() const noexcept { return data_.view(); }
    void setData(std::string_view text);
    void appendData(std::string_view text);  ///< the parser's appends: no change notification

protected:
    CharacterData(Document* doc, NodeType type, std::string_view text) : Node(doc, type), data_(text) {}

private:
    DomString data_;
};

class Text final : public CharacterData
{
public:
    Text(Document* doc, std::string_view text) : CharacterData(doc, NodeType::Text, text) {}

protected:
    Node* cloneSelf(Document& into) const override;
};

class Comment final : public CharacterData
{
public:
    Comment(Document* doc, std::string_view text) : CharacterData(doc, NodeType::Comment, text) {}

protected:
    Node* cloneSelf(Document& into) const override;
};

class DocumentType final : public Node
{
public:
    DocumentType(Document* doc, std::string_view name) : Node(doc, NodeType::DocumentType), name_(name) {}
    std::string_view name() const { return name_.view(); }

protected:
    Node* cloneSelf(Document& into) const override;

private:
    DomString name_;
};

class DocumentFragment final : public Node
{
public:
    explicit DocumentFragment(Document* doc) : Node(doc, NodeType::DocumentFragment) {}

    /// A shadow root: the element that shows its tree (null for other fragments, and after the host is gone).
    Element* host() const noexcept { return host_; }
    /// A shadow root of mode "open": element.shadowRoot gives it.
    bool isOpen() const noexcept { return open_; }

    AdoptedSheets adoptedSheets;  ///< of a shadow root: they come after its own sheets
    bool ofTemplate = false;      ///< the content of a <template>: custom elements in it, and in a clone of it, stay as they are

protected:
    Node* cloneSelf(Document& into) const override;

private:
    friend class Element;
    Element* host_ = nullptr;
    bool open_ = true;
};

struct Attribute
{
    Atom name;
    DomString value;
};

/// States that selectors read (:hover, :focus, ...).
enum ElementState : std::uint16_t
{
    StateHover = 1,
    StateActive = 2,
    StateFocus = 4,
    StateFocusVisible = 8,
    StateChecked = 16,
    StateVisited = 32,
    StateFocusWithin = 64,
    StatePopoverOpen = 128,  ///< the element shows as a popover
    StateFullscreen = 256,   ///< the full screen element of its document (the Fullscreen API)
};

class Element final : public Node
{
public:
    Element(Document* doc, Atom localName, Namespace ns = Namespace::Html);
    ~Element() override;

    Atom localName() const noexcept { return localName_; }
    Namespace ns() const noexcept { return ns_; }
    bool isHtml() const noexcept { return ns_ == Namespace::Html; }
    bool hasTag(Atom name) const noexcept { return localName_ == name && ns_ == Namespace::Html; }
    std::string tagName() const;  ///< upper case for HTML

    const HVec<Attribute>& attributes() const noexcept { return attrs_; }
    const DomString* findAttribute(Atom name) const noexcept;
    std::string_view attribute(Atom name) const noexcept;  ///< empty when absent
    bool hasAttribute(Atom name) const noexcept { return findAttribute(name) != nullptr; }
    void setAttribute(Atom name, std::string_view value);
    bool removeAttribute(Atom name);
    /// The parser's form: no change notification, no duplicate check beyond the first.
    void addParsedAttribute(Atom name, std::string_view value);

    Atom id() const noexcept { return id_; }
    const HVec<Atom>& classes() const noexcept { return classes_; }
    bool hasClass(Atom name) const noexcept;
    const css::DeclarationBlock* inlineStyle() const noexcept { return inlineStyle_; }
    /// The style attribute as declarations, made when missing (for element.style).
    css::DeclarationBlock& ensureInlineStyle();
    /// Write the declarations back into the style attribute (after element.style changed them).
    void syncStyleAttribute();

    std::uint16_t state() const noexcept { return state_; }
    void setState(ElementState s, bool on);
    /// A selector read these states of the element (`inHas`: in the argument of a :has(), which is about an element
    /// above). From then on, a change of one of them computes styles again.
    void noteStateRead(std::uint16_t states, bool inHas) const noexcept
    {
        statesRead_ |= states;
        if (inHas)
            statesReadInHas_ |= states;
    }

    ElementRare& rare();
    ElementRare* rareIfExists() const noexcept { return rare_; }

    /// The shadow root, or null. attachShadow gives null when the element has one already.
    DocumentFragment* shadowRoot() const noexcept;
    DocumentFragment* attachShadow(bool open);

    // Filled by the style and layout passes; valid until the next one.
    const ComputedStyle* style = nullptr;
    const ComputedStyle* beforeStyle = nullptr;
    const ComputedStyle* afterStyle = nullptr;
    LayoutBox* box = nullptr;

    CustomState customState() const { return customState_; }
    void setCustomState(CustomState state) { customState_ = state; }

protected:
    Node* cloneSelf(Document& into) const override;

private:
    friend class Node;
    void attributeChanged(Atom name, std::string_view value, bool removed);

    Atom localName_;
    Namespace ns_;
    std::uint16_t state_ = 0;
    mutable std::uint16_t statesRead_ = 0, statesReadInHas_ = 0;
    HVec<Attribute> attrs_;
    Atom id_;
    HVec<Atom> classes_;
    css::DeclarationBlock* inlineStyle_ = nullptr;
    ElementRare* rare_ = nullptr;
    bool syncingStyle_ = false;
    CustomState customState_ = CustomState::None;
};

/// A counted reference for C++ code that keeps a node (or another target).
template <class T>
class Ref
{
public:
    Ref() = default;
    Ref(T* p) : p_(p)
    {
        if (p_)
            p_->ref();
    }
    Ref(const Ref& o) : Ref(o.p_) {}
    Ref(Ref&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Ref& operator=(Ref o) noexcept
    {
        std::swap(p_, o.p_);
        return *this;
    }
    ~Ref()
    {
        if (p_)
            p_->deref();
    }
    T* get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    T& operator*() const noexcept { return *p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    void reset() { *this = Ref(); }

private:
    T* p_ = nullptr;
};

inline Element* toElement(Node* n) { return n && n->isElement() ? static_cast<Element*>(n) : nullptr; }
inline const Element* toElement(const Node* n) { return n && n->isElement() ? static_cast<const Element*>(n) : nullptr; }

/// The state of an <input type=range>: its limits, its step (0: any) and its value, as HTML sanitizes them.
struct RangeState
{
    double min = 0, max = 100, step = 1, value = 50;
    /// `v` brought into the limits and onto a step.
    double snap(double v) const;
};
RangeState rangeState(const Element& input);

/// Elements whose end tag the serializer leaves out and the parser closes at once.
bool isVoidElement(Atom name);

}  // namespace webkit
