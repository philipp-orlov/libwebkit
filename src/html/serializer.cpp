// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "html/serializer.hpp"

#include "dom/rare.hpp"

namespace webkit {

namespace {

void escape(std::string_view s, bool attribute, std::string& out)
{
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '&')
            out += "&amp;";
        else if (c == '\xC2' && i + 1 < s.size() && s[i + 1] == '\xA0') {
            out += "&nbsp;";
            ++i;
        } else if (attribute && c == '"')
            out += "&quot;";
        else if (!attribute && c == '<')
            out += "&lt;";
        else if (!attribute && c == '>')
            out += "&gt;";
        else
            out += c;
    }
}

bool isRawTextParent(const Node* parent)
{
    const Element* e = toElement(parent);
    if (!e || !e->isHtml())
        return false;
    using namespace names;
    Atom n = e->localName();
    return n == style || n == script || n == xmp || n == iframe || n == noembed || n == noframes || n == plaintext ||
           n == noscript;
}

}  // namespace

void serializeNode(const Node& node, std::string& out)
{
    switch (node.nodeType()) {
    case NodeType::Element: {
        const auto& e = static_cast<const Element&>(node);
        out += '<';
        out += e.localName().view();
        for (const Attribute& a : e.attributes()) {
            out += ' ';
            out += a.name.view();
            out += "=\"";
            escape(a.value.view(), true, out);
            out += '"';
        }
        out += '>';
        if (e.isHtml() && isVoidElement(e.localName()))
            return;
        if (e.hasTag(names::template_) && e.rareIfExists() && e.rareIfExists()->templateContent)
            serializeChildren(*e.rareIfExists()->templateContent, out);
        else
            serializeChildren(e, out);
        out += "</";
        out += e.localName().view();
        out += '>';
        return;
    }
    case NodeType::Text: {
        std::string_view data = static_cast<const Text&>(node).data();
        if (isRawTextParent(node.parent()))
            out += data;
        else
            escape(data, false, out);
        return;
    }
    case NodeType::Comment:
        out += "<!--";
        out += static_cast<const Comment&>(node).data();
        out += "-->";
        return;
    case NodeType::DocumentType:
        out += "<!DOCTYPE ";
        out += static_cast<const DocumentType&>(node).name();
        out += '>';
        return;
    case NodeType::Document:
    case NodeType::DocumentFragment:
        serializeChildren(node, out);
        return;
    }
}

void serializeChildren(const Node& node, std::string& out)
{
    for (const Node* c = node.firstChild(); c; c = c->nextSibling())
        serializeNode(*c, out);
}

std::string innerHtml(const Node& node)
{
    std::string out;
    if (const Element* e = toElement(&node); e && e->hasTag(names::template_) && e->rareIfExists() &&
                                             e->rareIfExists()->templateContent)
        serializeChildren(*e->rareIfExists()->templateContent, out);
    else
        serializeChildren(node, out);
    return out;
}

std::string outerHtml(const Node& node)
{
    std::string out;
    serializeNode(node, out);
    return out;
}

}  // namespace webkit
