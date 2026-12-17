// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The flat tree: the tree that is shown. A shadow host shows its shadow tree in place of its children. A slot in a
// shadow tree shows the children of the host that are assigned to it, or its own children when none are.
#pragma once

#include <string_view>

#include "dom/node.hpp"

namespace webkit {

/// The name of the slot that takes `node`, a child of a host: its slot attribute (text and others: "", the default).
std::string_view slotNameOf(const Node& node);

/// The slot that shows `node`, a child of a shadow host; null when no slot takes it.
Element* assignedSlot(const Node& node);

/// The host of the shadow tree of `slot`, when the slot takes the host's children of its name (only the first slot of
/// a name in the tree does); else null.
Element* slotHost(const Element& slot);

/// Calls `f(child)` for each child of `node` in the flat tree.
template <class F>
void forEachFlatChild(Node& node, F&& f)
{
    if (const Element* e = toElement(&node)) {
        if (DocumentFragment* shadow = e->shadowRoot()) {
            for (Node* c = shadow->firstChild(); c; c = c->nextSibling())
                f(*c);
            return;
        }
        if (e->hasTag(names::slot)) {
            if (Element* host = slotHost(*e)) {
                const std::string_view name = e->attribute(names::name);
                bool any = false;
                for (Node* c = host->firstChild(); c; c = c->nextSibling()) {
                    if ((c->isElement() || c->isText()) && slotNameOf(*c) == name) {
                        any = true;
                        f(*c);
                    }
                }
                if (any)
                    return;
            }
        }
    }
    for (Node* c = node.firstChild(); c; c = c->nextSibling())
        f(*c);
}

}  // namespace webkit
