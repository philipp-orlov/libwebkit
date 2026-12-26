// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The DOM as script sees it: Node, Element, Document, CharacterData, the HTML element interfaces, collections,
// classList, element.style and the custom element registry.

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "base/string.hpp"
#include "css/parser.hpp"
#include "css/properties.hpp"
#include "css/tokenizer.hpp"
#include "dom/flat_tree.hpp"
#include "dom/rare.hpp"
#include "net/cookies.hpp"
#include "dom/selector_query.hpp"
#include "html/parser.hpp"
#include "html/serializer.hpp"
#include "js/bindings_internal.hpp"
#include "layout/box.hpp"
#include "layout/layout.hpp"
#include "page/image_resource.hpp"
#include "style/resolver.hpp"
#include "style/style.hpp"
#include "svg/svg.hpp"
#include "webkit/platform.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

std::string ScriptHost::scriptCookies(const Url& url) { return cookies().get(url, cookieContextOf(firstParty(), true)); }

void ScriptHost::setScriptCookie(const Url& url, std::string_view line) { cookies().set(url, line, cookieContextOf(firstParty(), true)); }


namespace {

const char kStyleKey = 0;
const char kTokenListKey = 0;

/// element.style and getComputedStyle(): the element, and whether the values are computed ones.
struct StyleRef
{
    Ref<Node> element;
    bool computed = false;
    std::string pseudo;
};

struct TokenListRef
{
    Ref<Node> element;
    Atom attribute;
};

void finalizeStyle(void* p) { delete static_cast<StyleRef*>(p); }
void finalizeTokenList(void* p) { delete static_cast<TokenListRef*>(p); }

std::string dashedToCamel(std::string_view name)
{
    std::string out;
    bool up = false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '-') {
            up = i > 0;
            continue;
        }
        out += up ? toAsciiUpper(c) : c;
        up = false;
    }
    return out;
}

bool isFormControl(const Element& e)
{
    return e.hasTag(names::input) || e.hasTag(names::textarea) || e.hasTag(names::select) || e.hasTag(names::button);
}

}  // namespace

Value Bindings::Impl::protoForElement(const Element& element)
{
    if (CustomElementDefinition* def = definitionFor(element); def && upgrading == &element)
        return def->prototype;
    if (element.ns() == Namespace::Svg) {
        auto it = svgElementProtos.find(element.localName().data());
        return it != svgElementProtos.end() ? it->second : svgElementProto;
    }
    if (element.ns() != Namespace::Html)
        return elementProto;
    auto it = elementProtos.find(element.localName().data());
    return it != elementProtos.end() ? it->second : htmlElementProto;
}

Value Bindings::Impl::array(const std::vector<Element*>& elements, bool)
{
    Value a = ctx.array(elements.size());
    for (Element* e : elements)
        a.push(wrap(e));
    a.setPrototype(collectionProto);
    return a;
}

Value Bindings::Impl::nodeList(const std::vector<Node*>& nodes)
{
    Value a = ctx.array(nodes.size());
    for (Node* n : nodes)
        a.push(wrap(n));
    a.setPrototype(nodeListProto);
    return a;
}

Value Bindings::Impl::rect(float x, float y, float w, float h)
{
    Value r = ctx.object();
    r.setPrototype(rectProto);
    r.set("x", Value(double(x)));
    r.set("y", Value(double(y)));
    r.set("width", Value(double(w)));
    r.set("height", Value(double(h)));
    r.set("left", Value(double(std::min(x, x + w))));
    r.set("top", Value(double(std::min(y, y + h))));
    r.set("right", Value(double(std::max(x, x + w))));
    r.set("bottom", Value(double(std::max(y, y + h))));
    return r;
}

