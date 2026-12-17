// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/flat_tree.hpp"

namespace webkit {

namespace {

/// The first slot of `name` in the shadow tree `shadow`.
Element* firstSlot(DocumentFragment& shadow, std::string_view name)
{
    for (Node* n = shadow.firstChild(); n; n = n->traverseNext(&shadow))
        if (Element* e = toElement(n); e && e->hasTag(names::slot) && e->attribute(names::name) == name)
            return e;
    return nullptr;
}

}  // namespace

std::string_view slotNameOf(const Node& node)
{
    const Element* e = toElement(&node);
    return e ? e->attribute(names::slot) : std::string_view();
}

Element* assignedSlot(const Node& node)
{
    const Element* host = toElement(node.parent());
    DocumentFragment* shadow = host ? host->shadowRoot() : nullptr;
    if (!shadow || !(node.isElement() || node.isText()))
        return nullptr;
    return firstSlot(*shadow, slotNameOf(node));
}

Element* slotHost(const Element& slot)
{
    Node* root = const_cast<Element&>(slot).root();
    if (!root->isShadowRoot())
        return nullptr;
    auto* shadow = static_cast<DocumentFragment*>(root);
    return firstSlot(*shadow, slot.attribute(names::name)) == &slot ? shadow->host() : nullptr;
}

}  // namespace webkit