void Bindings::Impl::installNodes()
{
    Document& doc = host.document();
    AtomTable& atoms = doc.atoms();
    auto nodeThis = [this](CallInfo& c) -> Node& {
        Node* n = nodeOf(c.thisValue());
        if (!n)
            throwType("Illegal invocation");
        return *n;
    };
    // The bounds of an element of an <svg> that has a box: on the page, or with `local` in the element's user space.
    auto svgBounds = [this](Element& e, bool local, float out[4]) {
        if (e.ns() != Namespace::Svg)
            return false;
        const Element* root = nullptr;
        for (const Element* a = &e; a; a = toElement(a->parent()))
            if (a->ns() == Namespace::Svg && a->localName() == names::svg && a->box)
                root = a;
        Rect r;
        if (!root || !elementRect(*root, r))
            return false;
        const LayoutBox& box = *root->box;
        if (!svg::bounds(*root, r.x + box.contentX(), r.y + box.contentY(), box.contentWidth(), box.contentHeight(), e, local,
                         host.platform(), out))
            return false;
        if (!local) {
            // On the page: with the CSS transforms of the <svg> box and of the boxes around it.
            Rect on{out[0], out[1], out[2], out[3]};
            applyElementTransforms(*root, on);
            out[0] = on.x, out[1] = on.y, out[2] = on.w, out[3] = on.h;
        }
        return true;
    };
    auto elementThis = [this](CallInfo& c) -> Element& {
        Element* e = elementOf(c.thisValue());
        if (!e)
            throwType("Illegal invocation");
        return *e;
    };
    auto argNode = [this](CallInfo& c, std::size_t i) -> Node* {
        Node* n = nodeOf(c.arg(i));
        if (!n)
            throwType("The argument is not a Node");
        return n;
    };
    // Nodes and strings (append, prepend, before, ...) as one node: a fragment when there are several.
    auto nodesFrom = [this](CallInfo& c, Node& context) -> Ref<Node> {
        Document& d = context.document();
        if (c.size() == 1) {
            if (Node* n = nodeOf(c.arg(0)))
                return Ref<Node>(n);
            return Ref<Node>(new Text(&d, c.arg(0).toString()));
        }
        Ref<Node> fragment(new DocumentFragment(&d));
        for (std::size_t i = 0; i < c.size(); ++i) {
            Node* n = nodeOf(c.arg(i));
            if (!n) {
                fragment->appendChild(new Text(&d, c.arg(i).toString()));
                continue;
            }
            Ref<Node> keep(n);
            fragment->appendChild(n);
        }
        return fragment;
    };
    auto hierarchy = [this](bool ok) {
        if (!ok)
            throwDom("HierarchyRequestError", "The operation would yield an incorrect node tree.");
    };
    // Insert a node or a fragment's children.
    auto insert = [hierarchy](Node& parent, Node* child, Node* before) {
        if (child->isFragment()) {
            Ref<Node> keep(child);
            while (Node* c = child->firstChild())
                hierarchy(parent.insertBefore(c, before));
            return;
        }
        hierarchy(parent.insertBefore(child, before));
    };

    // ---------------------------------------------------------------------------------------------- Node ---
    makeClass("Node", nodeProto, eventTargetProto);
    {
        Value& p = nodeProto;
        Value ctor = p.get("constructor");
        static const char* const kTypes[] = {nullptr, "ELEMENT_NODE", "ATTRIBUTE_NODE", "TEXT_NODE", "CDATA_SECTION_NODE",
                                             nullptr, nullptr, "PROCESSING_INSTRUCTION_NODE", "COMMENT_NODE",
                                             "DOCUMENT_NODE", "DOCUMENT_TYPE_NODE", "DOCUMENT_FRAGMENT_NODE"};
        for (int i = 1; i < 12; ++i) {
            if (!kTypes[i])
                continue;
            p.defineProperty(kTypes[i], Value(i), script::PropertyFlags::Enumerable);
            ctor.defineProperty(kTypes[i], Value(i), script::PropertyFlags::Enumerable);
        }
        static const std::pair<const char*, int> kPositions[] = {
            {"DOCUMENT_POSITION_DISCONNECTED", 1}, {"DOCUMENT_POSITION_PRECEDING", 2}, {"DOCUMENT_POSITION_FOLLOWING", 4},
            {"DOCUMENT_POSITION_CONTAINS", 8},     {"DOCUMENT_POSITION_CONTAINED_BY", 16}};
        for (const auto& kp : kPositions) {
            p.defineProperty(kp.first, Value(kp.second), script::PropertyFlags::Enumerable);
            ctor.defineProperty(kp.first, Value(kp.second), script::PropertyFlags::Enumerable);
        }
        accessor(p, "nodeType", [nodeThis](CallInfo& c) { return Value(int(nodeThis(c).nodeType())); });
        accessor(p, "nodeName", [this, nodeThis](CallInfo& c) { return str(nodeThis(c).nodeName()); });
        accessor(p, "nodeValue",
                 [this, nodeThis](CallInfo& c) {
                     Node& n = nodeThis(c);
                     return n.isCharacterData() ? str(static_cast<CharacterData&>(n).data()) : Value::null();
                 },
                 [nodeThis](CallInfo& c) {
                     Node& n = nodeThis(c);
                     if (n.isCharacterData())
                         static_cast<CharacterData&>(n).setData(c.arg(0).isNull() ? std::string() : c.arg(0).toString());
                     return Value::undefined();
                 });
        accessor(p, "textContent",
                 [this, nodeThis](CallInfo& c) {
                     Node& n = nodeThis(c);
                     return n.isDocument() || n.nodeType() == NodeType::DocumentType ? Value::null() : str(n.textContent());
                 },
                 [nodeThis](CallInfo& c) {
                     Node& n = nodeThis(c);
                     if (!n.isDocument())
                         n.setTextContent(c.arg(0).isNull() ? std::string() : c.arg(0).toString());
                     return Value::undefined();
                 });
        accessor(p, "parentNode", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).parent()); });
        accessor(p, "parentElement", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).parentElement()); });
        accessor(p, "firstChild", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).firstChild()); });
        accessor(p, "lastChild", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).lastChild()); });
        accessor(p, "previousSibling", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).previousSibling()); });
        accessor(p, "nextSibling", [this, nodeThis](CallInfo& c) { return wrapOrNull(nodeThis(c).nextSibling()); });
        accessor(p, "ownerDocument", [this, nodeThis](CallInfo& c) {
            Node& n = nodeThis(c);
            return n.isDocument() ? Value::null() : wrap(&n.document());
        });
        accessor(p, "isConnected", [nodeThis](CallInfo& c) { return Value(nodeThis(c).isConnected()); });
        accessor(p, "baseURI", [this, nodeThis](CallInfo& c) { return str(nodeThis(c).document().baseUrl().href()); });
        accessor(p, "childNodes", [this, nodeThis](CallInfo& c) { return liveList(nodeThis(c), false); });
        method(p, "hasChildNodes", [nodeThis](CallInfo& c) { return Value(nodeThis(c).firstChild() != nullptr); });
        method(p, "appendChild", [nodeThis, argNode, insert](CallInfo& c) {
            Node* child = argNode(c, 0);
            insert(nodeThis(c), child, nullptr);
            return c.arg(0);
        }, 1);
        method(p, "insertBefore", [this, nodeThis, argNode, insert](CallInfo& c) {
            Node& parent = nodeThis(c);
            Node* child = argNode(c, 0);
            Node* before = c.arg(1).isNullish() ? nullptr : argNode(c, 1);
            if (before && before->parent() != &parent)
                throwDom("NotFoundError", "The node before which the new node is to be inserted is not a child of this node.");
            insert(parent, child, before);
            return c.arg(0);
        }, 2);
        method(p, "removeChild", [this, nodeThis, argNode](CallInfo& c) {
            Node* child = argNode(c, 0);
            if (!nodeThis(c).removeChild(child))
                throwDom("NotFoundError", "The node to be removed is not a child of this node.");
            return c.arg(0);
        }, 1);
        method(p, "replaceChild", [this, nodeThis, argNode, insert, hierarchy](CallInfo& c) {
            Node& parent = nodeThis(c);
            Node* next = argNode(c, 0);
            Node* old = argNode(c, 1);
            if (old->parent() != &parent)
                throwDom("NotFoundError", "The node to be replaced is not a child of this node.");
            if (next->isFragment()) {
                Node* before = old->nextSibling();
                Ref<Node> keep(old);
                parent.removeChild(old);
                insert(parent, next, before);
            } else {
                hierarchy(parent.replaceChild(next, old));
            }
            return c.arg(1);
        }, 2);
        method(p, "cloneNode", [this, nodeThis](CallInfo& c) {
            Node& node = nodeThis(c);
            Node* copy = node.clone(c.arg(0).toBool());
            Value w = wrap(copy);
            Node* root = node.root();
            const bool ofTemplate = root->isFragment() && static_cast<DocumentFragment*>(root)->ofTemplate;
            if (ofTemplate && copy->isFragment())
                static_cast<DocumentFragment*>(copy)->ofTemplate = true;
            if (!ofTemplate && &node.document() == &host.document())
                upgradeTree(*copy);
            return w;
        }, 0);
        method(p, "contains", [this, nodeThis](CallInfo& c) {
            Node* other = nodeOf(c.arg(0));
            return Value(other && nodeThis(c).contains(other));
        }, 1);
        method(p, "getRootNode", [this, nodeThis](CallInfo& c) {
            Node* root = nodeThis(c).root();
            if (c.arg(0).isObject() && c.arg(0).get("composed").toBool())
                while (root->isShadowRoot())
                    root = static_cast<DocumentFragment*>(root)->host()->root();
            return wrap(root);
        });
        method(p, "isSameNode", [this, nodeThis](CallInfo& c) { return Value(nodeOf(c.arg(0)) == &nodeThis(c)); }, 1);
        method(p, "isEqualNode", [this, nodeThis](CallInfo& c) {
            Node* other = nodeOf(c.arg(0));
            return Value(other && outerHtml(*other) == outerHtml(nodeThis(c)) && other->nodeType() == nodeThis(c).nodeType());
        }, 1);
        method(p, "compareDocumentPosition", [this, nodeThis](CallInfo& c) {
            Node& a = nodeThis(c);
            Node* b = nodeOf(c.arg(0));
            if (!b)
                throwType("compareDocumentPosition: not a Node");
            if (b == &a)
                return Value(0);
            if (a.root() != b->root())
                return Value(1 | 32 | (&a < b ? 4 : 2));
            if (a.contains(b))
                return Value(16 | 4);
            if (b->contains(&a))
                return Value(8 | 2);
            for (Node* n = &a; n; n = n->traverseNext())
                if (n == b)
                    return Value(4);
            return Value(2);
        }, 1);
        method(p, "normalize", [nodeThis](CallInfo& c) {
            Node& root = nodeThis(c);
            std::vector<Node*> texts;
            for (Node* n = root.firstChild() ? root.traverseNext(&root) : nullptr; n; n = n->traverseNext(&root))
                if (n->isText())
                    texts.push_back(n);
            for (Node* t : texts) {
                if (!t->parent())
                    continue;
                Ref<Node> keep(t);
                auto* text = static_cast<CharacterData*>(t);
                while (Node* next = t->nextSibling()) {
                    if (!next->isText())
                        break;
                    text->setData(std::string(text->data()) + std::string(static_cast<CharacterData*>(next)->data()));
                    next->remove();
                }
                if (text->data().empty())
                    t->remove();
            }
            return Value::undefined();
        });
        method(p, "lookupNamespaceURI", [](CallInfo&) { return Value::null(); }, 1);
        method(p, "isDefaultNamespace", [](CallInfo&) { return Value(false); }, 1);
    }

    // ------------------------------------------------------------------------------ ParentNode, ChildNode ---
    auto parentNode = [&](Value& p) {
        accessor(p, "children", [this, nodeThis](CallInfo& c) { return liveList(nodeThis(c), true); });
        accessor(p, "childElementCount", [nodeThis](CallInfo& c) {
            int count = 0;
            for (Node* n = nodeThis(c).firstChild(); n; n = n->nextSibling())
                count += n->isElement();
            return Value(count);
        });
        accessor(p, "firstElementChild", [this, nodeThis](CallInfo& c) {
            for (Node* n = nodeThis(c).firstChild(); n; n = n->nextSibling())
                if (n->isElement())
                    return wrap(n);
            return Value::null();
        });
        accessor(p, "lastElementChild", [this, nodeThis](CallInfo& c) {
            for (Node* n = nodeThis(c).lastChild(); n; n = n->previousSibling())
                if (n->isElement())
                    return wrap(n);
            return Value::null();
        });
        method(p, "append", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& parent = nodeThis(c);
            if (c.size() == 0)
                return Value::undefined();
            Ref<Node> n = nodesFrom(c, parent);
            insert(parent, n.get(), nullptr);
            return Value::undefined();
        }, 0);
        method(p, "prepend", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& parent = nodeThis(c);
            if (c.size() == 0)
                return Value::undefined();
            Ref<Node> n = nodesFrom(c, parent);
            insert(parent, n.get(), parent.firstChild());
            return Value::undefined();
        }, 0);
        method(p, "replaceChildren", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& parent = nodeThis(c);
            Ref<Node> n;
            if (c.size())
                n = nodesFrom(c, parent);
            parent.removeAllChildren();
            if (n)
                insert(parent, n.get(), nullptr);
            return Value::undefined();
        }, 0);
        method(p, "querySelector", [this, nodeThis](CallInfo& c) {
            Element* out = nullptr;
            if (!querySelector(nodeThis(c), c.arg(0).toString(), out))
                throwDom("SyntaxError", "'" + c.arg(0).toString() + "' is not a valid selector.");
            return wrapOrNull(out);
        }, 1);
        method(p, "querySelectorAll", [this, nodeThis](CallInfo& c) {
            std::vector<Element*> out;
            if (!querySelectorAll(nodeThis(c), c.arg(0).toString(), out))
                throwDom("SyntaxError", "'" + c.arg(0).toString() + "' is not a valid selector.");
            std::vector<Node*> nodes(out.begin(), out.end());
            return nodeList(nodes);
        }, 1);
        method(p, "getElementsByTagName", [this, nodeThis](CallInfo& c) {
            std::vector<Element*> out;
            elementsByTagName(nodeThis(c), c.arg(0).toString(), out);
            return array(out, true);
        }, 1);
        method(p, "getElementsByTagNameNS", [this, nodeThis](CallInfo& c) {
            std::vector<Element*> out;
            elementsByTagName(nodeThis(c), c.arg(1).toString(), out);
            return array(out, true);
        }, 2);
        method(p, "getElementsByClassName", [this, nodeThis](CallInfo& c) {
            std::vector<Element*> out;
            elementsByClassName(nodeThis(c), c.arg(0).toString(), out);
            return array(out, true);
        }, 1);
    };
    auto childNode = [&](Value& p) {
        method(p, "remove", [nodeThis](CallInfo& c) {
            nodeThis(c).remove();
            return Value::undefined();
        });
        method(p, "before", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& n = nodeThis(c);
            if (!n.parent() || c.size() == 0)
                return Value::undefined();
            Ref<Node> parent(n.parent());
            Ref<Node> x = nodesFrom(c, n);
            insert(*parent, x.get(), &n);
            return Value::undefined();
        }, 0);
        method(p, "after", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& n = nodeThis(c);
            if (!n.parent() || c.size() == 0)
                return Value::undefined();
            Ref<Node> parent(n.parent());
            Ref<Node> x = nodesFrom(c, n);
            insert(*parent, x.get(), n.nextSibling());
            return Value::undefined();
        }, 0);
        method(p, "replaceWith", [nodeThis, nodesFrom, insert](CallInfo& c) {
            Node& n = nodeThis(c);
            if (!n.parent())
                return Value::undefined();
            Ref<Node> keep(&n);
            Ref<Node> parent(n.parent());
            Ref<Node> x = c.size() ? nodesFrom(c, n) : Ref<Node>();
            Node* next = n.nextSibling();
            n.remove();
            if (x)
                insert(*parent, x.get(), next && next->parent() == parent.get() ? next : nullptr);
            return Value::undefined();
        }, 0);
        accessor(p, "previousElementSibling", [this, nodeThis](CallInfo& c) {
            for (Node* n = nodeThis(c).previousSibling(); n; n = n->previousSibling())
                if (n->isElement())
                    return wrap(n);
            return Value::null();
        });
        accessor(p, "nextElementSibling", [this, nodeThis](CallInfo& c) {
            for (Node* n = nodeThis(c).nextSibling(); n; n = n->nextSibling())
                if (n->isElement())
                    return wrap(n);
            return Value::null();
        });
    };

    // ------------------------------------------------------------------------------------ CharacterData ---
    makeClass("CharacterData", characterDataProto, nodeProto);
    {
        Value& p = characterDataProto;
        auto cd = [nodeThis](CallInfo& c) -> CharacterData& {
            Node& n = nodeThis(c);
            return static_cast<CharacterData&>(n);
        };
        auto units = [](std::string_view s) { return utf16Length(s); };
        // UTF-16 offsets to byte offsets.
        auto byteAt = [](std::string_view s, std::size_t unit) {
            std::size_t i = 0, u = 0;
            while (i < s.size() && u < unit) {
                const std::uint32_t cp = nextCodePoint(s, i);
                u += cp >= 0x10000 ? 2 : 1;
            }
            return i;
        };
        accessor(p, "data", [this, cd](CallInfo& c) { return str(cd(c).data()); },
                 [cd](CallInfo& c) {
                     cd(c).setData(c.arg(0).isNull() ? std::string() : c.arg(0).toString());
                     return Value::undefined();
                 });
        accessor(p, "length", [cd, units](CallInfo& c) { return Value(std::uint32_t(units(cd(c).data()))); });
        method(p, "appendData", [cd](CallInfo& c) {
            cd(c).setData(std::string(cd(c).data()) + c.arg(0).toString());
            return Value::undefined();
        }, 1);
        method(p, "substringData", [this, cd, byteAt](CallInfo& c) {
            std::string_view d = cd(c).data();
            const std::size_t a = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())));
            const std::size_t b = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())) + std::size_t(std::max(0, c.arg(1).toInt())));
            return str(d.substr(a, b - a));
        }, 2);
        method(p, "insertData", [cd, byteAt](CallInfo& c) {
            std::string d(cd(c).data());
            d.insert(byteAt(d, std::size_t(std::max(0, c.arg(0).toInt()))), c.arg(1).toString());
            cd(c).setData(d);
            return Value::undefined();
        }, 2);
        method(p, "deleteData", [cd, byteAt](CallInfo& c) {
            std::string d(cd(c).data());
            const std::size_t a = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())));
            const std::size_t b = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())) + std::size_t(std::max(0, c.arg(1).toInt())));
            d.erase(a, b - a);
            cd(c).setData(d);
            return Value::undefined();
        }, 2);
        method(p, "replaceData", [cd, byteAt](CallInfo& c) {
            std::string d(cd(c).data());
            const std::size_t a = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())));
            const std::size_t b = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())) + std::size_t(std::max(0, c.arg(1).toInt())));
            d.replace(a, b - a, c.arg(2).toString());
            cd(c).setData(d);
            return Value::undefined();
        }, 3);
        childNode(p);
        makeClass("Text", textProto, characterDataProto, [this](CallInfo& c) -> Value {
            Node* n = new Text(&host.document(), c.size() ? c.arg(0).toString() : std::string());
            Value w = wrap(n);
            return w;
        });
        // The rectangles of the UTF-16 units [start, end) of the text on its lines (for Range).
        method(textProto, "__rects", [this, cd, byteAt](CallInfo& c) {
            CharacterData& t = cd(c);
            Value a = ctx.array();
            Element* parent = toElement(t.parent());
            if (!parent)
                return a;
            host.updateLayout();
            const std::string_view d = t.data();
            const std::size_t units = std::size_t(std::max(0, c.arg(1).toInt()));
            const std::size_t from = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())));
            // (The end of the data is the end of the text of the box, which can be longer or shorter.)
            const std::size_t to = byteAt(d, units) >= d.size() ? std::size_t(-1) : byteAt(d, units);
            std::vector<Rect> rects;
            textRects(t, *parent, from, to, host.platform(), rects);
            for (const Rect& r : rects)
                a.push(rect(r.x - host.scrollX(), r.y - host.scrollY(), r.w, r.h));
            return a;
        }, 2);
        method(textProto, "splitText", [this, cd, byteAt](CallInfo& c) {
            CharacterData& t = cd(c);
            std::string d(t.data());
            const std::size_t at = byteAt(d, std::size_t(std::max(0, c.arg(0).toInt())));
            Node* rest = new Text(&t.document(), d.substr(at));
            Value w = wrap(rest);
            t.setData(d.substr(0, at));
            if (t.parent())
                t.parent()->insertBefore(rest, t.nextSibling());
            return w;
        }, 1);
        accessor(textProto, "wholeText", [this, cd](CallInfo& c) {
            Node* n = &cd(c);
            while (n->previousSibling() && n->previousSibling()->isText())
                n = n->previousSibling();
            std::string out;
            for (; n && n->isText(); n = n->nextSibling())
                out += static_cast<CharacterData*>(n)->data();
            return str(out);
        });
        makeClass("Comment", commentProto, characterDataProto, [this](CallInfo& c) -> Value {
            return wrap(new Comment(&host.document(), c.size() ? c.arg(0).toString() : std::string()));
        });
        Value cdata;
        makeClass("CDATASection", cdata, textProto);
        Value instruction;
        makeClass("ProcessingInstruction", instruction, characterDataProto);
    }

    // ------------------------------------------------------------------------------------- DocumentType ---
    makeClass("DocumentType", docTypeProto, nodeProto);
    accessor(docTypeProto, "name", [this, nodeThis](CallInfo& c) {
        return str(static_cast<DocumentType&>(nodeThis(c)).name());
    });
    accessor(docTypeProto, "publicId", [this](CallInfo&) { return str(""); });
    accessor(docTypeProto, "systemId", [this](CallInfo&) { return str(""); });
    childNode(docTypeProto);

    // ---------------------------------------------------------------------------------- DocumentFragment ---
    makeClass("DocumentFragment", fragmentProto, nodeProto, [this](CallInfo&) -> Value {
        return wrap(new DocumentFragment(&host.document()));
    });
    parentNode(fragmentProto);
    method(fragmentProto, "getElementById", [this, nodeThis](CallInfo& c) {
        const std::string id = c.arg(0).toString();
        Node& root = nodeThis(c);
        for (Node* n = root.firstChild() ? root.traverseNext(&root) : nullptr; n; n = n->traverseNext(&root))
            if (Element* e = toElement(n); e && e->id().view() == id)
                return wrap(e);
        return Value::null();
    }, 1);
    makeClass("ShadowRoot", shadowRootProto, fragmentProto);
    {
        Value& p = shadowRootProto;
        auto shadowThis = [this](CallInfo& c) -> DocumentFragment& {
            Node* n = nodeOf(c.thisValue());
            if (!n || !n->isShadowRoot())
                throwType("Illegal invocation");
            return *static_cast<DocumentFragment*>(n);
        };
        accessor(p, "host", [this, shadowThis](CallInfo& c) { return wrap(shadowThis(c).host()); });
        accessor(p, "mode", [this, shadowThis](CallInfo& c) { return str(shadowThis(c).isOpen() ? "open" : "closed"); });
        accessor(p, "delegatesFocus", [](CallInfo&) { return Value(false); });
        accessor(p, "activeElement", [](CallInfo&) { return Value::null(); });
        accessor(p, "innerHTML", [this, shadowThis](CallInfo& c) { return str(innerHtml(shadowThis(c))); },
                 [shadowThis](CallInfo& c) {
                     DocumentFragment& shadow = shadowThis(c);
                     Element& host = *shadow.host();
                     shadow.removeAllChildren();
                     Ref<DocumentFragment> fragment(new DocumentFragment(&host.document()));
                     HtmlParser::parseFragment(c.arg(0).isNull() ? std::string() : c.arg(0).toString(), host, *fragment);
                     while (Node* n = fragment->firstChild())
                         shadow.appendChild(n);
                     return Value::undefined();
                 });
    }

    // ---------------------------------------------------------------------------------------- Element ---
    makeClass("Element", elementProto, nodeProto);
    {
        Value& p = elementProto;
        parentNode(p);
        childNode(p);
        accessor(p, "tagName", [this, elementThis](CallInfo& c) { return str(elementThis(c).tagName()); });
        accessor(p, "localName", [this, elementThis](CallInfo& c) { return atomValue(elementThis(c).localName()); });
        accessor(p, "namespaceURI", [this, elementThis](CallInfo& c) {
            switch (elementThis(c).ns()) {
            case Namespace::Svg: return str("http://www.w3.org/2000/svg");
            case Namespace::MathMl: return str("http://www.w3.org/1998/Math/MathML");
            default: return str("http://www.w3.org/1999/xhtml");
            }
        });
        accessor(p, "prefix", [](CallInfo&) { return Value::null(); });
        auto attrName = [](Element& e, const Value& v) {
            const std::string n = v.toString();
            return e.isHtml() ? e.document().atoms().internLower(n) : e.document().atoms().intern(n);
        };
        auto findName = [](Element& e, const Value& v) -> Atom {
            const std::string n = v.toString();
            return e.isHtml() ? e.document().atoms().find(asciiLower(n)) : e.document().atoms().find(n);
        };
        accessor(p, "id", [this, elementThis](CallInfo& c) { return atomValue(elementThis(c).id()); },
                 [elementThis](CallInfo& c) {
                     elementThis(c).setAttribute(names::id, c.arg(0).toString());
                     return Value::undefined();
                 });
        accessor(p, "className", [this, elementThis](CallInfo& c) { return str(elementThis(c).attribute(names::class_)); },
                 [elementThis](CallInfo& c) {
                     elementThis(c).setAttribute(names::class_, c.arg(0).toString());
                     return Value::undefined();
                 });
        accessor(p, "slot", [this, elementThis](CallInfo& c) {
            return str(elementThis(c).attribute(elementThis(c).document().atoms().intern("slot")));
        }, [elementThis](CallInfo& c) {
            elementThis(c).setAttribute(names::slot, c.arg(0).toString());
            return Value::undefined();
        });
        method(p, "getAttribute", [this, elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = findName(e, c.arg(0));
            const DomString* v = a.empty() ? nullptr : e.findAttribute(a);
            return v ? str(v->view()) : Value::null();
        }, 1);
        method(p, "getAttributeNS", [this, elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = findName(e, c.arg(1));
            const DomString* v = a.empty() ? nullptr : e.findAttribute(a);
            return v ? str(v->view()) : Value::null();
        }, 2);
        method(p, "setAttribute", [this, elementThis, attrName](CallInfo& c) {
            Element& e = elementThis(c);
            const std::string n = c.arg(0).toString();
            if (n.empty() || n.find_first_of(" \t\n\f\r/>\"'=") != std::string::npos)
                throwDom("InvalidCharacterError", "'" + n + "' is not a valid attribute name.");
            e.setAttribute(attrName(e, c.arg(0)), c.arg(1).toString());
            return Value::undefined();
        }, 2);
        method(p, "setAttributeNS", [elementThis, attrName](CallInfo& c) {
            Element& e = elementThis(c);
            std::string n = c.arg(1).toString();
            if (const std::size_t colon = n.find(':'); colon != std::string::npos && e.ns() != Namespace::Svg)
                n = n.substr(colon + 1);
            e.setAttribute(e.document().atoms().intern(n), c.arg(2).toString());
            (void)attrName;
            return Value::undefined();
        }, 3);
        method(p, "removeAttribute", [elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            if (const Atom a = findName(e, c.arg(0)); !a.empty())
                e.removeAttribute(a);
            return Value::undefined();
        }, 1);
        method(p, "removeAttributeNS", [elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            if (const Atom a = findName(e, c.arg(1)); !a.empty())
                e.removeAttribute(a);
            return Value::undefined();
        }, 2);
        method(p, "hasAttribute", [elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = findName(e, c.arg(0));
            return Value(!a.empty() && e.hasAttribute(a));
        }, 1);
        method(p, "hasAttributeNS", [elementThis, findName](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = findName(e, c.arg(1));
            return Value(!a.empty() && e.hasAttribute(a));
        }, 2);
        method(p, "toggleAttribute", [elementThis, attrName](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = attrName(e, c.arg(0));
            const bool has = e.hasAttribute(a);
            const bool want = c.size() > 1 && !c.arg(1).isUndefined() ? c.arg(1).toBool() : !has;
            if (want && !has)
                e.setAttribute(a, "");
            else if (!want && has)
                e.removeAttribute(a);
            return Value(want);
        }, 1);
        method(p, "hasAttributes", [elementThis](CallInfo& c) { return Value(!elementThis(c).attributes().empty()); });
        method(p, "getAttributeNames", [this, elementThis](CallInfo& c) {
            Value a = ctx.array();
            for (const Attribute& at : elementThis(c).attributes())
                a.push(atomValue(at.name));
            return a;
        });
        accessor(p, "innerHTML", [this, elementThis](CallInfo& c) { return str(innerHtml(elementThis(c))); },
                 [this, elementThis](CallInfo& c) {
                     Element& e = elementThis(c);
                     Node* target = &e;
                     if (e.hasTag(names::template_)) {
                         Ref<DocumentFragment>& content = e.rare().templateContent;
                         if (!content) {
                             content = Ref<DocumentFragment>(new DocumentFragment(&e.document()));
                             content->ofTemplate = true;
                         }
                         target = content.get();
                     }
                     target->removeAllChildren();
                     Ref<DocumentFragment> fragment(new DocumentFragment(&e.document()));
                     HtmlParser::parseFragment(c.arg(0).isNull() ? std::string() : c.arg(0).toString(), e, *fragment);
                     while (Node* n = fragment->firstChild())
                         target->appendChild(n);
                     (void)this;
                     return Value::undefined();
                 });
        accessor(p, "outerHTML", [this, elementThis](CallInfo& c) { return str(outerHtml(elementThis(c))); },
                 [this, elementThis](CallInfo& c) {
                     Element& e = elementThis(c);
                     Node* parent = e.parent();
                     if (!parent)
                         return Value::undefined();
                     if (parent->isDocument())
                         throwDom("NoModificationAllowedError", "The element's parent is the document.");
                     Element* context = toElement(parent);
                     Ref<DocumentFragment> fragment(new DocumentFragment(&e.document()));
                     Ref<Element> body(context ? nullptr : e.document().createElement("body"));
                     HtmlParser::parseFragment(c.arg(0).toString(), context ? *context : *body, *fragment);
                     Ref<Node> keep(&e);
                     Node* before = e.nextSibling();
                     e.remove();
                     while (Node* n = fragment->firstChild())
                         parent->insertBefore(n, before);
                     return Value::undefined();
                 });
        auto adjacent = [this](Element& e, const std::string& where, Node* node) -> bool {
            const std::string w = asciiLower(where);
            if (w == "beforebegin") {
                if (!e.parent())
                    return false;
                e.parent()->insertBefore(node, &e);
            } else if (w == "afterbegin") {
                e.insertBefore(node, e.firstChild());
            } else if (w == "beforeend") {
                e.appendChild(node);
            } else if (w == "afterend") {
                if (!e.parent())
                    return false;
                e.parent()->insertBefore(node, e.nextSibling());
            } else {
                throwDom("SyntaxError", "'" + where + "' is not a valid position.");
            }
            return true;
        };
        method(p, "insertAdjacentHTML", [elementThis, adjacent](CallInfo& c) {
            Element& e = elementThis(c);
            const std::string where = asciiLower(c.arg(0).toString());
            Element* context = (where == "beforebegin" || where == "afterend") ? e.parentElement() : &e;
            Ref<DocumentFragment> fragment(new DocumentFragment(&e.document()));
            Ref<Element> body(context ? nullptr : e.document().createElement("body"));
            HtmlParser::parseFragment(c.arg(1).toString(), context ? *context : *body, *fragment);
            std::vector<Node*> nodes;
            for (Node* n = fragment->firstChild(); n; n = n->nextSibling())
                nodes.push_back(n);
            // Each node after the one before keeps the order for "afterbegin" and "afterend".
            Node* anchor = nullptr;
            for (Node* n : nodes) {
                Ref<Node> keep(n);
                if (!anchor) {
                    adjacent(e, where, n);
                } else {
                    anchor->parent()->insertBefore(n, anchor->nextSibling());
                }
                anchor = n;
            }
            return Value::undefined();
        }, 2);
        method(p, "insertAdjacentElement", [this, elementThis, adjacent](CallInfo& c) {
            Element* n = elementOf(c.arg(1));
            if (!n)
                throwType("insertAdjacentElement: not an Element");
            return adjacent(elementThis(c), c.arg(0).toString(), n) ? c.arg(1) : Value::null();
        }, 2);
        method(p, "insertAdjacentText", [elementThis, adjacent](CallInfo& c) {
            Element& e = elementThis(c);
            Ref<Node> t(new Text(&e.document(), c.arg(1).toString()));
            adjacent(e, c.arg(0).toString(), t.get());
            return Value::undefined();
        }, 2);
        auto matchesFn = [this, elementThis](CallInfo& c) {
            bool out = false;
            if (!elementMatches(elementThis(c), c.arg(0).toString(), out))
                throwDom("SyntaxError", "'" + c.arg(0).toString() + "' is not a valid selector.");
            return Value(out);
        };
        method(p, "matches", matchesFn, 1);
        method(p, "webkitMatchesSelector", matchesFn, 1);
        method(p, "closest", [this, elementThis](CallInfo& c) {
            Element* out = nullptr;
            if (!closest(elementThis(c), c.arg(0).toString(), out))
                throwDom("SyntaxError", "'" + c.arg(0).toString() + "' is not a valid selector.");
            return wrapOrNull(out);
        }, 1);
        // Geometry.
        auto boxOf = [this](Element& e) -> LayoutBox* {
            host.updateLayout();
            return e.box;
        };
        method(p, "getBoundingClientRect", [this, elementThis, svgBounds](CallInfo& c) {
            Element& e = elementThis(c);
            host.updateLayout();
            Rect r;
            float b[4];
            if (!elementRect(e, r, true))
                return svgBounds(e, false, b) ? rect(b[0] - host.scrollX(), b[1] - host.scrollY(), b[2], b[3]) : rect(0, 0, 0, 0);
            return rect(r.x - host.scrollX(), r.y - host.scrollY(), r.w, r.h);
        });
        method(p, "getClientRects", [this, elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            host.updateLayout();
            std::vector<Rect> rects;
            elementRects(e, rects, true);
            Value a = ctx.array();
            for (const Rect& r : rects)
                a.push(rect(r.x - host.scrollX(), r.y - host.scrollY(), r.w, r.h));
            return a;
        });
        auto isRoot = [](Element& e) { return &e == e.document().documentElement(); };
        auto isScrollingElement = [](Element& e) {
            return &e == e.document().documentElement() || (&e == e.document().body() && e.document().quirksMode);
        };
        accessor(p, "scrollTop",
                 [this, elementThis, isScrollingElement](CallInfo& c) {
                     Element& e = elementThis(c);
                     if (isScrollingElement(e))
                         return Value(double(host.scrollY()));
                     const ElementRare* r = e.rareIfExists();
                     return Value(double(r ? r->scrollTop : 0));
                 },
                 [this, elementThis, isScrollingElement, boxOf](CallInfo& c) {
                     Element& e = elementThis(c);
                     const double v = c.arg(0).toDouble();
                     if (isScrollingElement(e)) {
                         host.scrollTo(host.scrollX(), float(v));
                         return Value::undefined();
                     }
                     LayoutBox* b = boxOf(e);
                     if (!b || !b->scrolls())
                         return Value::undefined();
                     const float max = std::max(0.f, b->scrollHeight - b->portHeight());
                     e.rare().scrollTop = std::clamp(float(std::isnan(v) ? 0 : v), 0.f, max);
                     host.elementScrolled(e);
                     return Value::undefined();
                 });
        accessor(p, "scrollLeft",
                 [this, elementThis, isScrollingElement](CallInfo& c) {
                     Element& e = elementThis(c);
                     if (isScrollingElement(e))
                         return Value(double(host.scrollX()));
                     const ElementRare* r = e.rareIfExists();
                     return Value(double(r ? r->scrollLeft : 0));
                 },
                 [this, elementThis, isScrollingElement, boxOf](CallInfo& c) {
                     Element& e = elementThis(c);
                     const double v = c.arg(0).toDouble();
                     if (isScrollingElement(e)) {
                         host.scrollTo(float(v), host.scrollY());
                         return Value::undefined();
                     }
                     LayoutBox* b = boxOf(e);
                     if (!b || !b->scrolls())
                         return Value::undefined();
                     const float max = std::max(0.f, b->scrollWidth - b->portWidth());
                     e.rare().scrollLeft = std::clamp(float(std::isnan(v) ? 0 : v), 0.f, max);
                     host.elementScrolled(e);
                     return Value::undefined();
                 });
        auto scrollFn = [elementThis](CallInfo& c, bool by) {
            elementThis(c);
            double x = 0, y = 0;
            Value self = c.thisValue();
            if (c.arg(0).isObject()) {
                x = c.arg(0).has("left") ? c.arg(0).get("left").toDouble() : (by ? 0 : self.get("scrollLeft").toDouble());
                y = c.arg(0).has("top") ? c.arg(0).get("top").toDouble() : (by ? 0 : self.get("scrollTop").toDouble());
            } else {
                x = c.arg(0).toDouble();
                y = c.arg(1).toDouble();
            }
            if (by) {
                x += self.get("scrollLeft").toDouble();
                y += self.get("scrollTop").toDouble();
            }
            self.set("scrollLeft", Value(x));
            self.set("scrollTop", Value(y));
            return Value::undefined();
        };
        method(p, "scrollTo", [scrollFn](CallInfo& c) { return scrollFn(c, false); }, 0);
        method(p, "scroll", [scrollFn](CallInfo& c) { return scrollFn(c, false); }, 0);
        method(p, "scrollBy", [scrollFn](CallInfo& c) { return scrollFn(c, true); }, 0);
        method(p, "scrollIntoView", [this, elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            host.updateLayout();
            Rect r;
            if (!elementRect(e, r))
                return Value::undefined();
            bool alignTop = true;
            std::string block;
            if (c.arg(0).isObject() && c.arg(0).get("block").isString())
                block = c.arg(0).get("block").toString();
            else if (c.arg(0).isBool() && !c.arg(0).toBool())
                block = "end";
            // The scroll containers around the element first, from the nearest out; then the page.
            for (Element* a = e.parentElement(); a; a = a->parentElement()) {
                LayoutBox* box = a->box;
                Rect ar;
                if (!box || !box->scrolls() || !box->parent || !elementRect(*a, ar))
                    continue;
                const float view = box->portHeight();
                const float max = std::max(0.f, box->scrollHeight - view);
                if (max <= 0)
                    continue;
                const float top = r.y - (ar.y + box->border[0]);  // the element in the view of the container, now
                float delta = top;
                if (block == "end")
                    delta = top + r.h - view;
                else if (block == "center")
                    delta = top + r.h / 2 - view / 2;
                else if (block == "nearest")
                    delta = top < 0 ? top : (top + r.h > view ? top + r.h - view : 0);
                const float before = a->rare().scrollTop;
                const float after = std::clamp(before + delta, 0.f, max);
                if (after != before) {
                    a->rare().scrollTop = after;
                    host.elementScrolled(*a);
                    r.y -= after - before;
                }
            }
            if (c.arg(0).isBool())
                alignTop = c.arg(0).toBool();
            else if (!block.empty()) {
                if (block == "end")
                    alignTop = false;
                else if (block == "center") {
                    host.scrollTo(host.scrollX(), r.y + r.h / 2 - host.viewportHeight() / 2);
                    return Value::undefined();
                } else if (block == "nearest") {
                    if (r.y >= host.scrollY() && r.y + r.h <= host.scrollY() + host.viewportHeight())
                        return Value::undefined();
                    alignTop = r.y < host.scrollY();
                }
            }
            host.scrollTo(host.scrollX(), alignTop ? r.y : r.y + r.h - host.viewportHeight());
            return Value::undefined();
        }, 0);
        method(p, "scrollIntoViewIfNeeded", [](CallInfo& c) {
            return c.thisValue().get("scrollIntoView").callWithThis(c.thisValue(), {Value(false)});
        }, 0);
        auto inner = [](LayoutBox* b, int axis) -> float {
            if (!b)
                return 0;
            return axis == 0 ? b->portWidth() : b->portHeight();
        };
        accessor(p, "clientWidth", [this, elementThis, boxOf, isRoot, inner](CallInfo& c) {
            Element& e = elementThis(c);
            if (isRoot(e)) {
                host.updateLayout();  // (the layout finds the scroll bars)
                return Value(double(host.portWidth()));
            }
            LayoutBox* b = boxOf(e);
            return Value(b && b->kind != BoxKind::Inline ? std::floor(double(inner(b, 0))) : 0.0);
        });
        accessor(p, "clientHeight", [this, elementThis, boxOf, isRoot, inner](CallInfo& c) {
            Element& e = elementThis(c);
            if (isRoot(e)) {
                host.updateLayout();
                return Value(double(host.portHeight()));
            }
            LayoutBox* b = boxOf(e);
            return Value(b && b->kind != BoxKind::Inline ? std::floor(double(inner(b, 1))) : 0.0);
        });
        accessor(p, "clientTop", [elementThis, boxOf](CallInfo& c) {
            LayoutBox* b = boxOf(elementThis(c));
            return Value(b ? double(b->border[0]) : 0.0);
        });
        accessor(p, "clientLeft", [elementThis, boxOf](CallInfo& c) {
            LayoutBox* b = boxOf(elementThis(c));
            return Value(b ? double(b->border[3]) : 0.0);
        });
        accessor(p, "scrollWidth", [this, elementThis, boxOf, isRoot, inner](CallInfo& c) {
            Element& e = elementThis(c);
            LayoutBox* b = boxOf(e);
            if (isRoot(e)) {
                host.updateLayout();
                return Value(double(host.documentWidth()));
            }
            return Value(b ? std::round(double(std::max(inner(b, 0), b->scrollWidth))) : 0.0);
        });
        accessor(p, "scrollHeight", [this, elementThis, boxOf, isRoot, inner](CallInfo& c) {
            Element& e = elementThis(c);
            LayoutBox* b = boxOf(e);
            if (isRoot(e)) {
                host.updateLayout();
                return Value(double(host.documentHeight()));
            }
            return Value(b ? std::round(double(std::max(inner(b, 1), b->scrollHeight))) : 0.0);
        });
        method(p, "attachShadow", [this, elementThis](CallInfo& c) -> Value {
            const Value init = c.arg(0);
            DocumentFragment* shadow = elementThis(c).attachShadow(!init.isObject() || init.get("mode").toString() != "closed");
            if (!shadow)
                throwDom("NotSupportedError", "The element has a shadow root already.");
            return wrap(shadow);
        }, 1);
        accessor(p, "shadowRoot", [this, elementThis](CallInfo& c) {
            DocumentFragment* shadow = elementThis(c).shadowRoot();
            return shadow && shadow->isOpen() ? wrap(shadow) : Value::null();
        });
        accessor(p, "assignedSlot", [this, nodeThis](CallInfo& c) { return wrap(assignedSlot(nodeThis(c))); });
        method(p, "animate", [this](CallInfo&) {
            Value a = ctx.object();
            a.set("finished", ctx.resolvedPromise(Value::undefined()));
            a.set("cancel", ctx.function("cancel", [](CallInfo&) -> Value { return Value::undefined(); }));
            a.set("play", ctx.function("play", [](CallInfo&) -> Value { return Value::undefined(); }));
            a.set("pause", ctx.function("pause", [](CallInfo&) -> Value { return Value::undefined(); }));
            a.set("finish", ctx.function("finish", [](CallInfo&) -> Value { return Value::undefined(); }));
            return a;
        }, 2);
        method(p, "getAnimations", [this](CallInfo&) { return ctx.array(); });
        // The Fullscreen API (with the names of WebKit).
        for (const char* name : {"requestFullscreen", "webkitRequestFullscreen", "webkitRequestFullScreen"})
            method(p, name, [this, elementThis](CallInfo& c) {
                if (!host.requestFullscreen(elementThis(c)))
                    return ctx.rejectedPromise(str("Fullscreen is not allowed"));
                return ctx.resolvedPromise(Value::undefined());
            });
        // The mouse is the one pointer; the capture ends when its button is released.
        method(p, "setPointerCapture", [this, elementThis](CallInfo& c) {
            host.setPointerCapture(&elementThis(c));
            return Value::undefined();
        }, 1);
        method(p, "releasePointerCapture", [this, elementThis](CallInfo& c) {
            if (host.pointerCapture() == &elementThis(c))
                host.setPointerCapture(nullptr);
            return Value::undefined();
        }, 1);
        method(p, "hasPointerCapture", [this, elementThis](CallInfo& c) { return Value(host.pointerCapture() == &elementThis(c)); }, 1);
        // classList.
        auto tokenList = [this](Element& e, Atom attribute) {
            auto* ref = new TokenListRef{Ref<Node>(&e), attribute};
            Value v = ctx.native(&kTokenListKey, ref, finalizeTokenList, ref);
            v.setPrototype(tokenListProto);
            return v;
        };
        accessor(p, "classList", [elementThis, tokenList](CallInfo& c) {
            Value self = c.thisValue();
            Value cached = self.get("__classList");
            if (cached.isObject())
                return cached;
            Value v = tokenList(elementThis(c), names::class_);
            self.defineProperty("__classList", v, script::PropertyFlags::None);
            return v;
        }, [elementThis](CallInfo& c) {
            elementThis(c).setAttribute(names::class_, c.arg(0).toString());
            return Value::undefined();
        });
        // (Setting a token list sets its attribute.)
        accessor(p, "relList", [elementThis, tokenList, &atoms](CallInfo& c) {
            return tokenList(elementThis(c), atoms.intern("rel"));
        }, [elementThis, &atoms](CallInfo& c) {
            elementThis(c).setAttribute(atoms.intern("rel"), c.arg(0).toString());
            return Value::undefined();
        });
        accessor(p, "part", [elementThis, tokenList, &atoms](CallInfo& c) {
            return tokenList(elementThis(c), atoms.intern("part"));
        }, [elementThis, &atoms](CallInfo& c) {
            elementThis(c).setAttribute(atoms.intern("part"), c.arg(0).toString());
            return Value::undefined();
        });
        (void)attrName;
    }

    // ------------------------------------------------------------------------------------ DOMTokenList ---
    {
        makeClass("DOMTokenList", tokenListProto, Value());
        Value& p = tokenListProto;
        auto ref = [this](CallInfo& c) -> TokenListRef& {
            auto* r = static_cast<TokenListRef*>(c.thisValue().nativeHandle(&kTokenListKey));
            if (!r)
                throwType("Illegal invocation");
            return *r;
        };
        auto tokens = [](TokenListRef& r) {
            std::vector<std::string> out;
            forEachToken(static_cast<Element*>(r.element.get())->attribute(r.attribute), [&](std::string_view t) {
                if (std::find(out.begin(), out.end(), t) == out.end())
                    out.emplace_back(t);
            });
            return out;
        };
        auto store = [](TokenListRef& r, const std::vector<std::string>& list) {
            std::string v;
            for (const std::string& t : list) {
                if (!v.empty())
                    v += ' ';
                v += t;
            }
            static_cast<Element*>(r.element.get())->setAttribute(r.attribute, v);
        };
        auto check = [this](const std::string& t) {
            if (t.empty())
                throwDom("SyntaxError", "The token must not be empty.");
            if (t.find_first_of(" \t\n\f\r") != std::string::npos)
                throwDom("InvalidCharacterError", "The token must not contain spaces.");
        };
        accessor(p, "length", [ref, tokens](CallInfo& c) { return Value(std::uint32_t(tokens(ref(c)).size())); });
        accessor(p, "value", [this, ref](CallInfo& c) {
            TokenListRef& r = ref(c);
            return str(static_cast<Element*>(r.element.get())->attribute(r.attribute));
        }, [ref](CallInfo& c) {
            TokenListRef& r = ref(c);
            static_cast<Element*>(r.element.get())->setAttribute(r.attribute, c.arg(0).toString());
            return Value::undefined();
        });
        method(p, "toString", [this, ref](CallInfo& c) {
            TokenListRef& r = ref(c);
            return str(static_cast<Element*>(r.element.get())->attribute(r.attribute));
        });
        method(p, "item", [this, ref, tokens](CallInfo& c) {
            auto list = tokens(ref(c));
            const int i = c.arg(0).toInt();
            return i >= 0 && std::size_t(i) < list.size() ? str(list[std::size_t(i)]) : Value::null();
        }, 1);
        method(p, "contains", [ref, tokens](CallInfo& c) {
            auto list = tokens(ref(c));
            return Value(std::find(list.begin(), list.end(), c.arg(0).toString()) != list.end());
        }, 1);
        method(p, "add", [ref, tokens, store, check](CallInfo& c) {
            TokenListRef& r = ref(c);
            auto list = tokens(r);
            for (std::size_t i = 0; i < c.size(); ++i) {
                const std::string t = c.arg(i).toString();
                check(t);
                if (std::find(list.begin(), list.end(), t) == list.end())
                    list.push_back(t);
            }
            store(r, list);
            return Value::undefined();
        }, 1);
        method(p, "remove", [ref, tokens, store, check](CallInfo& c) {
            TokenListRef& r = ref(c);
            auto list = tokens(r);
            for (std::size_t i = 0; i < c.size(); ++i) {
                const std::string t = c.arg(i).toString();
                check(t);
                list.erase(std::remove(list.begin(), list.end(), t), list.end());
            }
            if (static_cast<Element*>(r.element.get())->hasAttribute(r.attribute))
                store(r, list);
            return Value::undefined();
        }, 1);
        method(p, "toggle", [ref, tokens, store, check](CallInfo& c) {
            TokenListRef& r = ref(c);
            auto list = tokens(r);
            const std::string t = c.arg(0).toString();
            check(t);
            auto it = std::find(list.begin(), list.end(), t);
            const bool has = it != list.end();
            const bool want = c.size() > 1 && !c.arg(1).isUndefined() ? c.arg(1).toBool() : !has;
            if (has && !want)
                list.erase(it);
            else if (!has && want)
                list.push_back(t);
            if (has != want)
                store(r, list);
            return Value(want);
        }, 1);
        method(p, "replace", [ref, tokens, store, check](CallInfo& c) {
            TokenListRef& r = ref(c);
            auto list = tokens(r);
            const std::string a = c.arg(0).toString(), b = c.arg(1).toString();
            check(a);
            check(b);
            auto it = std::find(list.begin(), list.end(), a);
            if (it == list.end())
                return Value(false);
            if (std::find(list.begin(), list.end(), b) != list.end())
                list.erase(it);
            else
                *it = b;
            store(r, list);
            return Value(true);
        }, 2);
        method(p, "supports", [](CallInfo&) { return Value(true); }, 1);
        method(p, "forEach", [this, ref, tokens](CallInfo& c) {
            auto list = tokens(ref(c));
            Value fn = c.arg(0);
            for (std::size_t i = 0; i < list.size(); ++i)
                fn.callWithThis(c.arg(1), {str(list[i]), Value(std::uint32_t(i)), c.thisValue()});
            return Value::undefined();
        }, 1);
        method(p, "__tokens", [this, ref, tokens](CallInfo& c) {
            Value a = ctx.array();
            for (const std::string& t : tokens(ref(c)))
                a.push(str(t));
            return a;
        });
    }

    // ----------------------------------------------------------------------------- CSSStyleDeclaration ---
    {
        makeClass("CSSStyleDeclaration", styleProto, Value());
        Value& p = styleProto;
        auto refOf = [this](const Value& v) -> StyleRef& {
            auto* r = static_cast<StyleRef*>(v.nativeHandle(&kStyleKey));
            if (!r)
                throwType("Illegal invocation");
            return *r;
        };
        auto ref = [refOf](CallInfo& c) -> StyleRef& { return refOf(c.thisValue()); };
        auto computedStyleOf = [this](StyleRef& r) -> const ComputedStyle* {
            host.updateStyle();
            Element* e = static_cast<Element*>(r.element.get());
            host.resolveHiddenStyle(*e);
            if (r.pseudo == "::before" || r.pseudo == ":before")
                return e->beforeStyle;
            if (r.pseudo == "::after" || r.pseudo == ":after")
                return e->afterStyle;
            return e->style;
        };
        auto read = [this, computedStyleOf](StyleRef& r, const std::string& name) -> std::string {
            Element* e = static_cast<Element*>(r.element.get());
            if (r.computed) {
                const ComputedStyle* s = computedStyleOf(r);
                if (!s) {
                    // An element without a style (display: none ancestors), a ::before or ::after with no content: the
                    // values of a fresh style.
                    return name == "content" && !r.pseudo.empty() && e->style ? "none" : std::string();
                }
                if (name.size() > 2 && name[0] == '-' && name[1] == '-') {
                    if (const CustomProperty* p = findCustomProperty(s->vars, std::string_view(name))) {
                        std::string out;
                        css::serializeTokens(p->tokens, p->count, out);
                        return std::string(trimSpace(out));
                    }
                    return std::string();
                }
                if (name == "transform" && s->transform && r.pseudo.empty()) {
                    // Percentages of the box.
                    host.updateLayout();
                    s = computedStyleOf(r);
                    if (s && s->transform && e->box)
                        return transformText(*s->transform, e->box->w, e->box->h);
                }
                if (name == "transform-origin" && s && r.pseudo.empty()) {
                    host.updateLayout();
                    s = computedStyleOf(r);
                    if (s && e->box)
                        return transformOriginText(*s, e->box->w, e->box->h);
                }
                if (s && r.pseudo.empty()) {
                    // The resolved value of these properties is the used value, for an element that has a box.
                    enum { None, Width, Height, Margin, Padding, Columns, Rows } what = None;
                    int side = -1;
                    if (name == "width" || name == "inline-size")
                        what = Width;
                    else if (name == "height" || name == "block-size")
                        what = Height;
                    else if (name == "grid-template-columns")
                        what = Columns;
                    else if (name == "grid-template-rows")
                        what = Rows;
                    else if (name.rfind("margin-", 0) == 0 || name.rfind("padding-", 0) == 0) {
                        const std::string_view tail = std::string_view(name).substr(name.find('-') + 1);
                        side = tail == "top" ? 0 : tail == "right" ? 1 : tail == "bottom" ? 2 : tail == "left" ? 3 : -1;
                        if (side >= 0)
                            what = name[0] == 'm' ? Margin : Padding;
                    }
                    if (what != None) {
                        host.updateLayout();
                        s = computedStyleOf(r);
                        const LayoutBox* b = e->box;
                        if (s && b && b->kind != BoxKind::Inline) {
                            const bool borderBox = s->boxSizing == BoxSizing::BorderBox;
                            switch (what) {
                                case Width: return pxText(borderBox ? b->w : b->contentWidth());
                                case Height: return pxText(borderBox ? b->h : b->contentHeight());
                                case Margin: return pxText(b->margin[side]);
                                case Padding: return pxText(b->padding[side]);
                                case Columns:
                                case Rows: {
                                    const float* tracks = what == Columns ? b->gridTracks : b->gridTracks + b->gridColumnCount;
                                    const std::size_t count = what == Columns ? b->gridColumnCount : b->gridRowCount;
                                    if (b->kind != BoxKind::Grid || !b->gridTracks || !count)
                                        break;
                                    std::string list;
                                    for (std::size_t i = 0; i < count; ++i)
                                        list += (i ? " " : "") + pxText(tracks[i]);
                                    return list;
                                }
                                case None: break;
                            }
                        }
                    }
                }
                if (s && r.pseudo.empty() && (name == "min-width" || name == "min-height")) {
                    // "auto" stays for a flex or grid item only; for other boxes it is 0px.
                    const Element* parent = e->parentElement();
                    const Display d = parent && parent->style ? parent->style->display : Display::Block;
                    const bool item = d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid;
                    const std::string value = computedValue(*s, name);
                    return value == "auto" && !item ? std::string("0px") : value;
                }
                return s ? computedValue(*s, name) : std::string();
            }
            const css::DeclarationBlock* block = e->inlineStyle();
            return block ? css::blockPropertyValue(*block, name) : std::string();
        };
        auto write = [this](StyleRef& r, const std::string& name, const Value& v, bool important) {
            if (r.computed)
                throwDom("NoModificationAllowedError", "The computed style cannot be changed.");
            Element* e = static_cast<Element*>(r.element.get());
            std::string value = v.isNull() ? std::string() : v.toString();
            // (A custom property takes any value: its number is its text.)
            if (v.isNumber() && name.compare(0, 2, "--") != 0 && name.find("opacity") == std::string::npos && name != "z-index" && name != "flex-grow" &&
                name != "flex-shrink" && name != "order" && name != "line-height" && name != "font-weight" && value != "0")
                return;  // a number without a unit is no length
            if (trimSpace(value).empty())
                css::removeInlineProperty(*e, name);
            else
                css::setInlineProperty(*e, name, value, important);
        };
        method(p, "getPropertyValue", [this, ref, read](CallInfo& c) { return str(read(ref(c), asciiLower(c.arg(0).toString()))); }, 1);
        method(p, "getPropertyPriority", [this, ref](CallInfo& c) {
            StyleRef& r = ref(c);
            const css::DeclarationBlock* block = static_cast<Element*>(r.element.get())->inlineStyle();
            return str(!r.computed && block && css::blockPropertyImportant(*block, asciiLower(c.arg(0).toString())) ? "important" : "");
        }, 1);
        method(p, "setProperty", [ref, write](CallInfo& c) {
            std::string name = c.arg(0).toString();
            if (name.size() < 2 || name[0] != '-' || name[1] != '-')
                name = asciiLower(name);
            const bool important = equalsIgnoringCase(c.arg(2).isString() ? c.arg(2).toString() : "", "important");
            write(ref(c), name, c.arg(1), important);
            return Value::undefined();
        }, 2);
        method(p, "removeProperty", [this, ref, read](CallInfo& c) {
            StyleRef& r = ref(c);
            if (r.computed)
                throwDom("NoModificationAllowedError", "The computed style cannot be changed.");
            std::string name = c.arg(0).toString();
            const std::string old = read(r, name);
            css::removeInlineProperty(*static_cast<Element*>(r.element.get()), name);
            return str(old);
        }, 1);
        accessor(p, "cssText", [this, ref](CallInfo& c) {
            StyleRef& r = ref(c);
            const css::DeclarationBlock* block = static_cast<Element*>(r.element.get())->inlineStyle();
            return str(!r.computed && block ? css::serializeDeclarationBlock(*block) : std::string());
        }, [this, ref](CallInfo& c) {
            StyleRef& r = ref(c);
            if (r.computed)
                throwDom("NoModificationAllowedError", "The computed style cannot be changed.");
            Element* e = static_cast<Element*>(r.element.get());
            StyleObjectWrite allow(e->document());
            e->setAttribute(names::style, c.arg(0).toString());
            return Value::undefined();
        });
        auto declaredNames = [](StyleRef& r) {
            std::vector<std::string> out;
            const css::DeclarationBlock* block = static_cast<Element*>(r.element.get())->inlineStyle();
            if (r.computed) {
                for (int i = 0; i < int(css::PropertyId::LonghandCount); ++i)
                    out.emplace_back(css::propertyName(css::PropertyId(i)));
                return out;
            }
            if (block)
                for (const css::Declaration& d : block->decls)
                    out.emplace_back(d.id == css::PropertyId::Custom ? d.custom.view() : css::propertyName(d.id));
            return out;
        };
        accessor(p, "length", [ref, declaredNames](CallInfo& c) { return Value(std::uint32_t(declaredNames(ref(c)).size())); });
        method(p, "item", [this, ref, declaredNames](CallInfo& c) {
            auto list = declaredNames(ref(c));
            const int i = c.arg(0).toInt();
            return str(i >= 0 && std::size_t(i) < list.size() ? list[std::size_t(i)] : std::string());
        }, 1);
        accessor(p, "parentRule", [](CallInfo&) { return Value::null(); });
        // A property of each name: camelCase, dashed and the -webkit- forms (webkitTransform and WebkitTransform). The
        // prelude makes their accessors, over __styleRead(declaration, name) and __styleWrite(declaration, name, value),
        // from __styleNames: [dashed name, its other names...] for each property. (A native function of each would cost
        // a context ten times as much.)
        Value names = ctx.array();
        std::unordered_set<std::string> named;
        auto define = [&](const std::string& dashed) {
            const std::string camel = dashedToCamel(dashed);
            std::vector<Value> entry{str(dashed)};
            named.insert(camel);
            if (camel != dashed)
                entry.push_back(str(camel));
            if (dashed.rfind("-webkit-", 0) == 0)
                entry.push_back(str("W" + camel.substr(1)));
            if (dashed == "float")
                entry.push_back(str("cssFloat"));  // (the name jQuery sets)
            names.push(ctx.array(entry));
        };
        for (int i = 0; i < int(css::PropertyId::LonghandCount); ++i)
            define(std::string(css::propertyName(css::PropertyId(i))));
        for (int i = int(css::PropertyId::LonghandCount) + 1; i < int(css::PropertyId::Custom); ++i)
            define(std::string(css::propertyName(css::PropertyId(i))));
        for (const char* alias : {"-webkit-transform", "-webkit-transition", "-webkit-box-shadow", "-webkit-user-select",
                                  "-webkit-appearance", "-webkit-flex", "-webkit-box-sizing", "-webkit-animation",
                                  "-webkit-mask", "-webkit-text-size-adjust", "-webkit-tap-highlight-color",
                                  "-webkit-line-clamp", "-webkit-box-orient", "-webkit-overflow-scrolling",
                                  "-webkit-font-smoothing", "transition", "animation", "will-change", "touch-action",
                                  "user-select", "appearance", "filter", "backdrop-filter", "clip-path", "mask",
                                  "scroll-behavior", "overscroll-behavior", "resize", "caret-color", "accent-color",
                                  "transition-property", "transition-duration", "transition-timing-function",
                                  "transition-delay", "animation-name", "animation-duration", "animation-timing-function",
                                  "animation-delay", "animation-iteration-count", "animation-direction",
                                  "animation-fill-mode", "animation-play-state", "backface-visibility", "perspective",
                                  "perspective-origin", "transform-style", "transform-origin",
                                  "-webkit-transition-property", "-webkit-transition-duration",
                                  "-webkit-transition-timing-function", "-webkit-transition-delay",
                                  "-webkit-backface-visibility", "-webkit-perspective", "-webkit-transform-style",
                                  "-webkit-transform-origin"}) {
            if (!named.count(dashedToCamel(alias)))
                define(alias);
        }
        for (std::string_view name : computedOnlyNames())
            if (!named.count(dashedToCamel(std::string(name))))
                define(std::string(name));
        global.defineProperty("__styleNames", names, script::PropertyFlags::Hidden);
        method(global, "__styleRead", [this, refOf, read](CallInfo& c) { return str(read(refOf(c.arg(0)), c.arg(1).toString())); }, 2);
        method(global, "__styleWrite", [refOf, write](CallInfo& c) {
            write(refOf(c.arg(0)), c.arg(1).toString(), c.arg(2), false);
            return Value::undefined();
        }, 3);
        auto styleOf = [this](Element& e, bool computed, std::string pseudo) {
            auto* r = new StyleRef{Ref<Node>(&e), computed, std::move(pseudo)};
            Value v = ctx.native(&kStyleKey, r, finalizeStyle, r);
            v.setPrototype(styleProto);
            return v;
        };
        accessor(elementProto, "style", [elementThis, styleOf](CallInfo& c) {
            Value self = c.thisValue();
            Value cached = self.get("__style");
            if (cached.isObject())
                return cached;
            Value v = styleOf(elementThis(c), false, "");
            self.defineProperty("__style", v, script::PropertyFlags::None);
            return v;
        }, [elementThis](CallInfo& c) {
            StyleObjectWrite allow(elementThis(c).document());
            elementThis(c).setAttribute(names::style, c.arg(0).toString());
            return Value::undefined();
        });
        method(global, "getComputedStyle", [this, styleOf](CallInfo& c) {
            Element* e = elementOf(c.arg(0));
            if (!e)
                throwType("getComputedStyle: the argument is not an Element");
            return styleOf(*e, true, c.arg(1).isString() ? c.arg(1).toString() : std::string());
        }, 1);
    }

    // ------------------------------------------------------------------------------------------- DOMRect ---
    {
        Value ctor = makeClass("DOMRect", rectProto, Value(), [this](CallInfo& c) -> Value {
            // (An argument that is not given is 0.)
            auto number = [&](std::size_t i) { return c.arg(i).isUndefined() ? 0.f : float(c.arg(i).toDouble()); };
            return rect(number(0), number(1), number(2), number(3));
        });
        method(rectProto, "toJSON", [this](CallInfo& c) {
            Value o = ctx.object();
            for (const char* k : {"x", "y", "width", "height", "top", "right", "bottom", "left"})
                o.set(k, c.thisValue().get(k));
            return o;
        });
        global.defineProperty("DOMRectReadOnly", ctor, script::PropertyFlags::Hidden);
    }

    // ------------------------------------------------------------------------------- NodeList, HTMLCollection ---
    {
        Value arrayProto = global.get("Array").get("prototype");
        spliceFn = arrayProto.get("splice");
        makeClass("NodeList", nodeListProto, arrayProto);
        makeClass("HTMLCollection", collectionProto, arrayProto);
        makeClass("StyleSheetList", styleSheetListProto, arrayProto);
        makeClass("FileList", fileListProto, arrayProto);
        auto item = [](CallInfo& c) {
            Value v = c.thisValue().get(std::uint32_t(std::max(0, c.arg(0).toInt())));
            return v.isObject() && c.arg(0).toDouble() >= 0 ? v : Value::null();
        };
        method(nodeListProto, "item", item, 1);
        method(collectionProto, "item", item, 1);
        method(styleSheetListProto, "item", item, 1);
        method(fileListProto, "item", item, 1);
        // (each collection has a length of its own: this one answers a call of the getter on a collection)
        accessor(collectionProto, "length", [](CallInfo& c) { return Value(double(c.thisValue().length())); });
        method(collectionProto, "namedItem", [this](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            const std::uint32_t n = c.thisValue().length();
            for (std::uint32_t i = 0; i < n; ++i) {
                Element* e = elementOf(c.thisValue().get(i));
                if (e && (e->id().view() == name || e->attribute(names::name) == name))
                    return c.thisValue().get(i);
            }
            return Value::null();
        }, 1);
    }

    // ------------------------------------------------------------------------------------- HTMLElement ---
    makeClass("HTMLElement", htmlElementProto, elementProto, [this](CallInfo& c) -> Value {
        // A custom element: on upgrade, the element that is being upgraded; on `new`, a new one of its name (also in the
        // constructor of another element).
        Value proto = c.thisValue().isObject() ? c.thisValue().prototype() : Value();
        const auto of = std::find_if(definitions.begin(), definitions.end(), [&](const auto& d) { return d.prototype.sameReference(proto); });
        if (upgrading && (of == definitions.end() || &*of == upgradingAs))
            return wrap(std::exchange(upgrading, nullptr));
        if (of != definitions.end()) {
            Element* e = host.document().createElement(of->name);
            Value w = wrap(e);
            w.setPrototype(proto);
            e->setCustomState(CustomState::Custom);
            return w;
        }
        throwType("Illegal constructor");
    });
    makeClass("SVGElement", svgElementProto, elementProto);
    // SVG elements: an interface for each kind (their members are SVGElement's).
    {
        Value graphics, geometry, gradient, textContent, textPositioning;
        makeClass("SVGGraphicsElement", graphics, svgElementProto);
        method(graphics, "getBBox", [this, elementThis, svgBounds](CallInfo& c) {
            host.updateLayout();
            float b[4];
            return svgBounds(elementThis(c), true, b) ? rect(b[0], b[1], b[2], b[3]) : rect(0, 0, 0, 0);
        });
        makeClass("SVGGeometryElement", geometry, graphics);
        makeClass("SVGGradientElement", gradient, svgElementProto);
        makeClass("SVGTextContentElement", textContent, graphics);
        makeClass("SVGTextPositioningElement", textPositioning, textContent);
        const struct
        {
            const char* name;
            const char* tag;
            const Value* parent;
        } kinds[] = {
            {"SVGSVGElement", "svg", &graphics}, {"SVGGElement", "g", &graphics}, {"SVGDefsElement", "defs", &graphics},
            {"SVGUseElement", "use", &graphics}, {"SVGImageElement", "image", &graphics},
            {"SVGSwitchElement", "switch", &graphics}, {"SVGForeignObjectElement", "foreignObject", &graphics},
            {"SVGAElement", "a", &graphics}, {"SVGPathElement", "path", &geometry}, {"SVGRectElement", "rect", &geometry},
            {"SVGCircleElement", "circle", &geometry}, {"SVGEllipseElement", "ellipse", &geometry},
            {"SVGLineElement", "line", &geometry}, {"SVGPolylineElement", "polyline", &geometry},
            {"SVGPolygonElement", "polygon", &geometry}, {"SVGTextElement", "text", &textPositioning},
            {"SVGTSpanElement", "tspan", &textPositioning}, {"SVGTextPathElement", "textPath", &textContent},
            {"SVGLinearGradientElement", "linearGradient", &gradient},
            {"SVGRadialGradientElement", "radialGradient", &gradient}, {"SVGStopElement", "stop", &svgElementProto},
            {"SVGSymbolElement", "symbol", &svgElementProto}, {"SVGClipPathElement", "clipPath", &svgElementProto},
            {"SVGMaskElement", "mask", &svgElementProto}, {"SVGPatternElement", "pattern", &svgElementProto},
            {"SVGMarkerElement", "marker", &svgElementProto}, {"SVGFilterElement", "filter", &svgElementProto},
            {"SVGTitleElement", "title", &svgElementProto}, {"SVGDescElement", "desc", &svgElementProto},
            {"SVGStyleElement", "style", &svgElementProto}, {"SVGScriptElement", "script", &svgElementProto},
        };
        for (const auto& k : kinds) {
            Value proto;
            makeClass(k.name, proto, *k.parent);
            svgElementProtos[atoms.intern(k.tag).data()] = proto;
        }
    }
    {
        Value& p = htmlElementProto;
        auto reflectString = [&](Value& pr, const char* prop, const char* attr) {
            const Atom a = atoms.intern(attr);
            accessor(pr, prop, [this, elementThis, a](CallInfo& c) { return str(elementThis(c).attribute(a)); },
                     [elementThis, a](CallInfo& c) {
                         elementThis(c).setAttribute(a, c.arg(0).toString());
                         return Value::undefined();
                     });
        };
        auto reflectBool = [&](Value& pr, const char* prop, const char* attr) {
            const Atom a = atoms.intern(attr);
            accessor(pr, prop, [elementThis, a](CallInfo& c) { return Value(elementThis(c).hasAttribute(a)); },
                     [elementThis, a](CallInfo& c) {
                         if (c.arg(0).toBool())
                             elementThis(c).setAttribute(a, "");
                         else
                             elementThis(c).removeAttribute(a);
                         return Value::undefined();
                     });
        };
        auto reflectLong = [&](Value& pr, const char* prop, const char* attr, long fallback) {
            const Atom a = atoms.intern(attr);
            accessor(pr, prop, [elementThis, a, fallback](CallInfo& c) {
                long v = fallback;
                if (!parseHtmlInteger(elementThis(c).attribute(a), v))
                    v = fallback;
                return Value(double(v));
            }, [elementThis, a](CallInfo& c) {
                elementThis(c).setAttribute(a, std::to_string(c.arg(0).toInt()));
                return Value::undefined();
            });
        };
        auto reflectUrl = [&](Value& pr, const char* prop, const char* attr) {
            const Atom a = atoms.intern(attr);
            accessor(pr, prop, [this, elementThis, a](CallInfo& c) {
                Element& e = elementThis(c);
                if (!e.hasAttribute(a))
                    return str("");
                Url u = e.document().completeUrl(e.attribute(a));
                return str(u.valid ? u.href() : std::string(e.attribute(a)));
            }, [elementThis, a](CallInfo& c) {
                elementThis(c).setAttribute(a, c.arg(0).toString());
                return Value::undefined();
            });
        };
        reflectString(p, "title", "title");
        reflectString(p, "lang", "lang");
        reflectString(p, "dir", "dir");
        reflectString(p, "accessKey", "accesskey");
        reflectString(p, "autocapitalize", "autocapitalize");
        reflectString(p, "enterKeyHint", "enterkeyhint");
        reflectString(p, "inputMode", "inputmode");
        reflectString(p, "nonce", "nonce");
        reflectBool(p, "hidden", "hidden");
        reflectBool(p, "inert", "inert");
        reflectBool(p, "autofocus", "autofocus");
        accessor(p, "draggable", [elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            const std::string_view v = e.attribute(e.document().atoms().intern("draggable"));
            return Value(v == "true" || (v != "false" && (e.hasTag(names::img) || (e.hasTag(names::a) && e.hasAttribute(names::href)))));
        });
        accessor(p, "contentEditable", [this, elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            const Atom a = e.document().atoms().intern("contenteditable");
            return str(!e.hasAttribute(a) ? "inherit" : e.attribute(a).empty() ? "true" : std::string(e.attribute(a)));
        }, [elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            e.setAttribute(e.document().atoms().intern("contenteditable"), c.arg(0).toString());
            return Value::undefined();
        });
        accessor(p, "isContentEditable", [elementThis](CallInfo& c) {
            for (Element* e = &elementThis(c); e; e = e->parentElement()) {
                const Atom a = e->document().atoms().intern("contenteditable");
                if (e->hasAttribute(a))
                    return Value(e->attribute(a) != "false");
            }
            return Value(false);
        });
        accessor(p, "tabIndex", [elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            long v = 0;
            if (parseHtmlInteger(e.attribute(e.document().atoms().intern("tabindex")), v))
                return Value(double(v));
            const bool focusable = isFormControl(e) || (e.hasTag(names::a) && e.hasAttribute(names::href));
            return Value(focusable ? 0 : -1);
        }, [elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            e.setAttribute(e.document().atoms().intern("tabindex"), std::to_string(c.arg(0).toInt()));
            return Value::undefined();
        });
        // innerText: the text as shown, with block breaks.
        auto innerText = [this](Element& root) {
            host.updateStyle();
            std::string out;
            bool needBreak = false;
            auto breakLine = [&]() {
                if (!out.empty())
                    needBreak = true;
            };
            for (Node* n = root.firstChild() ? root.traverseNext(&root) : nullptr; n;) {
                if (Element* e = toElement(n)) {
                    const ComputedStyle* s = e->style;
                    if (!s || s->display == Display::None || e->hasTag(names::script) || e->hasTag(names::style) ||
                        e->hasTag(names::template_)) {
                        n = n->traverseNextSkippingChildren(&root);
                        continue;
                    }
                    if (e->hasTag(names::br)) {
                        out += '\n';
                        needBreak = false;
                    } else if (s->display != Display::Inline && s->display != Display::InlineBlock) {
                        breakLine();
                    }
                } else if (n->isText()) {
                    const Element* parent = n->parentElement();
                    const ComputedStyle* s = parent ? parent->style : nullptr;
                    std::string_view d = static_cast<CharacterData*>(n)->data();
                    // (Text that is not visible is not part of the text as shown.)
                    if (s && s->visibility != Visibility::Visible)
                        d = std::string_view();
                    if (needBreak) {
                        while (!out.empty() && out.back() == ' ')
                            out.pop_back();
                        out += '\n';
                        needBreak = false;
                    }
                    if (s && s->preservesSpaces()) {
                        out += d;
                    } else {
                        for (char ch : d) {
                            const bool space = isAsciiSpace(ch);
                            if (space) {
                                if (!out.empty() && out.back() != ' ' && out.back() != '\n')
                                    out += ' ';
                            } else {
                                out += ch;
                            }
                        }
                    }
                }
                Node* next = n->traverseNext(&root);
                // Leaving a block: a break before what follows.
                if (n->isElement() || n->isText()) {
                    for (Node* up = n; up && up != &root && (!next || !up->contains(next)); up = up->parent())
                        if (const Element* e = toElement(up); e && e->style && e->style->display != Display::Inline)
                            breakLine();
                }
                n = next;
            }
            while (!out.empty() && (out.back() == ' ' || out.back() == '\n'))
                out.pop_back();
            std::size_t start = out.find_first_not_of(" \n");
            return start == std::string::npos ? std::string() : out.substr(start);
        };
        auto setText = [](CallInfo& c, Element& e) {
            const std::string text = c.arg(0).isNull() ? std::string() : c.arg(0).toString();
            e.removeAllChildren();
            std::size_t at = 0;
            while (at <= text.size()) {
                const std::size_t nl = text.find('\n', at);
                const std::string part = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
                if (!part.empty())
                    e.appendChild(new Text(&e.document(), part));
                if (nl == std::string::npos)
                    break;
                e.appendChild(e.document().createElement("br"));
                at = nl + 1;
            }
        };
        accessor(p, "innerText", [this, elementThis, innerText](CallInfo& c) { return str(innerText(elementThis(c))); },
                 [elementThis, setText](CallInfo& c) {
                     setText(c, elementThis(c));
                     return Value::undefined();
                 });
        accessor(p, "outerText", [this, elementThis, innerText](CallInfo& c) { return str(innerText(elementThis(c))); });
        // Offsets: against the offset parent (the nearest positioned ancestor, a table cell, or the body).
        auto offsetParent = [](Element& e) -> Element* {
            if (!e.style || e.style->position == Position::Fixed || &e == e.document().body())
                return nullptr;
            for (Element* p = e.parentElement(); p; p = p->parentElement()) {
                if (p == e.document().body() || !p->style)
                    return p;
                if (p->style->position != Position::Static || p->hasTag(names::td) || p->hasTag(names::th) ||
                    p->hasTag(names::table))
                    return p;
            }
            return nullptr;
        };
        accessor(p, "offsetParent", [this, elementThis, offsetParent](CallInfo& c) {
            host.updateLayout();
            return wrapOrNull(offsetParent(elementThis(c)));
        });
        auto offset = [this, elementThis, offsetParent](CallInfo& c, int which) {
            Element& e = elementThis(c);
            host.updateLayout();
            Rect r;
            if (!elementRect(e, r))
                return Value(0);
            if (which == 2)
                return Value(std::round(double(r.w)));
            if (which == 3)
                return Value(std::round(double(r.h)));
            Rect pr;
            Element* parent = offsetParent(e);
            if (parent && parent != e.document().body() && elementRect(*parent, pr)) {
                const LayoutBox* pb = parent->box;
                r.x -= pr.x + (pb ? pb->border[3] : 0);
                r.y -= pr.y + (pb ? pb->border[0] : 0);
            }
            return Value(std::round(double(which == 0 ? r.x : r.y)));
        };
        accessor(p, "offsetLeft", [offset](CallInfo& c) { return offset(c, 0); });
        accessor(p, "offsetTop", [offset](CallInfo& c) { return offset(c, 1); });
        accessor(p, "offsetWidth", [offset](CallInfo& c) { return offset(c, 2); });
        accessor(p, "offsetHeight", [offset](CallInfo& c) { return offset(c, 3); });
        method(p, "click", [this, elementThis](CallInfo& c) {
            Element& e = elementThis(c);
            if (e.hasAttribute(names::disabled) && isFormControl(e))
                return Value::undefined();
            if (host.click(e))
                return Value::undefined();
            Ref<Event> ev(new Event(e.document().atoms().intern("click"), EventInterface::PointerEvent));
            ev->bubbles = ev->cancelable = ev->composed = true;
            ev->detail = 1;
            ev->timeStamp = monotonicMilliseconds();
            host.document();
            dispatchEvent(e, *ev, &self);
            return Value::undefined();
        });
        method(p, "focus", [this, elementThis](CallInfo& c) {
            const Value options = c.arg(0);
            host.focusElement(&elementThis(c), options.isObject() && options.get("preventScroll").toBool());
            return Value::undefined();
        }, 0);
        // Constructed style sheets for the prelude: a new one, its text, and the sheets a document or shadow root adopts.
        static const char kConstructedSheetKey = 0;
        method(global, "__newConstructedSheet", [this](CallInfo&) {
            auto* box = new std::shared_ptr<ConstructedSheet>(std::make_shared<ConstructedSheet>());
            return ctx.native(&kConstructedSheetKey, box, [](void* p) { delete static_cast<std::shared_ptr<ConstructedSheet>*>(p); }, box);
        });
        method(global, "__setConstructedSheet", [this](CallInfo& c) {
            auto* box = static_cast<std::shared_ptr<ConstructedSheet>*>(c.arg(0).nativeHandle(&kConstructedSheetKey));
            if (!box)
                return Value::undefined();
            Document& d = host.document();
            (*box)->sheet = css::parseStyleSheet(c.arg(1).toString(), d.baseUrl(), d.atoms());
            if (d.client && box->use_count() > 1)  // (adopted: the lists that adopt it hold it too)
                d.client->styleSheetsChanged(d);
            return Value::undefined();
        }, 2);
        method(global, "__setSheetText", [this](CallInfo& c) {
            // (element, rules, text) The rules of a <style> as a script changed them, for as long as its text is `text`:
            // no DOM change, no mutation record.
            Element* e = elementOf(c.arg(0));
            if (!e)
                return Value::undefined();
            ElementRare& r = e->rare();
            r.sheetEdited = true;
            r.editedSheet = c.arg(1).toString();
            r.editedFrom = c.arg(2).toString();
            Document& d = e->document();
            if (d.client)
                d.client->styleSheetsChanged(*e->root());
            return Value::undefined();
        }, 3);
        method(global, "__adoptSheets", [this](CallInfo& c) {
            Node* n = nodeOf(c.arg(0));
            AdoptedSheets* into = !n ? nullptr
                                  : n->nodeType() == NodeType::Document ? &static_cast<Document*>(n)->adoptedSheets
                                  : n->isShadowRoot() ? &static_cast<DocumentFragment*>(n)->adoptedSheets
                                                       : nullptr;
            if (!into)
                return Value::undefined();
            AdoptedSheets next;
            const Value list = c.arg(1);
            for (std::uint32_t i = 0, count = list.length(); i < count; ++i)
                if (auto* box = static_cast<std::shared_ptr<ConstructedSheet>*>(list.get(i).nativeHandle(&kConstructedSheetKey)))
                    next.push_back(*box);
            if (next == *into)
                return Value::undefined();  // (no change: no style pass)
            *into = std::move(next);
            Document& d = n->document();
            if (d.client)
                d.client->styleSheetsChanged(*n);
            return Value::undefined();
        }, 2);
        // The prelude's popover state of an element: (element) reads it, (element, on) sets it.
        method(global, "__popoverOpen", [this](CallInfo& c) {
            Element* e = elementOf(c.arg(0));
            if (!e)
                return Value(false);
            if (c.size() > 1)
                e->setState(StatePopoverOpen, c.arg(1).toBool());
            return Value((e->state() & StatePopoverOpen) != 0);
        }, 2);
        method(p, "blur", [this, elementThis](CallInfo& c) {
            if (host.focusedElement() == &elementThis(c))
                host.focusElement(nullptr);
            return Value::undefined();
        });
        // HTML and SVG elements have a dataset.
        for (Value* pr : {&p, &svgElementProto})
            accessor(*pr, "dataset", [this](CallInfo& c) {
                Value self = c.thisValue();
                Value cached = self.get("__dataset");
                if (cached.isObject())
                    return cached;
                Value make = global.get("__makeDataset");
                Value v = make.isFunction() ? make.call({self}) : ctx.object();
                self.defineProperty("__dataset", v, script::PropertyFlags::None);
                return v;
            });

        // The element interfaces with properties of their own.
        auto iface = [&](const char* name, std::initializer_list<const char*> tags) -> Value& {
            Value& pr = elementProtos[atoms.intern(std::string("__iface_") + name).data()];
            makeClass(name, pr, htmlElementProto);
            for (const char* t : tags)
                elementProtos[atoms.intern(t).data()] = pr;
            return pr;
        };
        // The tags of each interface, separated by spaces.
        static const std::pair<const char*, const char*> kPlain[] = {
            {"HTMLDivElement", "div"},           {"HTMLSpanElement", "span"},
            {"HTMLParagraphElement", "p"},       {"HTMLHeadingElement", "h1 h2 h3 h4 h5 h6"},
            {"HTMLUListElement", "ul"},          {"HTMLOListElement", "ol"},
            {"HTMLLIElement", "li"},             {"HTMLBodyElement", "body"},
            {"HTMLHtmlElement", "html"},         {"HTMLHeadElement", "head"},
            {"HTMLBRElement", "br"},             {"HTMLHRElement", "hr"},
            {"HTMLPreElement", "pre listing xmp"}, {"HTMLTableSectionElement", "tbody thead tfoot"},
            {"HTMLTableCaptionElement", "caption"}, {"HTMLTableColElement", "col colgroup"},
            {"HTMLDListElement", "dl"},          {"HTMLQuoteElement", "blockquote q"},
            {"HTMLPictureElement", "picture"},   {"HTMLSourceElement", "source"},
            {"HTMLParamElement", "param"},       {"HTMLMenuElement", "menu"},
            {"HTMLModElement", "ins del"},    {"HTMLDataListElement", "datalist"},
            {"HTMLFieldSetElement", "fieldset"}, {"HTMLLegendElement", "legend"},
            {"HTMLOptGroupElement", "optgroup"}, {"HTMLSlotElement", "slot"},
            {"HTMLNoScriptElement", "noscript"}, {"HTMLTimeElement", "time"},
            {"HTMLDataElement", "data"},         {"HTMLOutputElement", "output"},
            {"HTMLEmbedElement", "embed"},       {"HTMLObjectElement", "object"},
            {"HTMLMapElement", "map"},           {"HTMLTrackElement", "track"},
            {"HTMLUnknownElement", ""},
        };
        for (const auto& kp : kPlain) {
            Value& pr = iface(kp.first, {});
            for (std::string_view tags = kp.second; !tags.empty();) {
                const std::size_t space = tags.find(' ');
                elementProtos[atoms.intern(tags.substr(0, space)).data()] = pr;
                tags = space == std::string_view::npos ? std::string_view() : tags.substr(space + 1);
            }
        }

        // slot: the host's children it shows, or with {flatten: true} and none, its own.
        {
            Value& slot = elementProtos[atoms.intern("__iface_HTMLSlotElement").data()];
            reflectString(slot, "name", "name");
            auto assigned = [this, elementThis](CallInfo& c, bool elementsOnly) {
                Element& e = elementThis(c);
                Value list = ctx.array();
                auto take = [&](Node* n) {
                    if (n->isElement() || (!elementsOnly && n->isText()))
                        list.push(wrap(n));
                };
                if (Element* host = slotHost(e))
                    for (Node* n = host->firstChild(); n; n = n->nextSibling())
                        if ((n->isElement() || n->isText()) && slotNameOf(*n) == e.attribute(names::name))
                            take(n);
                if (list.length() == 0 && c.arg(0).isObject() && c.arg(0).get("flatten").toBool())
                    for (Node* n = e.firstChild(); n; n = n->nextSibling())
                        take(n);
                return list;
            };
            method(slot, "assignedNodes", [assigned](CallInfo& c) { return assigned(c, false); }, 0);
            method(slot, "assignedElements", [assigned](CallInfo& c) { return assigned(c, true); }, 0);
        }

        // a, area
        for (const auto& [name, tag] : {std::pair<const char*, const char*>{"HTMLAnchorElement", "a"}, {"HTMLAreaElement", "area"}}) {
            Value& a = iface(name, {tag});
            reflectUrl(a, "href", "href");
            reflectString(a, "target", "target");
            reflectString(a, "rel", "rel");
            reflectString(a, "download", "download");
            reflectString(a, "ping", "ping");
            reflectString(a, "hreflang", "hreflang");
            reflectString(a, "type", "type");
            reflectString(a, "referrerPolicy", "referrerpolicy");
            accessor(a, "text", [this, elementThis](CallInfo& c) { return str(elementThis(c).textContent()); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setTextContent(c.arg(0).toString());
                         return Value::undefined();
                     });
            auto part = [&](const char* prop, auto get, auto set) {
                accessor(a, prop, [this, elementThis, get](CallInfo& c) {
                    Element& e = elementThis(c);
                    Url u = e.document().completeUrl(e.attribute(names::href));
                    return str(u.valid ? get(u) : std::string());
                }, [elementThis, set](CallInfo& c) {
                    Element& e = elementThis(c);
                    Url u = e.document().completeUrl(e.attribute(names::href));
                    if (!u.valid)
                        return Value::undefined();
                    std::string href = set(u, c.arg(0).toString());
                    e.setAttribute(names::href, href);
                    return Value::undefined();
                });
            };
            part("protocol", [](const Url& u) { return u.protocol(); },
                 [](Url u, std::string v) { if (!v.empty() && v.back() == ':') v.pop_back(); u.scheme = asciiLower(v); return u.href(); });
            part("host", [](const Url& u) { return u.hostPort(); },
                 [](Url u, std::string v) { return Url::parse(u.protocol() + "//" + v + u.pathAndQuery() + u.hash()).href(); });
            part("hostname", [](const Url& u) { return u.host; }, [](Url u, std::string v) { u.host = asciiLower(v); return u.href(); });
            part("port", [](const Url& u) { return u.port < 0 ? std::string() : std::to_string(u.port); },
                 [](Url u, std::string v) { long p = -1; u.port = parseHtmlInteger(v, p) ? int(p) : -1; return u.href(); });
            part("pathname", [](const Url& u) { return u.path; }, [](Url u, std::string v) {
                return Url::parse(v.empty() || v[0] != '/' ? "/" + v : v, &u).href() + u.search() + u.hash();
            });
            part("search", [](const Url& u) { return u.search(); }, [](Url u, std::string v) {
                if (!v.empty() && v[0] == '?') v.erase(0, 1);
                u.query = v; u.hasQuery = !v.empty(); return u.href();
            });
            part("hash", [](const Url& u) { return u.hash(); }, [](Url u, std::string v) {
                if (!v.empty() && v[0] == '#') v.erase(0, 1);
                u.fragment = v; u.hasFragment = !v.empty(); return u.href();
            });
            part("origin", [](const Url& u) { return u.origin(); }, [](Url u, std::string) { return u.href(); });
            part("username", [](const Url& u) { return u.username; }, [](Url u, std::string v) { u.username = v; return u.href(); });
            part("password", [](const Url& u) { return u.password; }, [](Url u, std::string v) { u.password = v; return u.href(); });
            method(a, "toString", [](CallInfo& c) { return c.thisValue().get("href"); });
        }

        // source
        {
            Value& source = iface("HTMLSourceElement", {"source"});
            reflectUrl(source, "src", "src");
            reflectString(source, "srcset", "srcset");
            reflectString(source, "sizes", "sizes");
            reflectString(source, "media", "media");
            reflectString(source, "type", "type");
        }

        // img
        {
            Value& img = iface("HTMLImageElement", {"img"});
            reflectUrl(img, "src", "src");
            reflectString(img, "alt", "alt");
            reflectString(img, "srcset", "srcset");
            reflectString(img, "sizes", "sizes");
            reflectString(img, "loading", "loading");
            reflectString(img, "decoding", "decoding");
            reflectString(img, "crossOrigin", "crossorigin");
            reflectString(img, "referrerPolicy", "referrerpolicy");
            reflectString(img, "useMap", "usemap");
            reflectBool(img, "isMap", "ismap");
            auto natural = [](Element& e, bool width) -> double {
                const ElementRare* r = e.rareIfExists();
                if (!r || !r->image || !r->image->image)
                    return 0;
                return std::round((width ? r->image->image->width : r->image->image->height) / r->imageDensity);
            };
            auto dimension = [this, elementThis, natural](CallInfo& c, bool width) {
                Element& e = elementThis(c);
                host.updateLayout();
                if (e.box)
                    return Value(std::round(double(width ? e.box->contentWidth() : e.box->contentHeight())));
                long v = 0;
                if (parseHtmlInteger(e.attribute(width ? names::width : names::height), v))
                    return Value(double(v));
                return Value(natural(e, width));
            };
            accessor(img, "width", [dimension](CallInfo& c) { return dimension(c, true); }, [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::width, std::to_string(c.arg(0).toInt()));
                return Value::undefined();
            });
            accessor(img, "height", [dimension](CallInfo& c) { return dimension(c, false); }, [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::height, std::to_string(c.arg(0).toInt()));
                return Value::undefined();
            });
            accessor(img, "naturalWidth", [elementThis, natural](CallInfo& c) { return Value(natural(elementThis(c), true)); });
            accessor(img, "naturalHeight", [elementThis, natural](CallInfo& c) { return Value(natural(elementThis(c), false)); });
            accessor(img, "complete", [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                const ElementRare* r = e.rareIfExists();
                return Value(!e.hasAttribute(names::src) || !r || !r->image || !r->image->loading);
            });
            accessor(img, "currentSrc", [this, elementThis](CallInfo& c) {
                const ElementRare* r = elementThis(c).rareIfExists();
                return r && r->image ? Value(str(r->image->url)) : c.thisValue().get("src");
            });
        }

        // input, textarea, select, option, button, form, label
        auto valueOf = [](Element& e) -> std::string {
            if (const ElementRare* r = e.rareIfExists(); r && r->valueDirty)
                return std::string(r->value.view());
            if (e.hasTag(names::textarea))
                return e.textContent();
            return std::string(e.attribute(names::value));
        };
        auto setValue = [](Element& e, const std::string& v) {
            ElementRare& r = e.rare();
            r.value = DomString(v);
            r.valueDirty = true;
            r.caret = r.selectionStart = r.selectionEnd = std::uint32_t(v.size());
            e.document().stateChanged(e);
        };
        auto inputType = [](Element& e) {
            std::string t = asciiLower(e.attribute(e.document().atoms().intern("type")));
            static const char* const kTypes[] = {"text", "password", "checkbox", "radio", "submit", "reset", "button",
                                                 "hidden", "email", "url", "tel", "search", "number", "range", "date",
                                                 "time", "datetime-local", "month", "week", "color", "file", "image"};
            for (const char* k : kTypes)
                if (t == k)
                    return t;
            return std::string("text");
        };
        auto formOf = [](Element& e) -> Element* {
            const Atom formAttr = e.document().atoms().intern("form");
            if (e.hasAttribute(formAttr)) {
                Element* f = e.document().getElementById(e.attribute(formAttr));
                return f && f->hasTag(names::form) ? f : nullptr;
            }
            for (Element* p = e.parentElement(); p; p = p->parentElement())
                if (p->hasTag(names::form))
                    return p;
            return nullptr;
        };
        auto isChecked = [](Element& e) {
            if (const ElementRare* r = e.rareIfExists(); r && r->checkedDirty)
                return r->checked;
            return e.hasAttribute(names::checked);
        };
        auto setChecked = [formOf, isChecked](Element& e, bool on) {
            ElementRare& r = e.rare();
            r.checked = on;
            r.checkedDirty = true;
            e.setState(StateChecked, on);
            // One radio button of a group is on.
            const std::string_view type = e.attribute(e.document().atoms().intern("type"));
            if (on && equalsIgnoringCase(type, "radio") && e.hasAttribute(names::name)) {
                Node* scope = formOf(e) ? static_cast<Node*>(formOf(e)) : static_cast<Node*>(&e.document());
                for (Node* n = scope; n; n = n->traverseNext(scope)) {
                    Element* other = toElement(n);
                    if (!other || other == &e || !other->hasTag(names::input) ||
                        !equalsIgnoringCase(other->attribute(e.document().atoms().intern("type")), "radio") ||
                        other->attribute(names::name) != e.attribute(names::name) || !isChecked(*other))
                        continue;
                    ElementRare& rr = other->rare();
                    rr.checked = false;
                    rr.checkedDirty = true;
                    other->setState(StateChecked, false);
                }
            }
            e.document().stateChanged(e);
        };
        // Two ValidityState objects: a value is valid, or a required value is missing.
        Value validityProto;
        makeClass("ValidityState", validityProto, Value());
        for (const char* k : {"typeMismatch", "patternMismatch", "tooLong", "tooShort", "rangeUnderflow", "rangeOverflow",
                              "stepMismatch", "badInput", "customError"})
            accessor(validityProto, k, [](CallInfo&) { return Value(false); });
        accessor(validityProto, "valueMissing", [](CallInfo& c) { return c.thisValue().get("__missing"); });
        accessor(validityProto, "valid", [](CallInfo& c) { return Value(!c.thisValue().get("__missing").toBool()); });
        Value valid = ctx.object(), missing = ctx.object();
        for (Value* v : {&valid, &missing}) {
            v->setPrototype(validityProto);
            v->defineProperty("__missing", Value(v == &missing), script::PropertyFlags::Hidden);
        }
        auto controlCommon = [&](Value& pr) {
            reflectString(pr, "name", "name");
            reflectBool(pr, "disabled", "disabled");
            reflectBool(pr, "required", "required");
            reflectBool(pr, "autofocus", "autofocus");
            reflectString(pr, "autocomplete", "autocomplete");
            accessor(pr, "form", [this, elementThis, formOf](CallInfo& c) { return wrapOrNull(formOf(elementThis(c))); });
            accessor(pr, "labels", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                std::vector<Element*> out;
                std::vector<Element*> labels;
                elementsByTagName(e.document(), "label", labels);
                for (Element* l : labels) {
                    const Atom forAttr = e.document().atoms().intern("for");
                    if ((l->hasAttribute(forAttr) && l->attribute(forAttr) == e.id().view() && !e.id().empty()) ||
                        (!l->hasAttribute(forAttr) && l->contains(&e)))
                        out.push_back(l);
                }
                std::vector<Node*> nodes(out.begin(), out.end());
                return nodeList(nodes);
            });
            const auto isMissing = [valueOf, inputType](Element& e) {
                if (e.hasTag(names::input) && inputType(e) == "file") {
                    const ElementRare* r = e.rareIfExists();
                    return e.hasAttribute(names::required) && (!r || !r->files || r->files->empty());
                }
                return e.hasAttribute(names::required) && valueOf(e).empty();
            };
            accessor(pr, "validity", [valid, missing, elementThis, isMissing](CallInfo& c) { return isMissing(elementThis(c)) ? missing : valid; });
            accessor(pr, "validationMessage", [this](CallInfo&) { return str(""); });
            accessor(pr, "willValidate", [](CallInfo&) { return Value(true); });
            method(pr, "checkValidity", [elementThis, isMissing](CallInfo& c) { return Value(!isMissing(elementThis(c))); });
            method(pr, "reportValidity", [](CallInfo& c) { return c.thisValue().get("checkValidity").callWithThis(c.thisValue(), {}); });
            method(pr, "setCustomValidity", [](CallInfo&) { return Value::undefined(); }, 1);
        };
        auto selection = [&](Value& pr) {
            auto rare = [elementThis](CallInfo& c) -> ElementRare& { return elementThis(c).rare(); };
            auto units = [valueOf](Element& e, std::uint32_t bytes) {
                const std::string v = valueOf(e);
                return std::uint32_t(utf16Length(std::string_view(v).substr(0, std::min<std::size_t>(bytes, v.size()))));
            };
            auto bytes = [valueOf](Element& e, std::uint32_t unitsIn) {
                const std::string v = valueOf(e);
                std::size_t i = 0, u = 0;
                while (i < v.size() && u < unitsIn) {
                    const std::uint32_t cp = nextCodePoint(v, i);
                    u += cp >= 0x10000 ? 2 : 1;
                }
                return std::uint32_t(i);
            };
            accessor(pr, "selectionStart", [elementThis, rare, units](CallInfo& c) {
                return Value(units(elementThis(c), rare(c).selectionStart));
            }, [elementThis, rare, bytes](CallInfo& c) {
                rare(c).selectionStart = bytes(elementThis(c), std::uint32_t(std::max(0, c.arg(0).toInt())));
                rare(c).caret = rare(c).selectionStart;
                return Value::undefined();
            });
            accessor(pr, "selectionEnd", [elementThis, rare, units](CallInfo& c) {
                return Value(units(elementThis(c), rare(c).selectionEnd));
            }, [elementThis, rare, bytes](CallInfo& c) {
                rare(c).selectionEnd = bytes(elementThis(c), std::uint32_t(std::max(0, c.arg(0).toInt())));
                rare(c).caret = rare(c).selectionEnd;
                return Value::undefined();
            });
            accessor(pr, "selectionDirection", [this](CallInfo&) { return str("none"); });
            method(pr, "setSelectionRange", [elementThis, rare, bytes](CallInfo& c) {
                Element& e = elementThis(c);
                ElementRare& r = rare(c);
                r.selectionStart = bytes(e, std::uint32_t(std::max(0, c.arg(0).toInt())));
                r.selectionEnd = bytes(e, std::uint32_t(std::max(0, c.arg(1).toInt())));
                if (r.selectionEnd < r.selectionStart)
                    r.selectionEnd = r.selectionStart;
                r.caret = r.selectionEnd;
                e.document().stateChanged(e);
                return Value::undefined();
            }, 2);
            method(pr, "select", [this, elementThis, rare, valueOf](CallInfo& c) {
                Element& e = elementThis(c);
                ElementRare& r = rare(c);
#if WEBKIT_WITH_CLIPBOARD
                host.focusElement(&e, true);  // (as the other browsers: the copy command after it takes this field)
#endif
                r.selectionStart = 0;
                r.selectionEnd = r.caret = std::uint32_t(valueOf(e).size());
                e.document().stateChanged(e);
                return Value::undefined();
            });
            method(pr, "setRangeText", [elementThis, rare, valueOf, setValue, bytes](CallInfo& c) {
                Element& e = elementThis(c);
                std::string v = valueOf(e);
                ElementRare& r = rare(c);
                std::uint32_t a = r.selectionStart, b = r.selectionEnd;
                if (c.size() >= 3) {
                    a = bytes(e, std::uint32_t(std::max(0, c.arg(1).toInt())));
                    b = bytes(e, std::uint32_t(std::max(0, c.arg(2).toInt())));
                }
                a = std::min<std::uint32_t>(a, std::uint32_t(v.size()));
                b = std::clamp<std::uint32_t>(b, a, std::uint32_t(v.size()));
                const std::string text = c.arg(0).toString();
                v.replace(a, b - a, text);
                setValue(e, v);
                return Value::undefined();
            }, 1);
        };
        {
            Value& input = iface("HTMLInputElement", {"input"});
            controlCommon(input);
            selection(input);
            reflectString(input, "placeholder", "placeholder");
            reflectString(input, "min", "min");
            reflectString(input, "max", "max");
            reflectString(input, "step", "step");
            reflectString(input, "pattern", "pattern");
            reflectString(input, "accept", "accept");
            reflectString(input, "dirName", "dirname");
            reflectBool(input, "readOnly", "readonly");
            reflectBool(input, "multiple", "multiple");
            reflectLong(input, "size", "size", 20);
            reflectLong(input, "maxLength", "maxlength", -1);
            reflectLong(input, "minLength", "minlength", -1);
            reflectUrl(input, "src", "src");
            reflectString(input, "alt", "alt");
            reflectString(input, "formAction", "formaction");
            reflectString(input, "formMethod", "formmethod");
            reflectBool(input, "formNoValidate", "formnovalidate");
            reflectString(input, "formTarget", "formtarget");
            accessor(input, "type", [this, elementThis, inputType](CallInfo& c) { return str(inputType(elementThis(c))); },
                     [elementThis](CallInfo& c) {
                         Element& e = elementThis(c);
                         e.setAttribute(e.document().atoms().intern("type"), c.arg(0).toString());
                         return Value::undefined();
                     });
            accessor(input, "value", [this, elementThis, valueOf, inputType, isChecked](CallInfo& c) {
                Element& e = elementThis(c);
                const std::string t = inputType(e);
                if ((t == "checkbox" || t == "radio") && !e.hasAttribute(names::value))
                    return str("on");
                if (t == "file") {
                    const ElementRare* r = e.rareIfExists();
                    return str(r && r->files && !r->files->empty() ? "C:\\fakepath\\" + r->files->front().name : std::string());
                }
                (void)isChecked;
                std::string v = valueOf(e);
                if (t != "text" && t != "password" && t != "search" && t != "hidden")
                    v.erase(std::remove_if(v.begin(), v.end(), [](char ch) { return ch == '\n' || ch == '\r'; }), v.end());
                if (t == "range")
                    v = formatNumber(rangeState(e).value);
                return str(v);
            }, [this, elementThis, setValue, inputType](CallInfo& c) {
                Element& e = elementThis(c);
                const std::string t = inputType(e);
                if (t == "file") {
                    if (!c.arg(0).toString().empty())
                        throwDom("InvalidStateError", "The value of a file field can only be set to the empty string.");
                    e.rare().files.reset();
                    self.filesChanged(e);
                    e.document().stateChanged(e);
                } else if (t == "checkbox" || t == "radio" || t == "submit" || t == "button" || t == "reset" || t == "hidden")
                    e.setAttribute(names::value, c.arg(0).toString());
                else
                    setValue(e, c.arg(0).isNull() ? std::string() : c.arg(0).toString());
                return Value::undefined();
            });
            reflectString(input, "defaultValue", "value");
            accessor(input, "valueAsNumber", [elementThis, valueOf](CallInfo& c) {
                Element& e = elementThis(c);
                if (equalsIgnoringCase(e.attribute(names::type), "range"))
                    return Value(rangeState(e).value);
                double v = 0;
                return Value(parseHtmlFloat(valueOf(e), v) ? v : std::nan(""));
            }, [elementThis, setValue](CallInfo& c) {
                setValue(elementThis(c), formatNumber(c.arg(0).toDouble()));
                return Value::undefined();
            });
            accessor(input, "checked", [elementThis, isChecked](CallInfo& c) { return Value(isChecked(elementThis(c))); },
                     [elementThis, setChecked](CallInfo& c) {
                         setChecked(elementThis(c), c.arg(0).toBool());
                         return Value::undefined();
                     });
            reflectBool(input, "defaultChecked", "checked");
            accessor(input, "indeterminate", [](CallInfo& c) { return Value(c.thisValue().get("__indeterminate").toBool()); },
                     [](CallInfo& c) {
                         Value self = c.thisValue();
                         self.defineProperty("__indeterminate", Value(c.arg(0).toBool()), script::PropertyFlags::Hidden);
                         return Value::undefined();
                     });
            accessor(input, "files", [this, elementThis, inputType](CallInfo& c) {
                Element& e = elementThis(c);
                if (inputType(e) != "file")
                    return Value::null();
                Value wrapper = c.thisValue(), list = wrapper.get("__fileList");
                if (list.isObject())
                    return list;
                const ElementRare* r = e.rareIfExists();
                list = makeFileList.call({rawFiles(r && r->files ? *r->files : std::vector<WebFile>())});
                wrapper.defineProperty("__fileList", list, script::PropertyFlags::Hidden);
                return list;
            }, [this, elementThis, inputType](CallInfo& c) {
                Element& e = elementThis(c);
                const Value list = c.arg(0);
                if (inputType(e) != "file" || !list.isObject())
                    return Value::undefined();
                auto files = std::make_shared<std::vector<WebFile>>();
                for (std::uint32_t i = 0; i < list.length(); ++i) {
                    const Value f = list.get(i);
                    const Value::Bytes b = f.get("__bytes").bytes();
                    files->push_back(WebFile{f.get("name").toString(), f.get("type").toString(), f.get("lastModified").toDouble(),
                                             std::make_shared<const std::string>(reinterpret_cast<const char*>(b.data), b.size)});
                }
                e.rare().files = std::move(files);
                Value(c.thisValue()).defineProperty("__fileList", list, script::PropertyFlags::Hidden);
                e.document().stateChanged(e);
                return Value::undefined();
            });
            accessor(input, "list", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                Element* l = e.document().getElementById(e.attribute(e.document().atoms().intern("list")));
                return wrapOrNull(l && l->hasTag(e.document().atoms().intern("datalist")) ? l : nullptr);
            });
            method(input, "stepUp", [this](CallInfo& c) {
                Value self = c.thisValue();
                double step = self.get("step").isString() && !self.get("step").toString().empty() ? std::atof(self.get("step").toString().c_str()) : 1;
                const double n = c.size() ? c.arg(0).toDouble() : 1;
                double v = self.get("valueAsNumber").toDouble();
                if (std::isnan(v))
                    v = 0;
                self.set("valueAsNumber", Value(v + step * n));
                (void)this;
                return Value::undefined();
            }, 0);
            method(input, "stepDown", [](CallInfo& c) {
                Value self = c.thisValue();
                return self.get("stepUp").callWithThis(self, {Value(-(c.size() ? c.arg(0).toDouble() : 1))});
            }, 0);
            method(input, "showPicker", [this, elementThis, inputType](CallInfo& c) {
                Element& e = elementThis(c);
                if (inputType(e) == "file" && !e.hasAttribute(names::disabled))
                    host.chooseFiles(e);
                return Value::undefined();
            });
        }
        {
            Value& fieldset = elementProtos[atoms.intern("__iface_HTMLFieldSetElement").data()];
            accessor(fieldset, "type", [this](CallInfo&) { return str("fieldset"); });
        }
        {
            Value& ta = iface("HTMLTextAreaElement", {"textarea"});
            controlCommon(ta);
            selection(ta);
            reflectString(ta, "placeholder", "placeholder");
            reflectBool(ta, "readOnly", "readonly");
            reflectLong(ta, "rows", "rows", 2);
            reflectLong(ta, "cols", "cols", 20);
            reflectLong(ta, "maxLength", "maxlength", -1);
            reflectLong(ta, "minLength", "minlength", -1);
            reflectString(ta, "wrap", "wrap");
            accessor(ta, "type", [this](CallInfo&) { return str("textarea"); });
            accessor(ta, "value", [this, elementThis, valueOf](CallInfo& c) { return str(valueOf(elementThis(c))); },
                     [elementThis, setValue](CallInfo& c) {
                         setValue(elementThis(c), c.arg(0).isNull() ? std::string() : c.arg(0).toString());
                         return Value::undefined();
                     });
            accessor(ta, "defaultValue", [this, elementThis](CallInfo& c) { return str(elementThis(c).textContent()); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setTextContent(c.arg(0).toString());
                         return Value::undefined();
                     });
            accessor(ta, "textLength", [elementThis, valueOf](CallInfo& c) {
                return Value(std::uint32_t(utf16Length(valueOf(elementThis(c)))));
            });
        }
        // select and option
        auto optionsOf = [](Element& select) {
            std::vector<Element*> out;
            for (Node* n = select.firstChild() ? select.traverseNext(&select) : nullptr; n; n = n->traverseNext(&select))
                if (Element* e = toElement(n); e && e->hasTag(names::option))
                    out.push_back(e);
            return out;
        };
        auto selectOf = [](Element& option) -> Element* {
            for (Element* p = option.parentElement(); p; p = p->parentElement())
                if (p->hasTag(names::select))
                    return p;
            return nullptr;
        };
        // The selected option: the chosen one, else the last with the attribute, else the first (one-line selects).
        auto selectedIndex = [optionsOf](Element& select) -> int {
            auto options = optionsOf(select);
            if (select.hasAttribute(names::multiple)) {
                // (Each option has its own state: the first selected one.)
                for (std::size_t i = 0; i < options.size(); ++i)
                    if (optionSelected(*options[i]))
                        return int(i);
                return -1;
            }
            if (const ElementRare* r = select.rareIfExists(); r && r->selectedIndex >= -1 && r->valueDirty)
                return r->selectedIndex < int(options.size()) ? r->selectedIndex : -1;
            int last = -1;
            for (std::size_t i = 0; i < options.size(); ++i)
                if (options[i]->hasAttribute(names::selected))
                    last = int(i);
            if (last >= 0)
                return last;
            const bool multiple = select.hasAttribute(select.document().atoms().intern("multiple"));
            for (std::size_t i = 0; i < options.size() && !multiple; ++i)
                if (!options[i]->hasAttribute(names::disabled))
                    return int(i);
            return -1;
        };
        auto setSelectedIndex = [optionsOf](Element& select, int index) {
            ElementRare& r = select.rare();
            if (select.hasAttribute(names::multiple)) {
                auto options = optionsOf(select);
                for (std::size_t i = 0; i < options.size(); ++i)
                    setOptionSelected(*options[i], int(i) == index);
            }
            r.selectedIndex = index;
            r.valueDirty = true;
            select.document().stateChanged(select);
        };
        auto optionValue = [](Element& option) {
            if (option.hasAttribute(names::value))
                return std::string(option.attribute(names::value));
            std::string t = option.textContent();
            std::string out;
            for (char ch : t) {
                if (isAsciiSpace(ch)) {
                    if (!out.empty() && out.back() != ' ')
                        out += ' ';
                } else {
                    out += ch;
                }
            }
            if (!out.empty() && out.back() == ' ')
                out.pop_back();
            return out;
        };
        {
            Value& sel = iface("HTMLSelectElement", {"select"});
            controlCommon(sel);
            reflectBool(sel, "multiple", "multiple");
            reflectLong(sel, "size", "size", 0);
            accessor(sel, "type", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                return str(e.hasAttribute(e.document().atoms().intern("multiple")) ? "select-multiple" : "select-one");
            });
            accessor(sel, "options", [this, elementThis, optionsOf](CallInfo& c) {
                Value a = array(optionsOf(elementThis(c)));
                Value self = c.thisValue();
                a.set("selectedIndex", self.get("selectedIndex"));
                a.set("add", ctx.function("add", [self](CallInfo& cc) -> Value {
                    return self.get("add").callWithThis(self, {cc.arg(0), cc.arg(1)});
                }, 1));
                a.set("remove", ctx.function("remove", [self](CallInfo& cc) -> Value {
                    return self.get("remove").callWithThis(self, {cc.arg(0)});
                }, 1));
                return a;
            });
            accessor(sel, "length", [elementThis, optionsOf](CallInfo& c) {
                return Value(std::uint32_t(optionsOf(elementThis(c)).size()));
            });
            accessor(sel, "selectedIndex", [elementThis, selectedIndex](CallInfo& c) { return Value(selectedIndex(elementThis(c))); },
                     [elementThis, setSelectedIndex](CallInfo& c) {
                         setSelectedIndex(elementThis(c), c.arg(0).toInt());
                         return Value::undefined();
                     });
            accessor(sel, "selectedOptions", [this, elementThis, optionsOf, selectedIndex](CallInfo& c) {
                Element& e = elementThis(c);
                auto options = optionsOf(e);
                std::vector<Element*> out;
                if (e.hasAttribute(names::multiple)) {
                    for (Element* o : options)
                        if (optionSelected(*o))
                            out.push_back(o);
                    return array(out);
                }
                const int i = selectedIndex(e);
                if (i >= 0)
                    out.push_back(options[std::size_t(i)]);
                return array(out);
            });
            accessor(sel, "value", [this, elementThis, optionsOf, selectedIndex, optionValue](CallInfo& c) {
                Element& e = elementThis(c);
                auto options = optionsOf(e);
                const int i = selectedIndex(e);
                return str(i >= 0 ? optionValue(*options[std::size_t(i)]) : std::string());
            }, [elementThis, optionsOf, setSelectedIndex, optionValue](CallInfo& c) {
                Element& e = elementThis(c);
                auto options = optionsOf(e);
                const std::string v = c.arg(0).toString();
                int index = -1;
                for (std::size_t i = 0; i < options.size(); ++i)
                    if (optionValue(*options[i]) == v) {
                        index = int(i);
                        break;
                    }
                setSelectedIndex(e, index);
                return Value::undefined();
            });
            method(sel, "add", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                Element* option = elementOf(c.arg(0));
                if (!option)
                    throwType("add: not an option");
                Node* before = nullptr;
                if (Element* b = elementOf(c.arg(1)))
                    before = b;
                else if (c.arg(1).isNumber()) {
                    int k = c.arg(1).toInt();
                    for (Node* n = e.firstChild(); n; n = n->nextSibling())
                        if (n->isElement() && k-- == 0) {
                            before = n;
                            break;
                        }
                }
                e.insertBefore(option, before && before->parent() == &e ? before : nullptr);
                return Value::undefined();
            }, 1);
            method(sel, "remove", [elementThis, optionsOf](CallInfo& c) {
                Element& e = elementThis(c);
                if (c.size() == 0) {
                    e.remove();
                    return Value::undefined();
                }
                auto options = optionsOf(e);
                const int i = c.arg(0).toInt();
                if (i >= 0 && std::size_t(i) < options.size())
                    options[std::size_t(i)]->remove();
                return Value::undefined();
            }, 0);
            method(sel, "item", [this, elementThis, optionsOf](CallInfo& c) {
                auto options = optionsOf(elementThis(c));
                const int i = c.arg(0).toInt();
                return i >= 0 && std::size_t(i) < options.size() ? wrap(options[std::size_t(i)]) : Value::null();
            }, 1);
        }
        {
            Value& opt = iface("HTMLOptionElement", {"option"});
            reflectBool(opt, "disabled", "disabled");
            reflectString(opt, "label", "label");
            reflectBool(opt, "defaultSelected", "selected");
            accessor(opt, "value", [this, elementThis, optionValue](CallInfo& c) { return str(optionValue(elementThis(c))); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setAttribute(names::value, c.arg(0).toString());
                         return Value::undefined();
                     });
            accessor(opt, "text", [this, elementThis](CallInfo& c) { return str(std::string(trimSpace(elementThis(c).textContent()))); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setTextContent(c.arg(0).toString());
                         return Value::undefined();
                     });
            accessor(opt, "index", [elementThis, selectOf, optionsOf](CallInfo& c) {
                Element& e = elementThis(c);
                Element* s = selectOf(e);
                if (!s)
                    return Value(0);
                auto options = optionsOf(*s);
                return Value(int(std::find(options.begin(), options.end(), &e) - options.begin()));
            });
            accessor(opt, "selected", [elementThis, selectOf, optionsOf, selectedIndex](CallInfo& c) {
                Element& e = elementThis(c);
                Element* s = selectOf(e);
                if (!s)
                    return Value(e.hasAttribute(names::selected));
                if (s->hasAttribute(names::multiple))
                    return Value(optionSelected(e));
                auto options = optionsOf(*s);
                const int i = selectedIndex(*s);
                return Value(i >= 0 && options[std::size_t(i)] == &e);
            }, [elementThis, selectOf, optionsOf, setSelectedIndex](CallInfo& c) {
                Element& e = elementThis(c);
                Element* s = selectOf(e);
                if (!s)
                    return Value::undefined();
                if (s->hasAttribute(names::multiple)) {
                    setOptionSelected(e, c.arg(0).toBool());
                    s->rare().valueDirty = true;
                    s->document().stateChanged(*s);
                    return Value::undefined();
                }
                auto options = optionsOf(*s);
                const int i = int(std::find(options.begin(), options.end(), &e) - options.begin());
                if (c.arg(0).toBool())
                    setSelectedIndex(*s, i);
                else if (s->rareIfExists() && s->rare().selectedIndex == i)
                    setSelectedIndex(*s, -1);
                return Value::undefined();
            });
            accessor(opt, "form", [this, elementThis, selectOf, formOf](CallInfo& c) {
                Element* s = selectOf(elementThis(c));
                return wrapOrNull(s ? formOf(*s) : nullptr);
            });
            // new Option(text, value, defaultSelected, selected)
            method(global, "Option", [this](CallInfo& c) {
                Element* e = host.document().createElement("option");
                Value w = wrap(e);
                if (c.size() > 0 && !c.arg(0).isUndefined())
                    e->setTextContent(c.arg(0).toString());
                if (c.size() > 1 && !c.arg(1).isUndefined())
                    e->setAttribute(names::value, c.arg(1).toString());
                if (c.arg(2).toBool())
                    e->setAttribute(names::selected, "");
                return w;
            }, 0);
        }
        {
            Value& button = iface("HTMLButtonElement", {"button"});
            controlCommon(button);
            reflectString(button, "value", "value");
            reflectString(button, "formAction", "formaction");
            reflectString(button, "formMethod", "formmethod");
            reflectBool(button, "formNoValidate", "formnovalidate");
            reflectString(button, "formTarget", "formtarget");
            accessor(button, "type", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                const std::string t = asciiLower(e.attribute(e.document().atoms().intern("type")));
                return str(t == "button" || t == "reset" ? t : "submit");
            }, [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                e.setAttribute(e.document().atoms().intern("type"), c.arg(0).toString());
                return Value::undefined();
            });
        }
        {
            Value& form = iface("HTMLFormElement", {"form"});
            reflectString(form, "name", "name");
            reflectString(form, "target", "target");
            reflectString(form, "acceptCharset", "accept-charset");
            reflectBool(form, "noValidate", "novalidate");
            reflectString(form, "autocomplete", "autocomplete");
            accessor(form, "action", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                const Atom a = e.document().atoms().intern("action");
                return str(e.attribute(a).empty() ? e.document().url.href() : e.document().completeUrl(e.attribute(a)).href());
            }, [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                e.setAttribute(e.document().atoms().intern("action"), c.arg(0).toString());
                return Value::undefined();
            });
            accessor(form, "method", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                return str(equalsIgnoringCase(e.attribute(e.document().atoms().intern("method")), "post") ? "post" : "get");
            }, [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                e.setAttribute(e.document().atoms().intern("method"), c.arg(0).toString());
                return Value::undefined();
            });
            accessor(form, "enctype", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                const std::string t = asciiLower(e.attribute(e.document().atoms().intern("enctype")));
                return str(t == "multipart/form-data" || t == "text/plain" ? t : "application/x-www-form-urlencoded");
            });
            auto controls = [formOf](Element& form) {
                std::vector<Element*> out;
                for (Node* n = &form.document(); n; n = n->traverseNext()) {
                    Element* e = toElement(n);
                    if (e && (isFormControl(*e) || e->hasTag(e->document().atoms().intern("fieldset")) ||
                              e->hasTag(e->document().atoms().intern("output"))) &&
                        formOf(*e) == &form)
                        out.push_back(e);
                }
                return out;
            };
            accessor(form, "elements", [this, elementThis, controls](CallInfo& c) {
                Value a = array(controls(elementThis(c)));
                for (Element* e : controls(elementThis(c))) {
                    if (e->hasAttribute(names::name) && !a.hasOwn(std::string(e->attribute(names::name))))
                        a.set(std::string(e->attribute(names::name)), wrap(e));
                    if (!e->id().empty() && !a.hasOwn(std::string(e->id().view())))
                        a.set(std::string(e->id().view()), wrap(e));
                }
                return a;
            });
            accessor(form, "length", [elementThis, controls](CallInfo& c) { return Value(std::uint32_t(controls(elementThis(c)).size())); });
            method(form, "submit", [this, elementThis](CallInfo& c) {
                host.submitForm(elementThis(c), nullptr);
                return Value::undefined();
            });
            method(form, "requestSubmit", [this, elementThis](CallInfo& c) {
                Element& f = elementThis(c);
                Element* submitter = elementOf(c.arg(0));
                Ref<Event> ev(new Event(f.document().atoms().intern("submit"), EventInterface::SubmitEvent));
                ev->bubbles = ev->cancelable = true;
                ev->relatedTarget = submitter;
                if (dispatchEvent(f, *ev, &self))
                    host.submitForm(f, submitter);
                return Value::undefined();
            }, 0);
            method(form, "reset", [this, elementThis, controls](CallInfo& c) {
                Element& f = elementThis(c);
                Ref<Event> ev(new Event(f.document().atoms().intern("reset")));
                ev->bubbles = ev->cancelable = true;
                if (!dispatchEvent(f, *ev, &self))
                    return Value::undefined();
                for (Element* e : controls(f)) {
                    if (ElementRare* r = e->rareIfExists()) {
                        r->valueDirty = r->checkedDirty = false;
                        r->value = DomString();
                        r->selectedIndex = -1;
                        if (r->files) {
                            r->files.reset();
                            self.filesChanged(*e);
                        }
                        if (e->hasTag(names::select))
                            for (Node* n = e->firstChild(); n; n = n->traverseNext(e))
                                if (Element* o = toElement(n); o && o->hasTag(names::option) && o->rareIfExists())
                                    o->rare().checkedDirty = false;
                        e->setState(StateChecked, e->hasAttribute(names::checked));
                        e->document().stateChanged(*e);
                    }
                }
                return Value::undefined();
            });
            method(form, "checkValidity", [](CallInfo&) { return Value(true); });
            method(form, "reportValidity", [](CallInfo&) { return Value(true); });
        }
        {
            Value& label = iface("HTMLLabelElement", {"label"});
            reflectString(label, "htmlFor", "for");
            accessor(label, "control", [this, elementThis](CallInfo& c) {
                Element& l = elementThis(c);
                const Atom forAttr = l.document().atoms().intern("for");
                if (l.hasAttribute(forAttr))
                    return wrapOrNull(l.document().getElementById(l.attribute(forAttr)));
                for (Node* n = l.firstChild() ? l.traverseNext(&l) : nullptr; n; n = n->traverseNext(&l))
                    if (Element* e = toElement(n); e && isFormControl(*e))
                        return wrap(e);
                return Value::null();
            });
        }
        {
            Value& script = iface("HTMLScriptElement", {"script"});
            reflectUrl(script, "src", "src");
            reflectString(script, "type", "type");
            reflectString(script, "charset", "charset");
            reflectString(script, "crossOrigin", "crossorigin");
            reflectString(script, "integrity", "integrity");
            reflectString(script, "referrerPolicy", "referrerpolicy");
            reflectBool(script, "defer", "defer");
            reflectBool(script, "noModule", "nomodule");
            accessor(script, "async", [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                const ElementRare* r = e.rareIfExists();
                return Value(e.hasAttribute(e.document().atoms().intern("async")) || !(r && r->parserInserted));
            }, [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                if (c.arg(0).toBool())
                    e.setAttribute(e.document().atoms().intern("async"), "");
                else
                    e.removeAttribute(e.document().atoms().intern("async"));
                return Value::undefined();
            });
            accessor(script, "text", [this, elementThis](CallInfo& c) { return str(elementThis(c).textContent()); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setTextContent(c.arg(0).toString());
                         return Value::undefined();
                     });
            Value ctor = script.get("constructor");
            ctor.set("supports", ctx.function("supports", [](CallInfo& c) -> Value {
                const std::string t = c.arg(0).toString();
                return Value(t == "classic" || t == "module");
            }, 1));
        }
        {
            Value& link = iface("HTMLLinkElement", {"link"});
            reflectUrl(link, "href", "href");
            reflectString(link, "rel", "rel");
            reflectString(link, "type", "type");
            reflectString(link, "media", "media");
            reflectString(link, "as", "as");
            reflectString(link, "crossOrigin", "crossorigin");
            reflectString(link, "integrity", "integrity");
            reflectString(link, "hreflang", "hreflang");
            reflectBool(link, "disabled", "disabled");
            // The sheet once it has loaded; its rules come from its text (`__sheetText`).
            accessor(link, "sheet", [this, elementThis](CallInfo& c) {
                const ElementRare* r = elementThis(c).rareIfExists();
                if (!r || !r->sheet)
                    return Value::null();
                Value self = c.thisValue();
                Value cached = self.get("__sheet");
                if (cached.isObject())
                    return cached;
                Value make = global.get("__makeStyleSheet");
                Value v = make.isFunction() ? make.call({self}) : Value::null();
                self.defineProperty("__sheet", v, script::PropertyFlags::None);
                return v;
            });
            method(link, "__sheetText", [this, elementThis](CallInfo& c) {
                const ElementRare* r = elementThis(c).rareIfExists();
                return r && r->sheet ? str(r->sheet->source) : Value::null();
            });
        }
        {
            Value& style = iface("HTMLStyleElement", {"style"});
            reflectString(style, "media", "media");
            reflectString(style, "type", "type");
            reflectBool(style, "disabled", "disabled");
            // A sheet with insertRule: rules go into the element's text (CSS-in-JS libraries add rules this way).
            accessor(style, "sheet", [this, elementThis](CallInfo& c) {
                Value self = c.thisValue();
                Value cached = self.get("__sheet");
                if (cached.isObject())
                    return cached;
                Value make = global.get("__makeStyleSheet");
                Value v = make.isFunction() ? make.call({self}) : Value::null();
                (void)elementThis;
                self.defineProperty("__sheet", v, script::PropertyFlags::None);
                return v;
            });
        }
        {
            Value& meta = iface("HTMLMetaElement", {"meta"});
            reflectString(meta, "name", "name");
            reflectString(meta, "content", "content");
            reflectString(meta, "httpEquiv", "http-equiv");
            reflectString(meta, "charset", "charset");
            Value& base = iface("HTMLBaseElement", {"base"});
            reflectUrl(base, "href", "href");
            reflectString(base, "target", "target");
            Value& title = iface("HTMLTitleElement", {"title"});
            accessor(title, "text", [this, elementThis](CallInfo& c) { return str(elementThis(c).textContent()); },
                     [elementThis](CallInfo& c) {
                         elementThis(c).setTextContent(c.arg(0).toString());
                         return Value::undefined();
                     });
        }
        {
            Value& iframe = iface("HTMLIFrameElement", {"iframe"});
            reflectUrl(iframe, "src", "src");
            reflectString(iframe, "srcdoc", "srcdoc");
            reflectString(iframe, "name", "name");
            reflectString(iframe, "allow", "allow");
            reflectString(iframe, "loading", "loading");
            reflectString(iframe, "referrerPolicy", "referrerpolicy");
            reflectString(iframe, "width", "width");
            reflectString(iframe, "height", "height");
            reflectBool(iframe, "allowFullscreen", "allowfullscreen");
            // The document of the frame, when it has the origin of this one (its wrapper is of the frame's realm).
            accessor(iframe, "contentDocument", [this, elementThis](CallInfo& c) -> Value {
                ScriptHost* f = frameHost(host.frameIdOf(elementThis(c)));
                Bindings* b = f ? f->scriptBindings() : nullptr;
                return b && b->impl().group == group ? b->impl().wrap(&f->document()) : Value::null();
            });
            accessor(iframe, "sandbox", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                auto* ref = new TokenListRef{Ref<Node>(&e), e.document().atoms().intern("sandbox")};
                Value v = ctx.native(&kTokenListKey, ref, finalizeTokenList, ref);
                v.setPrototype(tokenListProto);
                return v;
            }, [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                e.setAttribute(e.document().atoms().intern("sandbox"), c.arg(0).toString());
                return Value::undefined();
            });
        }
        {
            iface("HTMLCanvasElement", {"canvas"});  // its members: bindings_canvas.cpp and the prelude
        }
        {
            Value& tpl = iface("HTMLTemplateElement", {"template"});
            accessor(tpl, "content", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                ElementRare& r = e.rare();
                if (!r.templateContent) {
                    r.templateContent = Ref<DocumentFragment>(new DocumentFragment(&e.document()));
                    r.templateContent->ofTemplate = true;
                }
                return wrap(r.templateContent.get());
            });
        }
        {
            Value media;
            makeClass("HTMLMediaElement", media, htmlElementProto);
            for (const auto& [name, tag] : {std::pair<const char*, const char*>{"HTMLVideoElement", "video"}, {"HTMLAudioElement", "audio"}}) {
                Value& m = elementProtos[atoms.intern(tag).data()];
                makeClass(name, m, media);
            }
            reflectUrl(media, "src", "src");
            // The page has the state (ScriptHost::mediaInfo); the platform has the player.
            accessor(media, "currentSrc", [this, elementThis](CallInfo& c) { return str(host.mediaInfo(elementThis(c)).src); });
            reflectBool(media, "autoplay", "autoplay");
            reflectBool(media, "loop", "loop");
            reflectBool(media, "controls", "controls");
            reflectBool(media, "defaultMuted", "muted");
            reflectString(media, "preload", "preload");
            reflectString(media, "poster", "poster");
            for (const char* k : {"paused", "ended", "seeking"})
                accessor(media, k, [this, elementThis, k](CallInfo& c) {
                    const MediaInfo info = host.mediaInfo(elementThis(c));
                    return Value(k[0] == 'p' ? info.paused : k[0] == 'e' ? info.ended : info.seeking);
                });
            for (const char* k : {"duration", "readyState", "networkState", "__buffered"})
                accessor(media, k, [this, elementThis, k](CallInfo& c) {
                    const MediaInfo info = host.mediaInfo(elementThis(c));
                    return Value(k[0] == 'd' ? info.duration : k[0] == 'r' ? double(info.readyState) : k[0] == 'n' ? double(info.networkState) : info.buffered);
                });
            accessor(media, "currentTime", [this, elementThis](CallInfo& c) { return Value(host.mediaInfo(elementThis(c)).time); },
                     [this, elementThis](CallInfo& c) {
                         host.mediaSeek(elementThis(c), c.arg(0).toDouble());
                         return Value::undefined();
                     });
            // (volume, muted, playbackRate: one call sets the three.)
            auto mediaSetter = [this, elementThis](int which) -> script::NativeFunction {
                return [this, elementThis, which](CallInfo& c) -> Value {
                    Element& e = elementThis(c);
                    const MediaInfo info = host.mediaInfo(e);
                    const double v = which == 1 ? 0 : c.arg(0).toDouble();
                    if (which == 0 && (!(v >= 0) || v > 1))
                        throwDom("IndexSizeError", "The volume provided (" + formatNumber(v) + ") is outside the range [0, 1].");
                    host.mediaSet(e, which == 0 ? v : info.volume, which == 1 ? c.arg(0).toBool() : info.muted,
                                  which == 2 && std::isfinite(v) ? v : info.rate);
                    return Value::undefined();
                };
            };
            accessor(media, "volume", [this, elementThis](CallInfo& c) { return Value(host.mediaInfo(elementThis(c)).volume); }, mediaSetter(0));
            accessor(media, "muted", [this, elementThis](CallInfo& c) { return Value(host.mediaInfo(elementThis(c)).muted); }, mediaSetter(1));
            accessor(media, "playbackRate", [this, elementThis](CallInfo& c) { return Value(host.mediaInfo(elementThis(c)).rate); }, mediaSetter(2));
            accessor(media, "error", [this, elementThis](CallInfo& c) {
                const MediaInfo info = host.mediaInfo(elementThis(c));
                if (!info.error)
                    return Value::null();
                Value error = ctx.object();
                error.set("code", Value(double(info.error)));
                error.set("message", str("The media has no source that plays"));
                return error;
            });
            // (play() of the prelude makes the promise.)
            method(media, "__play", [this, elementThis](CallInfo& c) { return Value(host.mediaPlay(elementThis(c))); });
            method(media, "pause", [this, elementThis](CallInfo& c) {
                host.mediaPause(elementThis(c));
                return Value::undefined();
            });
            method(media, "load", [this, elementThis](CallInfo& c) {
                host.mediaLoad(elementThis(c));
                return Value::undefined();
            });
            method(media, "canPlayType", [this](CallInfo& c) { return str(host.mediaCanPlay(c.arg(0).toString())); }, 1);
            for (const char* k : {"videoWidth", "videoHeight"})
                accessor(elementProtos[atoms.intern("video").data()], k, [this, elementThis, k](CallInfo& c) {
                    const MediaInfo info = host.mediaInfo(elementThis(c));
                    return Value(double(k[5] == 'W' ? info.width : info.height));
                });
        }
        {
            Value& dialog = iface("HTMLDialogElement", {"dialog"});
            reflectBool(dialog, "open", "open");
            accessor(dialog, "returnValue", [this](CallInfo& c) {
                Value v = c.thisValue().get("__returnValue");
                return v.isString() ? v : str("");
            }, [](CallInfo& c) {
                Value self = c.thisValue();
                self.defineProperty("__returnValue", c.arg(0), script::PropertyFlags::Hidden);
                return Value::undefined();
            });
            auto show = [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::open, "");
                return Value::undefined();
            };
            method(dialog, "show", show);
            method(dialog, "showModal", show);
            method(dialog, "close", [this, elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                if (!e.hasAttribute(names::open))
                    return Value::undefined();
                if (c.size()) {
                    Value self = c.thisValue();
                    self.set("returnValue", c.arg(0));
                }
                e.removeAttribute(names::open);
                fire(e, "close");
                return Value::undefined();
            }, 0);
            Value& details = iface("HTMLDetailsElement", {"details"});
            reflectBool(details, "open", "open");
            reflectString(details, "name", "name");
        }
        {
            Value& table = iface("HTMLTableElement", {"table"});
            auto rowsOf = [](Element& t) {
                std::vector<Element*> out;
                for (Node* n = t.firstChild() ? t.traverseNext(&t) : nullptr; n; n = n->traverseNext(&t)) {
                    Element* e = toElement(n);
                    if (!e)
                        continue;
                    if (e->hasTag(names::table)) {
                        n = e;  // (rows of a nested table are not this table's)
                        Node* skip = n->traverseNextSkippingChildren(&t);
                        if (!skip)
                            break;
                        n = skip;
                        e = toElement(n);
                        if (!e)
                            continue;
                    }
                    if (e->hasTag(names::tr))
                        out.push_back(e);
                }
                return out;
            };
            accessor(table, "rows", [this, elementThis, rowsOf](CallInfo& c) { return array(rowsOf(elementThis(c))); });
            accessor(table, "tBodies", [this, elementThis](CallInfo& c) {
                std::vector<Element*> out;
                for (Node* n = elementThis(c).firstChild(); n; n = n->nextSibling())
                    if (Element* e = toElement(n); e && e->hasTag(names::tbody))
                        out.push_back(e);
                return array(out);
            });
            for (const auto& [prop, tag] : {std::pair<const char*, const char*>{"tHead", "thead"}, {"tFoot", "tfoot"}, {"caption", "caption"}}) {
                const Atom t = atoms.intern(tag);
                accessor(table, prop, [this, elementThis, t](CallInfo& c) {
                    for (Node* n = elementThis(c).firstChild(); n; n = n->nextSibling())
                        if (Element* e = toElement(n); e && e->hasTag(t))
                            return wrap(e);
                    return Value::null();
                });
            }
            method(table, "insertRow", [this, elementThis](CallInfo& c) {
                Element& t = elementThis(c);
                Element* parent = &t;
                for (Node* n = t.lastChild(); n; n = n->previousSibling())
                    if (Element* e = toElement(n); e && e->hasTag(names::tbody)) {
                        parent = e;
                        break;
                    }
                Element* row = t.document().createElement("tr");
                Value w = wrap(row);
                const int index = c.size() ? c.arg(0).toInt() : -1;
                Node* before = nullptr;
                if (index >= 0) {
                    int k = index;
                    for (Node* n = parent->firstChild(); n; n = n->nextSibling())
                        if (Element* e = toElement(n); e && e->hasTag(names::tr) && k-- == 0) {
                            before = n;
                            break;
                        }
                }
                parent->insertBefore(row, before);
                return w;
            }, 0);
            Value& row = iface("HTMLTableRowElement", {"tr"});
            accessor(row, "cells", [this, elementThis](CallInfo& c) {
                std::vector<Element*> out;
                for (Node* n = elementThis(c).firstChild(); n; n = n->nextSibling())
                    if (Element* e = toElement(n); e && (e->hasTag(names::td) || e->hasTag(names::th)))
                        out.push_back(e);
                return array(out);
            });
            accessor(row, "rowIndex", [elementThis](CallInfo& c) {
                Element& r = elementThis(c);
                Element* t = r.parentElement();
                while (t && !t->hasTag(names::table))
                    t = t->parentElement();
                if (!t)
                    return Value(-1);
                int i = 0;
                for (Node* n = t; n; n = n->traverseNext(t))
                    if (Element* e = toElement(n); e && e->hasTag(names::tr)) {
                        if (e == &r)
                            return Value(i);
                        ++i;
                    }
                return Value(-1);
            });
            method(row, "insertCell", [this, elementThis](CallInfo& c) {
                Element& r = elementThis(c);
                Element* cell = r.document().createElement("td");
                Value w = wrap(cell);
                const int index = c.size() ? c.arg(0).toInt() : -1;
                Node* before = index >= 0 ? r.childAt(std::uint32_t(index)) : nullptr;
                r.insertBefore(cell, before);
                return w;
            }, 0);
            Value& cell = iface("HTMLTableCellElement", {"td", "th"});
            reflectLong(cell, "colSpan", "colspan", 1);
            reflectLong(cell, "rowSpan", "rowspan", 1);
            reflectString(cell, "headers", "headers");
            reflectString(cell, "scope", "scope");
            accessor(cell, "cellIndex", [elementThis](CallInfo& c) {
                Element& e = elementThis(c);
                int i = 0;
                for (Node* n = e.parent() ? e.parent()->firstChild() : nullptr; n; n = n->nextSibling()) {
                    if (n == &e)
                        return Value(i);
                    if (Element* x = toElement(n); x && (x->hasTag(names::td) || x->hasTag(names::th)))
                        ++i;
                }
                return Value(-1);
            });
        }
        {
            Value& progress = iface("HTMLProgressElement", {"progress"});
            accessor(progress, "value", [elementThis](CallInfo& c) {
                double v = 0;
                parseHtmlFloat(elementThis(c).attribute(names::value), v);
                return Value(v);
            }, [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::value, formatNumber(c.arg(0).toDouble()));
                return Value::undefined();
            });
            accessor(progress, "max", [elementThis](CallInfo& c) {
                double v = 1;
                parseHtmlFloat(elementThis(c).attribute(names::max_attr), v);
                return Value(v);
            }, [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::max_attr, formatNumber(c.arg(0).toDouble()));
                return Value::undefined();
            });
            Value& meter = iface("HTMLMeterElement", {"meter"});
            accessor(meter, "value", [elementThis](CallInfo& c) {
                double v = 0;
                parseHtmlFloat(elementThis(c).attribute(names::value), v);
                return Value(v);
            }, [elementThis](CallInfo& c) {
                elementThis(c).setAttribute(names::value, formatNumber(c.arg(0).toDouble()));
                return Value::undefined();
            });
        }
        // Image(): an <img>.
        method(global, "Image", [this](CallInfo& c) {
            Element* e = host.document().createElement("img");
            Value w = wrap(e);
            if (c.size() > 0 && !c.arg(0).isUndefined())
                e->setAttribute(names::width, std::to_string(c.arg(0).toInt()));
            if (c.size() > 1 && !c.arg(1).isUndefined())
                e->setAttribute(names::height, std::to_string(c.arg(1).toInt()));
            return w;
        }, 0);
        global.get("Image").set("prototype", elementProtos[atoms.intern("img").data()]);
        global.get("Option").set("prototype", elementProtos[atoms.intern("option").data()]);
        method(global, "Audio", [this](CallInfo& c) {
            Element* e = host.document().createElement("audio");
            Value w = wrap(e);
            if (c.size() && c.arg(0).isString())
                e->setAttribute(names::src, c.arg(0).toString());
            return w;
        }, 0);
    }

    // ---------------------------------------------------------------------------------------- Document ---
    makeClass("Document", documentProto, nodeProto, [this](CallInfo&) -> Value {
        Document* d = new Document();
        d->url = Url::parse("about:blank");
        return wrap(d);
    });
    {
        Value htmlDocument;
        Value ctor = makeClass("HTMLDocument", htmlDocument, documentProto);
        (void)ctor;
        Value xml;
        makeClass("XMLDocument", xml, documentProto);
        Value& p = documentProto;
        parentNode(p);
        auto docThis = [this](CallInfo& c) -> Document& {
            Node* n = nodeOf(c.thisValue());
            if (!n || !n->isDocument())
                throwType("Illegal invocation");
            return static_cast<Document&>(*n);
        };
        accessor(p, "documentElement", [this, docThis](CallInfo& c) { return wrapOrNull(docThis(c).documentElement()); });
        accessor(p, "head", [this, docThis](CallInfo& c) { return wrapOrNull(docThis(c).head()); });
        accessor(p, "body", [this, docThis](CallInfo& c) { return wrapOrNull(docThis(c).body()); },
                 [this, docThis](CallInfo& c) {
                     Document& d = docThis(c);
                     Element* body = elementOf(c.arg(0));
                     Element* html = d.documentElement();
                     if (!body || !html)
                         throwDom("HierarchyRequestError", "The new body must be a body element.");
                     if (Element* old = d.body())
                         html->replaceChild(body, old);
                     else
                         html->appendChild(body);
                     return Value::undefined();
                 });
        accessor(p, "title", [this, docThis](CallInfo& c) { return str(docThis(c).title()); },
                 [this, docThis](CallInfo& c) {
                     Document& d = docThis(c);
                     d.setTitle(c.arg(0).toString());
                     if (&d == &host.document())
                         host.titleChanged();
                     return Value::undefined();
                 });
        accessor(p, "URL", [this, docThis](CallInfo& c) { return str(docThis(c).url.href()); });
        accessor(p, "documentURI", [this, docThis](CallInfo& c) { return str(docThis(c).url.href()); });
        accessor(p, "domain", [this, docThis](CallInfo& c) {
            return str(&docThis(c) == &host.document() ? originUrl().host : docThis(c).url.host);
        }, [](CallInfo&) { return Value::undefined(); });
        accessor(p, "origin", [this, docThis](CallInfo& c) { return str(docThis(c).url.origin()); });
        accessor(p, "referrer", [this, docThis](CallInfo& c) { return str(docThis(c).referrer); });
        accessor(p, "lastModified", [this, docThis](CallInfo& c) { return str(docThis(c).lastModified); });
        accessor(p, "cookie", [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            return str(d.url.isHttp() || d.url.scheme == "file" ? host.scriptCookies(d.url) : std::string());
        }, [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            host.setScriptCookie(d.url, c.arg(0).toString());
            return Value::undefined();
        });
        accessor(p, "readyState", [this, docThis](CallInfo& c) {
            switch (docThis(c).readyState) {
            case ReadyState::Loading: return str("loading");
            case ReadyState::Interactive: return str("interactive");
            default: return str("complete");
            }
        });
        for (const char* k : {"characterSet", "charset", "inputEncoding"})
            accessor(p, k, [this, docThis](CallInfo& c) { return str(docThis(c).characterSet); });
        accessor(p, "contentType", [this, docThis](CallInfo& c) { return str(docThis(c).contentType); });
        accessor(p, "compatMode", [this, docThis](CallInfo& c) { return str(docThis(c).quirksMode ? "BackCompat" : "CSS1Compat"); });
        accessor(p, "doctype", [this, docThis](CallInfo& c) {
            for (Node* n = docThis(c).firstChild(); n; n = n->nextSibling())
                if (n->nodeType() == NodeType::DocumentType)
                    return wrap(n);
            return Value::null();
        });
        accessor(p, "defaultView", [this, docThis](CallInfo& c) { return &docThis(c) == &host.document() ? global : Value::null(); });
        accessor(p, "location", [this, docThis](CallInfo& c) {
            return &docThis(c) == &host.document() ? global.get("location") : Value::null();
        }, [this](CallInfo& c) {
            global.get("location").set("href", c.arg(0));
            return Value::undefined();
        });
        accessor(p, "activeElement", [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            if (&d != &host.document())
                return Value::null();
            Element* f = host.focusedElement();
            return wrapOrNull(f ? f : d.body());
        });
        accessor(p, "scrollingElement", [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            return wrapOrNull(d.quirksMode ? d.body() : d.documentElement());
        });
        accessor(p, "currentScript", [this](CallInfo&) { return wrapOrNull(currentScript); });
        accessor(p, "hidden", [](CallInfo&) { return Value(false); });
        accessor(p, "visibilityState", [this](CallInfo&) { return str("visible"); });
        for (const char* name : {"fullscreenElement", "webkitFullscreenElement", "webkitCurrentFullScreenElement"})
            accessor(p, name, [this, docThis](CallInfo& c) {
                return &docThis(c) == &host.document() ? wrapOrNull(host.fullscreenElement()) : Value::null();
            });
        for (const char* name : {"fullscreen", "webkitIsFullScreen"})
            accessor(p, name, [this, docThis](CallInfo& c) { return Value(&docThis(c) == &host.document() && host.fullscreenElement()); });
        for (const char* name : {"fullscreenEnabled", "webkitFullscreenEnabled"})
            accessor(p, name, [this, docThis](CallInfo& c) { return Value(&docThis(c) == &host.document() && host.fullscreenEnabled()); });
        for (const char* name : {"exitFullscreen", "webkitExitFullscreen", "webkitCancelFullScreen"})
            method(p, name, [this, docThis](CallInfo& c) {
                if (&docThis(c) != &host.document() || !host.fullscreenElement())
                    return ctx.rejectedPromise(str("The document is not full screen"));
                host.exitFullscreen();
                return ctx.resolvedPromise(Value::undefined());
            });
        accessor(p, "pointerLockElement", [](CallInfo&) { return Value::null(); });
        accessor(p, "designMode", [this](CallInfo&) { return str("off"); }, [](CallInfo&) { return Value::undefined(); });
        accessor(p, "dir", [this, docThis](CallInfo& c) {
            Element* html = docThis(c).documentElement();
            return str(html ? std::string(html->attribute(names::dir)) : std::string());
        });
        auto collection = [&](const char* prop, auto pick) {
            accessor(p, prop, [this, docThis, pick](CallInfo& c) {
                std::vector<Element*> out;
                Document& d = docThis(c);
                for (Node* n = &d; n; n = n->traverseNext())
                    if (Element* e = toElement(n); e && pick(*e))
                        out.push_back(e);
                return array(out, true);
            });
        };
        collection("images", [](Element& e) { return e.hasTag(names::img); });
        collection("forms", [](Element& e) { return e.hasTag(names::form); });
        collection("scripts", [](Element& e) { return e.hasTag(names::script); });
        collection("links", [](Element& e) { return (e.hasTag(names::a) || e.hasTag(e.document().atoms().intern("area"))) && e.hasAttribute(names::href); });
        collection("anchors", [](Element& e) { return e.hasTag(names::a) && e.hasAttribute(names::name); });
        collection("embeds", [](Element& e) { return e.hasTag(e.document().atoms().intern("embed")); });
        collection("plugins", [](Element& e) { return e.hasTag(e.document().atoms().intern("embed")); });
        accessor(p, "styleSheets", [this](CallInfo&) {
            Value a = ctx.array();
            std::vector<Element*> list;
            querySelectorAll(host.document(), "style, link[rel~=stylesheet]", list);
            for (Element* e : list) {
                Value s = wrap(e).get("sheet");
                if (s.isObject())
                    a.push(s);
            }
            a.setPrototype(styleSheetListProto);
            return a;
        });
        // (For document.fonts: the faces that the style sheets of the page declare.)
        method(p, "__fontFaces", [this](CallInfo&) {
            Value a = ctx.array();
            for (const std::string& entry : host.fontFaceKeys()) {
                // ("family|weight[i]|url", then the weight as text and the unicode-range, each after a new line.)
                const std::size_t line = entry.rfind('\n');
                const std::size_t weightAt = line == std::string::npos || line == 0 ? line : entry.rfind('\n', line - 1);
                const std::string key = entry.substr(0, weightAt);
                const std::size_t p1 = key.find('|'), p2 = key.find('|', p1 + 1);
                if (p2 == std::string::npos || weightAt == std::string::npos)
                    continue;
                const bool italic = key[p2 - 1] == 'i';
                Value face = ctx.object();
                face.set("family", str(key.substr(0, p1)));
                face.set("weight", str(entry.substr(weightAt + 1, line - weightAt - 1)));
                face.set("style", str(italic ? "italic" : "normal"));
                face.set("unicodeRange", str(entry.substr(line + 1)));
                a.push(face);
            }
            return a;
        });
        method(p, "__fontsPending", [this](CallInfo&) { return Value(double(host.fontsPending())); });
        accessor(p, "fonts", [this](CallInfo& c) {
            Value self = c.thisValue();
            Value cached = self.get("__fonts");
            if (cached.isObject())
                return cached;
            Value make = global.get("__makeFontFaceSet");
            Value v = make.isFunction() ? make.call({}) : Value::null();
            self.defineProperty("__fonts", v, script::PropertyFlags::None);
            return v;
        });
        Value implProto;
        makeClass("DOMImplementation", implProto, Value());
        {
            Value& impl = implProto;
            method(impl, "createHTMLDocument", [this](CallInfo& c) -> Value {
                Document* d = new Document();
                d->url = Url::parse("about:blank");
                Value w = wrap(d);
                HtmlParser parser(*d, false);
                parser.append("<!DOCTYPE html><html><head></head><body></body></html>");
                parser.finish();
                while (!parser.done())
                    parser.run();
                if (c.size() && !c.arg(0).isUndefined())
                    d->setTitle(c.arg(0).toString());
                return w;
            }, 0);
            method(impl, "createDocument", [this](CallInfo&) -> Value {
                Document* d = new Document();
                d->url = Url::parse("about:blank");
                d->contentType = "application/xml";
                return wrap(d);
            }, 0);
            method(impl, "createDocumentType", [this](CallInfo& c) -> Value {
                return wrap(new DocumentType(&host.document(), c.arg(0).toString()));
            }, 3);
            method(impl, "hasFeature", [](CallInfo&) -> Value { return Value(true); });
        }
        domImplementation = ctx.object();
        domImplementation.setPrototype(implProto);
        accessor(p, "implementation", [this](CallInfo&) { return domImplementation; });
        method(p, "getElementById", [this, docThis](CallInfo& c) {
            return wrapOrNull(docThis(c).getElementById(c.arg(0).toString()));
        }, 1);
        method(p, "getElementsByName", [this, docThis](CallInfo& c) {
            std::vector<Element*> out;
            elementsByName(docThis(c), c.arg(0).toString(), out);
            std::vector<Node*> nodes(out.begin(), out.end());
            return nodeList(nodes);
        }, 1);
        method(p, "createElement", [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            const std::string name = c.arg(0).toString();
            if (name.empty() || name.find_first_of(" \t\n\f\r<>/\"'=") != std::string::npos)
                throwDom("InvalidCharacterError", "'" + name + "' is not a valid name.");
            Element* e = d.createElement(name);
            if (c.arg(1).isObject() && c.arg(1).get("is").isString())
                e->setAttribute(d.atoms().intern("is"), c.arg(1).get("is").toString());
            Value w = wrap(e);
            upgrade(*e);
            return wrap(e);
        }, 1);
        method(p, "createElementNS", [this, docThis](CallInfo& c) {
            Document& d = docThis(c);
            const std::string uri = c.arg(0).isNull() ? std::string() : c.arg(0).toString();
            std::string name = c.arg(1).toString();
            if (const std::size_t colon = name.find(':'); colon != std::string::npos)
                name = name.substr(colon + 1);
            Namespace ns = Namespace::Html;
            if (uri == "http://www.w3.org/2000/svg")
                ns = Namespace::Svg;
            else if (uri == "http://www.w3.org/1998/Math/MathML")
                ns = Namespace::MathMl;
            Element* e = d.createElementNS(ns, name);
            Value w = wrap(e);
            if (ns == Namespace::Html)
                upgrade(*e);
            return wrap(e);
        }, 2);
        method(p, "createTextNode", [this, docThis](CallInfo& c) {
            return wrap(new Text(&docThis(c), c.arg(0).toString()));
        }, 1);
        method(p, "createComment", [this, docThis](CallInfo& c) {
            return wrap(new Comment(&docThis(c), c.arg(0).toString()));
        }, 1);
        method(p, "createCDATASection", [this, docThis](CallInfo& c) {
            return wrap(new Text(&docThis(c), c.arg(0).toString()));
        }, 1);
        method(p, "createProcessingInstruction", [this, docThis](CallInfo& c) {
            return wrap(new Comment(&docThis(c), "?" + c.arg(0).toString() + " " + c.arg(1).toString() + "?"));
        }, 2);
        method(p, "createDocumentFragment", [this, docThis](CallInfo& c) { return wrap(new DocumentFragment(&docThis(c))); });
        method(p, "createEvent", [this](CallInfo& c) {
            std::string kind = c.arg(0).toString();
            if (kind == "Events" || kind == "HTMLEvents" || kind == "SVGEvents")
                kind = "Event";
            else if (kind == "MouseEvents")
                kind = "MouseEvent";
            else if (kind == "UIEvents")
                kind = "UIEvent";
            else if (kind == "KeyEvents")
                kind = "KeyboardEvent";
            // (The interface as it was made: a page can put a function of its own at the name, one that calls createEvent.)
            Value ctor = eventCtors.get(kind);
            if (!ctor.isFunction())
                ctor = global.get(kind);
            if (!ctor.isFunction() || kind.find("Event") == std::string::npos)
                throwDom("NotSupportedError", "The event interface '" + c.arg(0).toString() + "' is not supported.");
            return ctor.construct({str("")});
        }, 1);
        method(p, "importNode", [this](CallInfo& c) {
            Node* n = nodeOf(c.arg(0));
            if (!n || n->isDocument())
                throwDom("NotSupportedError", "The node cannot be imported.");
            Node* copy = n->clone(c.arg(1).toBool(), &host.document());
            Value w = wrap(copy);
            upgradeTree(*copy);
            return w;
        }, 1);
        method(p, "adoptNode", [this](CallInfo& c) {
            Node* n = nodeOf(c.arg(0));
            if (!n || n->isDocument())
                throwDom("NotSupportedError", "The node cannot be adopted.");
            n->remove();
            if (&n->document() != &host.document())
                n->adoptInto(host.document());
            return c.arg(0);
        }, 1);
        method(p, "hasFocus", [](CallInfo&) { return Value(true); });
        method(p, "elementFromPoint", [this](CallInfo& c) {
            LayoutBox* root = host.updateLayout();
            if (!root)
                return Value::null();
            HitResult hit = hitTest(root, float(c.arg(0).toDouble()) + host.scrollX(), float(c.arg(1).toDouble()) + host.scrollY(), host.platform());
            return wrapOrNull(hit.element);
        }, 2);
        method(p, "elementsFromPoint", [this](CallInfo& c) {
            LayoutBox* root = host.updateLayout();
            Value a = ctx.array();
            if (!root)
                return a;
            HitResult hit = hitTest(root, float(c.arg(0).toDouble()) + host.scrollX(), float(c.arg(1).toDouble()) + host.scrollY(), host.platform());
            for (Element* e = hit.element; e; e = e->parentElement())
                a.push(wrap(e));
            return a;
        }, 2);
        method(p, "caretPositionFromPoint", [](CallInfo&) { return Value::null(); }, 2);
        method(p, "caretRangeFromPoint", [](CallInfo&) { return Value::null(); }, 2);
        method(p, "getSelection", [this](CallInfo&) { return global.get("getSelection").call({}); });
#if WEBKIT_WITH_CLIPBOARD
        method(p, "execCommand", [this](CallInfo& c) {
            const std::string name = asciiLower(c.arg(0).toString());
            return Value((name == "copy" || name == "cut") && host.copyCommand(name == "cut"));
        }, 1);
        method(p, "queryCommandSupported", [](CallInfo& c) {
            const std::string name = asciiLower(c.arg(0).toString());
            return Value(name == "copy" || name == "cut");
        }, 1);
#else
        method(p, "execCommand", [](CallInfo&) { return Value(false); }, 1);
        method(p, "queryCommandSupported", [](CallInfo&) { return Value(false); }, 1);
#endif
        // document.open() of a document that has loaded: the next write gives the document its new content.
        method(p, "open", [this, docThis](CallInfo& c) -> Value {
            Document& d = docThis(c);
            if (&d == &host.document() && d.readyState == ReadyState::Complete) {
                reopened = true;
                // The listeners of the document and of its window go (the nodes go with the next write).
                for (EventTarget* t : {static_cast<EventTarget*>(&d), static_cast<EventTarget*>(windowTarget)}) {
                    if (!t->hasListeners())
                        continue;
                    for (Listener& l : t->listeners()) {
                        if (l.removed)
                            continue;
                        l.removed = true;
                        self.releaseListener(*t, l);
                    }
                    if (!dispatching())
                        compactListeners(*t);
                }
            }
            return c.thisValue();
        }, 0);
        method(p, "close", [](CallInfo&) { return Value::undefined(); });
        // document.write: the markup goes after the running script (or at the end of the body).
        auto write = [this, docThis](CallInfo& c, bool newline) {
            Document& d = docThis(c);
            std::string html;
            for (std::size_t i = 0; i < c.size(); ++i)
                html += c.arg(i).toString();
            if (newline)
                html += '\n';
            const auto runScripts = [](DocumentFragment& fragment) {
                // A script of the markup runs when it goes into the document, as one that a script made.
                for (Node* n = fragment.firstChild(); n; n = n->traverseNext(&fragment))
                    if (Element* e = toElement(n); e && e->hasTag(names::script))
                        e->rare().parserInserted = false;
            };
            if (reopened && &d == &host.document() && d.documentElement()) {
                reopened = false;
                Ref<Element> root(d.documentElement());
                root->removeAllChildren();
                Ref<DocumentFragment> fragment(new DocumentFragment(&d));
                HtmlParser::parseFragment(html, *root, *fragment);
                runScripts(*fragment);
                while (Node* n = fragment->firstChild())
                    root->insertBefore(n, nullptr);
                return Value::undefined();
            }
            Element* script = &d == &host.document() ? currentScript : nullptr;
            Element* parent = script && script->parentElement() ? script->parentElement() : d.body();
            if (!parent)
                parent = d.documentElement();
            if (!parent)
                return Value::undefined();
            Ref<DocumentFragment> fragment(new DocumentFragment(&d));
            HtmlParser::parseFragment(html, *parent, *fragment);
            runScripts(*fragment);
            Node* before = script && script->parent() == parent ? script->nextSibling() : nullptr;
            while (Node* n = fragment->firstChild())
                parent->insertBefore(n, before);
            return Value::undefined();
        };
        method(p, "write", [write](CallInfo& c) { return write(c, false); }, 1);
        method(p, "writeln", [write](CallInfo& c) { return write(c, true); }, 1);
    }

    // ------------------------------------------------------------------------------- customElements ---
    {
        Value registry = ctx.object();
        Value ceProto = ctx.object();
        makeClass("CustomElementRegistry", ceProto, Value());
        registry.setPrototype(ceProto);
        method(registry, "define", [this](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            Value ctor = c.arg(1);
            if (!ctor.isFunction())
                throwType("customElements.define: the constructor is not a function");
            if (name.find('-') == std::string::npos || asciiLower(name) != name)
                throwDom("SyntaxError", "'" + name + "' is not a valid custom element name.");
            if (definitionNames.contains(name))
                throwDom("NotSupportedError", "'" + name + "' has already been defined.");
            CustomElementDefinition def;
            def.name = name;
            def.constructor = ctor;
            def.prototype = ctor.get("prototype");
            Value observed = ctor.get("observedAttributes");
            if (observed.isObject()) {
                const std::uint32_t n = observed.length();
                for (std::uint32_t i = 0; i < n; ++i)
                    def.observedAttributes.push_back(host.document().atoms().intern(observed.get(i).toString()));
            }
            const auto callback = [&](const char* member) {
                const Value f = def.prototype.get(member);
                return f.isFunction() ? f : Value::null();
            };
            def.connected = callback("connectedCallback");
            def.disconnected = callback("disconnectedCallback");
            def.attributeChanged = callback("attributeChangedCallback");
            definitions.push_back(std::move(def));
            definitionNames.emplace(definitions.back().name, &definitions.back());
            // Elements of that name already in the document.
            std::vector<Ref<Element>> list;
            Document& d = host.document();
            for (Node* n = &d; n; n = n->traverseNextShadowIncluding(nullptr))
                if (Element* e = toElement(n); e && e->localName().view() == name)
                    list.emplace_back(e);
            for (const Ref<Element>& e : list)
                react(*e);
            auto it = whenDefined.find(name);
            if (it != whenDefined.end()) {
                for (Value& promise : it->second)
                    ctx.resolvePromise(promise, ctor);
                whenDefined.erase(it);
            }
            return Value::undefined();
        }, 2);
        method(registry, "get", [this](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            if (const auto it = definitionNames.find(name); it != definitionNames.end())
                return it->second->constructor;
            return Value::undefined();
        }, 1);
        method(registry, "getName", [this](CallInfo& c) {
            for (const CustomElementDefinition& d : definitions)
                if (d.constructor.sameReference(c.arg(0)))
                    return str(d.name);
            return Value::null();
        }, 1);
        method(registry, "whenDefined", [this](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            if (const auto it = definitionNames.find(name); it != definitionNames.end())
                return ctx.resolvedPromise(it->second->constructor);
            Value promise = ctx.newPromise();
            whenDefined[name].push_back(promise);
            return promise;
        }, 1);
        method(registry, "upgrade", [this](CallInfo& c) {
            if (Node* root = nodeOf(c.arg(0)))
                upgradeTree(*root);
            return Value::undefined();
        }, 1);
        global.defineProperty("customElements", registry, script::PropertyFlags::Hidden);
    }

    // The event handler properties ("onclick") of elements, the document and the window. The prelude makes their
    // accessors, over __handlerGet(target, type, ofWindow) and __handlerSet(target, type, value, ofWindow), from
    // __handlerNames: [the types of all, of the window only, of the document only].
    {
        static const char* const kHandlers[] = {
            "abort", "animationend", "animationiteration", "animationstart", "auxclick", "beforeinput", "blur",
            "cancel", "change", "click", "close", "contextmenu", "copy", "cut", "dblclick", "drag", "dragend",
            "dragenter", "dragleave", "dragover", "dragstart", "drop", "error", "focus", "focusin", "focusout",
            "input", "invalid", "keydown", "keypress", "keyup", "load", "loadend", "loadstart", "mousedown",
            "mouseenter", "mouseleave", "mousemove", "mouseout", "mouseover", "mouseup", "paste", "pointercancel",
            "pointerdown", "pointerenter", "pointerleave", "pointermove", "pointerout", "pointerover", "pointerup",
            "progress", "reset", "resize", "scroll", "scrollend", "select", "selectionchange", "submit", "toggle",
            "transitionend", "wheel",
            "canplay", "canplaythrough", "durationchange", "emptied", "ended", "loadeddata", "loadedmetadata",
            "pause", "play", "playing", "ratechange", "seeked", "seeking", "stalled", "suspend", "timeupdate", "volumechange",
            "waiting",
        };
        static const char* const kWindowOnly[] = {"beforeunload", "hashchange", "message", "offline", "online",
                                                  "pagehide", "pageshow", "popstate", "storage", "unload",
                                                  "unhandledrejection", "rejectionhandled"};
        static const char* const kDocumentOnly[] = {"readystatechange", "visibilitychange", "DOMContentLoaded"};
        auto list = [this](const auto& types) {
            Value a = ctx.array();
            for (const char* t : types)
                a.push(str(t));
            return a;
        };
        global.defineProperty("__handlerNames", ctx.array({list(kHandlers), list(kWindowOnly), list(kDocumentOnly)}),
                              script::PropertyFlags::Hidden);
        auto targetIn = [this](CallInfo& c, std::size_t ofWindow) {
            return c.arg(ofWindow).toBool() ? static_cast<EventTarget*>(windowTarget) : targetOf(c.arg(0));
        };
        method(global, "__handlerGet", [this, targetIn](CallInfo& c) {
            EventTarget* target = targetIn(c, 2);
            return target ? attributeHandler(*target, host.document().atoms().intern(c.arg(1).toString())) : Value::null();
        }, 3);
        method(global, "__handlerSet", [this, targetIn](CallInfo& c) {
            if (EventTarget* target = targetIn(c, 3))
                setAttributeHandler(*target, host.document().atoms().intern(c.arg(1).toString()),
                                    c.arg(2).isFunction() ? c.arg(2) : Value::null());
            return Value::undefined();
        }, 4);
    }

    // The document's wrapper: the getter keeps it (and through it, the tree's wrappers). As in the browsers, window has
    // its own getter, which scripts can read and call.
    Value docWrapper = wrap(&doc);
    // (A worker's global lets it go after the prelude.)
    global.defineAccessor("document", ctx.function("document", [docWrapper](CallInfo&) { return docWrapper; }), Value::undefined(),
                          host.isWorker() ? script::PropertyFlags::Enumerable | script::PropertyFlags::Configurable
                                          : script::PropertyFlags::Enumerable);
}

}  // namespace webkit
