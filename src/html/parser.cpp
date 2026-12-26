// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "html/parser.hpp"

#include <cstring>

#include "base/string.hpp"
#include "dom/rare.hpp"

namespace webkit {

using namespace names;

namespace {

enum Scope
{
    kDefault,
    kListItem,
    kButton,
    kTable,
    kSelect,
};

bool is(const Element* e, Atom name) { return e && e->localName() == name && e->isHtml(); }
bool isOneOf(const Element* e, std::initializer_list<Atom> list)
{
    if (!e || !e->isHtml())
        return false;
    for (Atom a : list)
        if (e->localName() == a)
            return true;
    return false;
}
bool nameIn(Atom n, std::initializer_list<Atom> list)
{
    for (Atom a : list)
        if (n == a)
            return true;
    return false;
}

bool isSpecial(const Element* e)
{
    if (!e)
        return false;
    if (e->ns() == Namespace::Svg) {
        std::string_view n = e->localName().view();
        return n == "foreignObject" || n == "desc" || n == "title";
    }
    if (e->ns() == Namespace::MathMl) {
        std::string_view n = e->localName().view();
        return n == "mi" || n == "mo" || n == "mn" || n == "ms" || n == "mtext" || n == "annotation-xml";
    }
    static const Atom* list[] = {
        &address, &applet, &area, &article, &aside, &base, &basefont, &bgsound, &blockquote, &body, &br, &button,
        &caption, &center, &col, &colgroup, &dd, &details, &dir, &div, &dl, &dt, &embed, &fieldset, &figcaption,
        &figure, &footer, &form, &frame, &frameset, &h1, &h2, &h3, &h4, &h5, &h6, &head, &header, &hgroup, &hr,
        &html, &iframe, &img, &input, &keygen, &li, &link, &listing, &main, &marquee, &menu, &meta, &nav, &noembed,
        &noframes, &noscript, &object, &ol, &p, &param, &plaintext, &pre, &script, &search, &section, &select,
        &source, &style, &summary, &table, &tbody, &td, &template_, &textarea, &tfoot, &th, &thead, &title, &tr,
        &track, &ul, &wbr, &xmp};
    for (const Atom* a : list)
        if (e->localName() == *a)
            return true;
    return false;
}

bool isFormattingTag(Atom n)
{
    return nameIn(n, {a, b, big, code, em, font, i, nobr, s, small, strike, strong, tt, u});
}

bool isHeading(Atom n) { return nameIn(n, {h1, h2, h3, h4, h5, h6}); }

bool isHtmlIntegrationPoint(const Element* e)
{
    if (e->ns() == Namespace::Svg) {
        std::string_view n = e->localName().view();
        return n == "foreignObject" || n == "desc" || n == "title";
    }
    if (e->ns() == Namespace::MathMl && e->localName().view() == "annotation-xml") {
        std::string_view enc = e->attribute(staticAtoms().intern("encoding"));
        return equalsIgnoringCase(enc, "text/html") || equalsIgnoringCase(enc, "application/xhtml+xml");
    }
    return false;
}

bool isMathMlTextIntegrationPoint(const Element* e)
{
    if (e->ns() != Namespace::MathMl)
        return false;
    std::string_view n = e->localName().view();
    return n == "mi" || n == "mo" || n == "mn" || n == "ms" || n == "mtext";
}

// SVG names whose case the tokenizer lowered.
const char* const kSvgTags[] = {"altGlyph", "altGlyphDef", "altGlyphItem", "animateColor", "animateMotion",
    "animateTransform", "clipPath", "feBlend", "feColorMatrix", "feComponentTransfer", "feComposite",
    "feConvolveMatrix", "feDiffuseLighting", "feDisplacementMap", "feDistantLight", "feDropShadow", "feFlood",
    "feFuncA", "feFuncB", "feFuncG", "feFuncR", "feGaussianBlur", "feImage", "feMerge", "feMergeNode",
    "feMorphology", "feOffset", "fePointLight", "feSpecularLighting", "feSpotLight", "feTile", "feTurbulence",
    "foreignObject", "glyphRef", "linearGradient", "radialGradient", "textPath"};
const char* const kSvgAttributes[] = {"attributeName", "attributeType", "baseFrequency", "baseProfile", "calcMode",
    "clipPathUnits", "diffuseConstant", "edgeMode", "filterUnits", "glyphRef", "gradientTransform", "gradientUnits",
    "kernelMatrix", "kernelUnitLength", "keyPoints", "keySplines", "keyTimes", "lengthAdjust", "limitingConeAngle",
    "markerHeight", "markerUnits", "markerWidth", "maskContentUnits", "maskUnits", "numOctaves", "pathLength",
    "patternContentUnits", "patternTransform", "patternUnits", "pointsAtX", "pointsAtY", "pointsAtZ",
    "preserveAlpha", "preserveAspectRatio", "primitiveUnits", "refX", "refY", "repeatCount", "repeatDur",
    "requiredExtensions", "requiredFeatures", "specularConstant", "specularExponent", "spreadMethod",
    "startOffset", "stdDeviation", "stitchTiles", "surfaceScale", "systemLanguage", "tableValues", "targetX",
    "targetY", "textLength", "viewBox", "viewTarget", "xChannelSelector", "yChannelSelector", "zoomAndPan"};

std::string adjustCase(const std::string& lower, const char* const* table, std::size_t count)
{
    for (std::size_t k = 0; k < count; ++k)
        if (equalsIgnoringCase(lower, table[k]))
            return table[k];
    return lower;
}

bool isAllSpace(std::string_view s)
{
    for (char c : s)
        if (!isAsciiSpace(c))
            return false;
    return true;
}

}  // namespace

HtmlParser::HtmlParser(Document& doc, bool scripting) : doc_(doc), scripting_(scripting) {}

HtmlParser::~HtmlParser() = default;

Element* HtmlParser::run()
{
    pendingScript_.reset();
    while (!done_) {
        if (tokenizer_.atEnd() && !tokenizer_.finished())
            return nullptr;
        tokenizer_.next(token_);
        process(token_);
        if (token_.type == HtmlToken::EndOfFile)
            done_ = true;
        if (pendingScript_)
            return pendingScript_.get();
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------------- the tree ---

Element* HtmlParser::adjustedCurrent() const
{
    if (context_ && open_.size() == 1)
        return context_.get();
    return current();
}

Element* HtmlParser::createElement(const HtmlToken& t, Namespace ns)
{
    std::string name = t.name;
    if (ns == Namespace::Svg)
        name = adjustCase(name, kSvgTags, sizeof(kSvgTags) / sizeof(*kSvgTags));
    auto* e = new Element(&doc_, atom(name), ns);
    for (std::uint32_t k = 0; k < t.attributeCount; ++k) {
        const auto& at = t.attributes[k];
        if (ns == Namespace::Svg)
            e->addParsedAttribute(atom(adjustCase(at.first, kSvgAttributes, sizeof(kSvgAttributes) / sizeof(*kSvgAttributes))),
                                  at.second);
        else if (ns == Namespace::MathMl && at.first == "definitionurl")
            e->addParsedAttribute(atom("definitionURL"), at.second);
        else
            e->addParsedAttribute(atom(at.first), at.second);
    }
    if (e->hasTag(template_)) {
        e->rare().templateContent = new DocumentFragment(&doc_);
        e->rare().templateContent->ofTemplate = true;
    }
    return e;
}

void HtmlParser::attachDeclarativeShadow(Element& tmpl)
{
    // <template shadowrootmode=open|closed>: its contents become the shadow tree of its parent.
    const std::string_view mode = tmpl.attribute(atom("shadowrootmode"));
    Element* host = toElement(tmpl.parent());
    if ((mode != "open" && mode != "closed") || !host || host->shadowRoot() || !tmpl.rareIfExists())
        return;
    DocumentFragment* shadow = host->attachShadow(mode == "open");
    Ref<DocumentFragment> content = tmpl.rare().templateContent;
    while (Node* c = content->firstChild())
        shadow->appendChild(c);
    tmpl.remove();
}

void HtmlParser::insertAtAppropriatePlace(Node* node, Node* overrideTarget)
{
    Node* target = overrideTarget ? overrideTarget : current();
    if (!target)
        target = fragmentRoot_ ? fragmentRoot_ : static_cast<Node*>(&doc_);
    Node* parent = target;
    Node* before = nullptr;
    if (fosterParenting_ && isOneOf(toElement(target), {table, tbody, tfoot, thead, tr})) {
        // Foster parenting: before the last table, or at the end of the element above it.
        Element* lastTemplate = nullptr;
        Element* lastTable = nullptr;
        int templateIndex = -1, tableIndex = -1;
        for (int k = int(open_.size()) - 1; k >= 0; --k) {
            if (!lastTemplate && is(open_[k].get(), template_)) {
                lastTemplate = open_[k].get();
                templateIndex = k;
            }
            if (!lastTable && is(open_[k].get(), table)) {
                lastTable = open_[k].get();
                tableIndex = k;
            }
        }
        if (lastTemplate && (!lastTable || templateIndex > tableIndex)) {
            parent = lastTemplate;
        } else if (!lastTable) {
            parent = open_.empty() ? static_cast<Node*>(&doc_) : open_[0].get();
        } else if (lastTable->parent()) {
            parent = lastTable->parent();
            before = lastTable;
        } else {
            parent = open_[tableIndex - 1].get();
        }
    }
    if (Element* e = toElement(parent); e && e->hasTag(template_) && e->rareIfExists() && e->rareIfExists()->templateContent)
        parent = e->rareIfExists()->templateContent.get();
    // Adjacent text merges into one node.
    if (node->isText()) {
        Node* prev = before ? before->previousSibling() : parent->lastChild();
        if (prev && prev->isText()) {
            auto* text = static_cast<Text*>(prev);
            const std::string oldValue(text->data());
            text->appendData(static_cast<Text*>(node)->data());
            doc_.characterDataChanged(*text, oldValue);
            Ref<Node> drop(node);
            return;
        }
    }
    parent->insertBefore(node, before);
}

Element* HtmlParser::insertElement(const HtmlToken& t, Namespace ns)
{
    Element* e = createElement(t, ns);
    Ref<Element> keep(e);  // a script that the insertion runs may remove it again; it stays open
    if (form_ && isOneOf(e, {button, fieldset, input, object, output, select, textarea, img}) && !hasOpen(template_))
        ;  // the form owner is found from the tree, so nothing is kept here
    insertAtAppropriatePlace(e);
    open_.emplace_back(e);
    return e;
}

Element* HtmlParser::insertElementNamed(Atom name)
{
    HtmlToken t;
    t.type = HtmlToken::StartTag;
    t.name = name.str();
    return insertElement(t);
}

void HtmlParser::insertCharacters(std::string_view text)
{
    if (text.empty())
        return;
    Node* target = current();
    if (!target && !fragmentRoot_)
        return;  // text before <html> is dropped (only white space reaches here)
    insertAtAppropriatePlace(new Text(&doc_, text));
}

void HtmlParser::insertComment(const std::string& data, Node* parent)
{
    auto* c = new Comment(&doc_, data);
    if (parent)
        parent->appendChild(c);
    else
        insertAtAppropriatePlace(c);
}

void HtmlParser::pop()
{
    Ref<Element> e = open_.back();
    open_.pop_back();
    if (onElementClosed)
        onElementClosed(*e);
}

void HtmlParser::popUntil(Atom name)
{
    while (!open_.empty()) {
        const bool last = is(current(), name);
        pop();
        if (last)
            break;
    }
}

void HtmlParser::popUntilOneOf(std::initializer_list<Atom> list)
{
    while (!open_.empty()) {
        const bool last = isOneOf(current(), list);
        pop();
        if (last)
            break;
    }
}

void HtmlParser::remove(Element* e)
{
    for (std::size_t k = open_.size(); k-- > 0;)
        if (open_[k].get() == e) {
            open_.erase(open_.begin() + long(k));
            return;
        }
}

int HtmlParser::openIndex(Element* e) const
{
    for (int k = int(open_.size()) - 1; k >= 0; --k)
        if (open_[k].get() == e)
            return k;
    return -1;
}

static bool isScopeBoundary(const Element* e, int kind)
{
    if (kind == kSelect)
        return !isOneOf(e, {optgroup, option});
    if (kind == kTable)
        return isOneOf(e, {html, table, template_});
    if (isOneOf(e, {applet, caption, html, table, td, th, marquee, object, template_}))
        return true;
    if (e->ns() != Namespace::Html && (isHtmlIntegrationPoint(e) || isMathMlTextIntegrationPoint(e)))
        return true;
    if (kind == kListItem && isOneOf(e, {ol, ul}))
        return true;
    if (kind == kButton && is(e, button))
        return true;
    return false;
}

bool HtmlParser::inScope(Atom name, int kind) const
{
    for (int k = int(open_.size()) - 1; k >= 0; --k) {
        const Element* e = open_[k].get();
        if (is(e, name))
            return true;
        if (isScopeBoundary(e, kind))
            return false;
    }
    return false;
}

bool HtmlParser::elementInScope(Element* target, int kind) const
{
    for (int k = int(open_.size()) - 1; k >= 0; --k) {
        const Element* e = open_[k].get();
        if (e == target)
            return true;
        if (isScopeBoundary(e, kind))
            return false;
    }
    return false;
}

bool HtmlParser::hasOpen(Atom name) const
{
    for (const auto& e : open_)
        if (is(e.get(), name))
            return true;
    return false;
}

void HtmlParser::generateImpliedEndTags(Atom except)
{
    while (isOneOf(current(), {dd, dt, li, optgroup, option, p, rp, rt}) && !is(current(), except))
        pop();
}

void HtmlParser::generateAllImpliedEndTags()
{
    while (isOneOf(current(), {caption, colgroup, dd, dt, li, optgroup, option, p, rp, rt, tbody, td, tfoot, th, thead, tr}))
        pop();
}

void HtmlParser::closePElement()
{
    generateImpliedEndTags(p);
    popUntil(p);
}

void HtmlParser::clearStackBackTo(std::initializer_list<Atom> list)
{
    while (!open_.empty() && !isOneOf(current(), list) && !is(current(), html))
        pop();
}

void HtmlParser::resetInsertionMode()
{
    for (int k = int(open_.size()) - 1; k >= 0; --k) {
        Element* node = open_[k].get();
        const bool last = k == 0;
        if (last && context_)
            node = context_.get();
        if (is(node, select)) {
            for (int j = k - 1; j > 0; --j) {
                if (is(open_[j].get(), template_))
                    break;
                if (is(open_[j].get(), table)) {
                    mode_ = Mode::InSelectInTable;
                    return;
                }
            }
            mode_ = Mode::InSelect;
            return;
        }
        if (isOneOf(node, {td, th}) && !last) {
            mode_ = Mode::InCell;
            return;
        }
        if (is(node, tr)) {
            mode_ = Mode::InRow;
            return;
        }
        if (isOneOf(node, {tbody, thead, tfoot})) {
            mode_ = Mode::InTableBody;
            return;
        }
        if (is(node, caption)) {
            mode_ = Mode::InCaption;
            return;
        }
        if (is(node, colgroup)) {
            mode_ = Mode::InColumnGroup;
            return;
        }
        if (is(node, table)) {
            mode_ = Mode::InTable;
            return;
        }
        if (is(node, template_)) {
            mode_ = templateModes_.empty() ? Mode::InBody : templateModes_.back();
            return;
        }
        if (is(node, head) && !last) {
            mode_ = Mode::InHead;
            return;
        }
        if (is(node, body)) {
            mode_ = Mode::InBody;
            return;
        }
        if (is(node, frameset)) {
            mode_ = Mode::InFrameset;
            return;
        }
        if (is(node, html)) {
            mode_ = head_ ? Mode::AfterHead : Mode::BeforeHead;
            return;
        }
        if (last) {
            mode_ = Mode::InBody;
            return;
        }
    }
    mode_ = Mode::InBody;
}

void HtmlParser::startRawText(const HtmlToken& t, HtmlTokenizer::Mode mode)
{
    insertElement(t);
    tokenizer_.setMode(mode, t.name);
    originalMode_ = mode_;
    mode_ = Mode::Text;
}

// ------------------------------------------------------------------------------------- formatting elements ---

int HtmlParser::formattingIndex(Element* e) const
{
    for (int k = int(formatting_.size()) - 1; k >= 0; --k)
        if (formatting_[k].get() == e)
            return k;
    return -1;
}

void HtmlParser::pushFormatting(Element* e)
{
    // The Noah's Ark clause: at most three equal elements after the last marker.
    int equal = 0, earliest = -1;
    for (int k = int(formatting_.size()) - 1; k >= 0; --k) {
        Element* f = formatting_[k].get();
        if (!f)
            break;
        if (f->localName() != e->localName() || f->ns() != e->ns() || f->attributes().size() != e->attributes().size())
            continue;
        bool same = true;
        for (const Attribute& at : f->attributes())
            if (e->attribute(at.name) != at.value.view() || !e->hasAttribute(at.name))
                same = false;
        if (same) {
            ++equal;
            earliest = k;
        }
    }
    if (equal >= 3)
        formatting_.erase(formatting_.begin() + earliest);
    formatting_.emplace_back(e);
}

void HtmlParser::reconstructFormatting()
{
    if (formatting_.empty())
        return;
    int k = int(formatting_.size()) - 1;
    if (!formatting_[k] || openIndex(formatting_[k].get()) >= 0)
        return;
    while (k > 0) {
        --k;
        if (!formatting_[k] || openIndex(formatting_[k].get()) >= 0) {
            ++k;
            break;
        }
    }
    for (; k < int(formatting_.size()); ++k) {
        Element* old = formatting_[k].get();
        Element* copy = static_cast<Element*>(old->clone(false));
        Ref<Element> keep(copy);
        insertAtAppropriatePlace(copy);
        open_.emplace_back(copy);
        formatting_[k] = copy;
    }
}

void HtmlParser::clearFormattingToMarker()
{
    while (!formatting_.empty()) {
        const bool marker = !formatting_.back();
        formatting_.pop_back();
        if (marker)
            break;
    }
}

bool HtmlParser::adoptionAgency(Atom subject)
{
    if (is(current(), subject) && formattingIndex(current()) < 0) {
        pop();
        return true;
    }
    for (int outer = 0; outer < 8; ++outer) {
        // The formatting element: the last one named `subject` after the last marker.
        int fi = -1;
        for (int k = int(formatting_.size()) - 1; k >= 0; --k) {
            if (!formatting_[k])
                break;
            if (is(formatting_[k].get(), subject)) {
                fi = k;
                break;
            }
        }
        if (fi < 0)
            return false;  // "any other end tag"
        Ref<Element> formatting = formatting_[fi];
        int oi = openIndex(formatting.get());
        if (oi < 0) {
            formatting_.erase(formatting_.begin() + fi);
            return true;
        }
        if (!elementInScope(formatting.get(), kDefault))
            return true;
        // The furthest block: the first special element below the formatting element.
        int fbi = -1;
        for (int k = oi + 1; k < int(open_.size()); ++k)
            if (isSpecial(open_[k].get())) {
                fbi = k;
                break;
            }
        if (fbi < 0) {
            while (open_.size() > std::size_t(oi))
                pop();
            formatting_.erase(formatting_.begin() + formattingIndex(formatting.get()));
            return true;
        }
        Ref<Element> commonAncestor = open_[oi - 1];
        Ref<Element> furthest = open_[fbi];
        int bookmark = formattingIndex(formatting.get());
        Ref<Element> node = furthest;
        Ref<Element> lastNode = furthest;
        int ni = fbi;
        for (int inner = 1;; ++inner) {
            --ni;
            node = open_[ni];
            if (node.get() == formatting.get())
                break;
            int nfi = formattingIndex(node.get());
            if (inner > 3 && nfi >= 0) {
                formatting_.erase(formatting_.begin() + nfi);
                if (nfi < bookmark)
                    --bookmark;
                nfi = -1;
            }
            if (nfi < 0) {
                open_.erase(open_.begin() + ni);
                continue;
            }
            Element* copy = static_cast<Element*>(node->clone(false));
            formatting_[nfi] = copy;
            open_[ni] = copy;
            node = copy;
            if (lastNode.get() == furthest.get())
                bookmark = nfi + 1;
            node->appendChild(lastNode.get());
            lastNode = node;
        }
        lastNode->remove();
        insertAtAppropriatePlace(lastNode.get(), commonAncestor.get());
        Element* copy = static_cast<Element*>(formatting->clone(false));
        Ref<Element> keep(copy);
        while (Node* c = furthest->firstChild())
            copy->appendChild(c);
        furthest->appendChild(copy);
        int old = formattingIndex(formatting.get());
        formatting_.erase(formatting_.begin() + old);
        if (old < bookmark)
            --bookmark;
        if (bookmark > int(formatting_.size()))
            bookmark = int(formatting_.size());
        formatting_.insert(formatting_.begin() + bookmark, Ref<Element>(copy));
        remove(formatting.get());
        int fpos = openIndex(furthest.get());
        open_.insert(open_.begin() + fpos + 1, Ref<Element>(copy));
    }
    return true;
}

void HtmlParser::anyOtherEndTag(Atom name)
{
    for (int k = int(open_.size()) - 1; k >= 0; --k) {
        Element* node = open_[k].get();
        if (is(node, name)) {
            generateImpliedEndTags(name);
            while (int(open_.size()) > k)
                pop();
            return;
        }
        if (isSpecial(node))
            return;
    }
}

// ------------------------------------------------------------------------------------------------- dispatch ---

bool HtmlParser::inForeignContent(const HtmlToken& t) const
{
    if (open_.empty() || t.type == HtmlToken::EndOfFile)
        return false;
    Element* node = adjustedCurrent();
    if (!node || node->isHtml())
        return false;
    if (isMathMlTextIntegrationPoint(node) && ((t.type == HtmlToken::StartTag && t.name != "mglyph" && t.name != "malignmark") ||
                                               t.type == HtmlToken::Character))
        return false;
    if (node->ns() == Namespace::MathMl && node->localName().view() == "annotation-xml" && t.type == HtmlToken::StartTag &&
        t.name == "svg")
        return false;
    if (isHtmlIntegrationPoint(node) && (t.type == HtmlToken::StartTag || t.type == HtmlToken::Character))
        return false;
    return true;
}

void HtmlParser::process(HtmlToken& t)
{
    if (ignoreNextNewline_) {
        ignoreNextNewline_ = false;
        if (t.type == HtmlToken::Character && !t.data.empty() && t.data[0] == '\n') {
            t.data.erase(0, 1);
            if (t.data.empty())
                return;
        }
    }
    if (inForeignContent(t))
        processForeign(t);
    else
        processInMode(mode_, t);
    Element* node = adjustedCurrent();
    tokenizer_.setAllowCdata(node && !node->isHtml());
}

void HtmlParser::processInMode(Mode mode, HtmlToken& t)
{
    switch (mode) {
    case Mode::Initial: initial(t); break;
    case Mode::BeforeHtml: beforeHtml(t); break;
    case Mode::BeforeHead: beforeHead(t); break;
    case Mode::InHead: inHead(t); break;
    case Mode::AfterHead: afterHead(t); break;
    case Mode::InBody: inBody(t); break;
    case Mode::Text: text(t); break;
    case Mode::InTable: inTable(t); break;
    case Mode::InTableText: inTableText(t); break;
    case Mode::InCaption: inCaption(t); break;
    case Mode::InColumnGroup: inColumnGroup(t); break;
    case Mode::InTableBody: inTableBody(t); break;
    case Mode::InRow: inRow(t); break;
    case Mode::InCell: inCell(t); break;
    case Mode::InSelect:
    case Mode::InSelectInTable: inSelect(t); break;
    case Mode::InTemplate: inTemplate(t); break;
    case Mode::AfterBody:
    case Mode::AfterAfterBody: afterBody(t); break;
    case Mode::InFrameset:
    case Mode::AfterFrameset: inFrameset(t); break;
    }
}

void HtmlParser::processForeign(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        if (!isAllSpace(t.data))
            framesetOk_ = false;
        insertCharacters(t.data);
        return;
    }
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    }
    if (t.type == HtmlToken::Doctype)
        return;
    if (t.type == HtmlToken::StartTag) {
        static const char* const breakout[] = {"b", "big", "blockquote", "body", "br", "center", "code", "dd", "div",
            "dl", "dt", "em", "embed", "h1", "h2", "h3", "h4", "h5", "h6", "head", "hr", "i", "img", "li", "listing",
            "menu", "meta", "nobr", "ol", "p", "pre", "ruby", "s", "small", "span", "strong", "strike", "sub", "sup",
            "table", "tt", "u", "ul", "var"};
        bool isBreakout = false;
        for (const char* b : breakout)
            if (t.name == b)
                isBreakout = true;
        if (t.name == "font") {
            for (std::uint32_t k = 0; k < t.attributeCount; ++k)
                if (t.attributes[k].first == "color" || t.attributes[k].first == "face" || t.attributes[k].first == "size")
                    isBreakout = true;
        }
        if (isBreakout && !context_) {
            while (!open_.empty() && !current()->isHtml() && !isMathMlTextIntegrationPoint(current()) &&
                   !isHtmlIntegrationPoint(current()))
                pop();
            processInMode(mode_, t);
            return;
        }
        const Namespace ns = adjustedCurrent()->ns();
        insertElement(t, ns);
        if (t.selfClosing)
            pop();
        return;
    }
    if (t.type == HtmlToken::EndTag) {
        if (t.name == "script" && is(current(), script)) {
            pop();
            return;
        }
        for (int k = int(open_.size()) - 1; k >= 0; --k) {
            Element* node = open_[k].get();
            if (node->isHtml()) {
                processInMode(mode_, t);
                return;
            }
            if (equalsIgnoringCase(node->localName().view(), t.name)) {
                while (int(open_.size()) > k)
                    pop();
                return;
            }
        }
    }
}

// ------------------------------------------------------------------------------------------- insertion modes ---

void HtmlParser::initial(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    }
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data, &doc_);
        return;
    }
    if (t.type == HtmlToken::Doctype) {
        doc_.appendChild(new DocumentType(&doc_, t.name));
        const std::string& pub = t.data;
        if (t.forceQuirks || t.name != "html" || startsWithIgnoringCase(pub, "-//w3c//dtd html 4.01 transitional") ||
            startsWithIgnoringCase(pub, "-//w3c//dtd html 3") || startsWithIgnoringCase(pub, "-//ietf//dtd html"))
            doc_.quirksMode = true;
        mode_ = Mode::BeforeHtml;
        return;
    }
    doc_.quirksMode = true;
    mode_ = Mode::BeforeHtml;
    beforeHtml(t);
}

void HtmlParser::beforeHtml(HtmlToken& t)
{
    if (t.type == HtmlToken::Doctype)
        return;
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data, &doc_);
        return;
    }
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    }
    if (t.type == HtmlToken::StartTag && t.name == "html") {
        Element* e = createElement(t, Namespace::Html);
        Ref<Element> keep(e);
        doc_.appendChild(e);
        open_.emplace_back(e);
        mode_ = Mode::BeforeHead;
        return;
    }
    if (t.type == HtmlToken::EndTag && t.name != "head" && t.name != "body" && t.name != "html" && t.name != "br")
        return;
    Element* e = new Element(&doc_, html);
    Ref<Element> keep(e);
    doc_.appendChild(e);
    open_.emplace_back(e);
    mode_ = Mode::BeforeHead;
    beforeHead(t);
}

void HtmlParser::beforeHead(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    }
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    }
    if (t.type == HtmlToken::Doctype)
        return;
    if (t.type == HtmlToken::StartTag && t.name == "html") {
        inBody(t);
        return;
    }
    if (t.type == HtmlToken::StartTag && t.name == "head") {
        head_ = insertElement(t);
        mode_ = Mode::InHead;
        return;
    }
    if (t.type == HtmlToken::EndTag && t.name != "head" && t.name != "body" && t.name != "html" && t.name != "br")
        return;
    head_ = insertElementNamed(head);
    mode_ = Mode::InHead;
    inHead(t);
}

void HtmlParser::inHead(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        insertCharacters(std::string_view(t.data).substr(0, k));
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    } else if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    } else if (t.type == HtmlToken::Doctype) {
        return;
    } else if (t.type == HtmlToken::StartTag) {
        const std::string& n = t.name;
        if (n == "html") {
            inBody(t);
            return;
        }
        if (n == "base" || n == "basefont" || n == "bgsound" || n == "link" || n == "meta") {
            insertElement(t);
            pop();
            return;
        }
        if (n == "title") {
            startRawText(t, HtmlTokenizer::Mode::RcData);
            return;
        }
        if ((n == "noscript" && scripting_) || n == "noframes" || n == "style") {
            startRawText(t, HtmlTokenizer::Mode::RawText);
            return;
        }
        if (n == "noscript") {
            insertElement(t);  // without scripting: its contents are parsed as in head
            return;
        }
        if (n == "script") {
            Element* e = createElement(t, Namespace::Html);
            e->rare().parserInserted = true;
            Ref<Element> keep(e);
            insertAtAppropriatePlace(e);
            open_.emplace_back(e);
            tokenizer_.setMode(HtmlTokenizer::Mode::ScriptData, "script");
            originalMode_ = mode_;
            mode_ = Mode::Text;
            return;
        }
        if (n == "template") {
            insertElement(t);
            formatting_.emplace_back();
            framesetOk_ = false;
            mode_ = Mode::InTemplate;
            templateModes_.push_back(Mode::InTemplate);
            return;
        }
        if (n == "head")
            return;
    } else if (t.type == HtmlToken::EndTag) {
        const std::string& n = t.name;
        if (n == "head" || (n == "noscript" && is(current(), noscript))) {
            pop();
            mode_ = n == "head" ? Mode::AfterHead : Mode::InHead;
            return;
        }
        if (n == "template") {
            if (!hasOpen(template_))
                return;
            generateAllImpliedEndTags();
            Ref<Element> closed;
            for (std::size_t k = open_.size(); k-- > 0 && !closed;)
                if (is(open_[k].get(), template_))
                    closed = open_[k].get();
            popUntil(template_);
            clearFormattingToMarker();
            if (!templateModes_.empty())
                templateModes_.pop_back();
            resetInsertionMode();
            if (closed && !fragmentRoot_)
                attachDeclarativeShadow(*closed);
            return;
        }
        if (n != "body" && n != "html" && n != "br")
            return;
    }
    if (is(current(), head))
        pop();
    else if (is(current(), noscript)) {
        pop();
        if (is(current(), head))
            pop();
    }
    mode_ = Mode::AfterHead;
    afterHead(t);
}

void HtmlParser::afterHead(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        insertCharacters(std::string_view(t.data).substr(0, k));
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    } else if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    } else if (t.type == HtmlToken::Doctype) {
        return;
    } else if (t.type == HtmlToken::StartTag) {
        const std::string& n = t.name;
        if (n == "html") {
            inBody(t);
            return;
        }
        if (n == "body") {
            insertElement(t);
            framesetOk_ = false;
            mode_ = Mode::InBody;
            return;
        }
        if (n == "frameset") {
            insertElement(t);
            mode_ = Mode::InFrameset;
            return;
        }
        if (n == "base" || n == "basefont" || n == "bgsound" || n == "link" || n == "meta" || n == "noframes" ||
            n == "script" || n == "style" || n == "template" || n == "title") {
            if (head_)
                open_.push_back(head_);
            inHead(t);
            if (head_) {
                for (std::size_t k = open_.size(); k-- > 0;)
                    if (open_[k].get() == head_.get()) {
                        open_.erase(open_.begin() + long(k));
                        break;
                    }
            }
            return;
        }
        if (n == "head")
            return;
    } else if (t.type == HtmlToken::EndTag) {
        if (t.name == "template") {
            inHead(t);
            return;
        }
        if (t.name != "body" && t.name != "html" && t.name != "br")
            return;
    }
    insertElementNamed(body);
    mode_ = Mode::InBody;
    inBody(t);
}

void HtmlParser::inBody(HtmlToken& t)
{
    switch (t.type) {
    case HtmlToken::Character: {
        // NUL characters are dropped by the tokenizer.
        if (t.data.empty())
            return;
        reconstructFormatting();
        insertCharacters(t.data);
        if (!isAllSpace(t.data))
            framesetOk_ = false;
        return;
    }
    case HtmlToken::Comment:
        insertComment(t.data);
        return;
    case HtmlToken::Doctype:
        return;
    case HtmlToken::EndOfFile:
        if (!templateModes_.empty()) {
            inTemplate(t);
            return;
        }
        while (!open_.empty())
            pop();
        return;
    case HtmlToken::StartTag:
        break;
    case HtmlToken::EndTag: {
        const std::string& n = t.name;
        Atom name = atom(n);
        if (n == "template") {
            inHead(t);
            return;
        }
        if (n == "body" || n == "html") {
            if (!inScope(body, kDefault))
                return;
            mode_ = Mode::AfterBody;
            if (n == "html")
                afterBody(t);
            return;
        }
        if (nameIn(name, {address, article, aside, blockquote, button, center, details, dialog, dir, div, dl, fieldset,
                          figcaption, figure, footer, header, hgroup, listing, main, menu, nav, ol, pre, search, section,
                          summary, ul})) {
            if (!inScope(name, kDefault))
                return;
            generateImpliedEndTags();
            popUntil(name);
            return;
        }
        if (n == "form") {
            if (!hasOpen(template_)) {
                Ref<Element> node = form_;
                form_.reset();
                if (!node || !elementInScope(node.get(), kDefault))
                    return;
                generateImpliedEndTags();
                remove(node.get());
                if (onElementClosed)
                    onElementClosed(*node);
            } else {
                if (!inScope(form, kDefault))
                    return;
                generateImpliedEndTags();
                popUntil(form);
            }
            return;
        }
        if (n == "p") {
            if (!inScope(p, kButton))
                insertElementNamed(p);
            closePElement();
            return;
        }
        if (n == "li") {
            if (!inScope(li, kListItem))
                return;
            generateImpliedEndTags(li);
            popUntil(li);
            return;
        }
        if (n == "dd" || n == "dt") {
            if (!inScope(name, kDefault))
                return;
            generateImpliedEndTags(name);
            popUntil(name);
            return;
        }
        if (isHeading(name)) {
            if (!inScope(h1, kDefault) && !inScope(h2, kDefault) && !inScope(h3, kDefault) && !inScope(h4, kDefault) &&
                !inScope(h5, kDefault) && !inScope(h6, kDefault))
                return;
            generateImpliedEndTags();
            popUntilOneOf({h1, h2, h3, h4, h5, h6});
            return;
        }
        if (isFormattingTag(name)) {
            if (!adoptionAgency(name))
                anyOtherEndTag(name);
            return;
        }
        if (n == "applet" || n == "marquee" || n == "object") {
            if (!inScope(name, kDefault))
                return;
            generateImpliedEndTags();
            popUntil(name);
            clearFormattingToMarker();
            return;
        }
        if (n == "br") {
            t.type = HtmlToken::StartTag;
            t.attributeCount = 0;
            inBody(t);
            return;
        }
        anyOtherEndTag(name);
        return;
    }
    }

    // Start tags.
    const std::string& n = t.name;
    Atom name = atom(n);
    if (n == "html") {
        if (hasOpen(template_) || open_.empty())
            return;
        for (std::uint32_t k = 0; k < t.attributeCount; ++k)
            if (!open_[0]->hasAttribute(atom(t.attributes[k].first)))
                open_[0]->setAttribute(atom(t.attributes[k].first), t.attributes[k].second);
        return;
    }
    if (nameIn(name, {base, basefont, bgsound, link, meta, noframes, script, style, template_, title})) {
        inHead(t);
        return;
    }
    if (n == "body") {
        if (open_.size() < 2 || !is(open_[1].get(), body) || hasOpen(template_))
            return;
        framesetOk_ = false;
        for (std::uint32_t k = 0; k < t.attributeCount; ++k)
            if (!open_[1]->hasAttribute(atom(t.attributes[k].first)))
                open_[1]->setAttribute(atom(t.attributes[k].first), t.attributes[k].second);
        return;
    }
    if (n == "frameset") {
        if (!framesetOk_ || open_.size() < 2 || !is(open_[1].get(), body))
            return;
        open_[1]->remove();
        while (open_.size() > 1)
            pop();
        insertElement(t);
        mode_ = Mode::InFrameset;
        return;
    }
    if (nameIn(name, {address, article, aside, blockquote, center, details, dialog, dir, div, dl, fieldset, figcaption,
                      figure, footer, header, hgroup, main, menu, nav, ol, p, search, section, summary, ul})) {
        if (inScope(p, kButton))
            closePElement();
        insertElement(t);
        return;
    }
    if (isHeading(name)) {
        if (inScope(p, kButton))
            closePElement();
        if (isOneOf(current(), {h1, h2, h3, h4, h5, h6}))
            pop();
        insertElement(t);
        return;
    }
    if (n == "pre" || n == "listing") {
        if (inScope(p, kButton))
            closePElement();
        insertElement(t);
        ignoreNextNewline_ = true;
        framesetOk_ = false;
        return;
    }
    if (n == "form") {
        if (form_ && !hasOpen(template_))
            return;
        if (inScope(p, kButton))
            closePElement();
        Element* e = insertElement(t);
        if (!hasOpen(template_))
            form_ = e;
        return;
    }
    if (n == "li" || n == "dd" || n == "dt") {
        framesetOk_ = false;
        for (int k = int(open_.size()) - 1; k >= 0; --k) {
            Element* node = open_[k].get();
            if (n == "li" ? is(node, li) : isOneOf(node, {dd, dt})) {
                generateImpliedEndTags(node->localName());
                popUntil(node->localName());
                break;
            }
            if (isSpecial(node) && !isOneOf(node, {address, div, p}))
                break;
        }
        if (inScope(p, kButton))
            closePElement();
        insertElement(t);
        return;
    }
    if (n == "plaintext") {
        if (inScope(p, kButton))
            closePElement();
        insertElement(t);
        tokenizer_.setMode(HtmlTokenizer::Mode::PlainText);
        return;
    }
    if (n == "button") {
        if (inScope(button, kDefault)) {
            generateImpliedEndTags();
            popUntil(button);
        }
        reconstructFormatting();
        insertElement(t);
        framesetOk_ = false;
        return;
    }
    if (n == "a") {
        for (int k = int(formatting_.size()) - 1; k >= 0; --k) {
            if (!formatting_[k])
                break;
            if (is(formatting_[k].get(), a)) {
                Ref<Element> old = formatting_[k];
                adoptionAgency(a);
                int fi = formattingIndex(old.get());
                if (fi >= 0)
                    formatting_.erase(formatting_.begin() + fi);
                remove(old.get());
                break;
            }
        }
        reconstructFormatting();
        pushFormatting(insertElement(t));
        return;
    }
    if (isFormattingTag(name)) {
        if (n == "nobr") {
            reconstructFormatting();
            if (inScope(nobr, kDefault)) {
                adoptionAgency(nobr);
                reconstructFormatting();
            }
        } else {
            reconstructFormatting();
        }
        pushFormatting(insertElement(t));
        return;
    }
    if (n == "applet" || n == "marquee" || n == "object") {
        reconstructFormatting();
        insertElement(t);
        formatting_.emplace_back();
        framesetOk_ = false;
        return;
    }
    if (n == "table") {
        if (!doc_.quirksMode && inScope(p, kButton))
            closePElement();
        insertElement(t);
        framesetOk_ = false;
        mode_ = Mode::InTable;
        return;
    }
    if (nameIn(name, {area, br, embed, img, keygen, wbr})) {
        reconstructFormatting();
        insertElement(t);
        pop();
        framesetOk_ = false;
        return;
    }
    if (n == "image") {
        t.name = "img";
        inBody(t);
        return;
    }
    if (n == "input") {
        reconstructFormatting();
        insertElement(t);
        pop();
        bool hidden = false;
        for (std::uint32_t k = 0; k < t.attributeCount; ++k)
            if (t.attributes[k].first == "type" && equalsIgnoringCase(t.attributes[k].second, "hidden"))
                hidden = true;
        if (!hidden)
            framesetOk_ = false;
        return;
    }
    if (n == "param" || n == "source" || n == "track") {
        insertElement(t);
        pop();
        return;
    }
    if (n == "hr") {
        if (inScope(p, kButton))
            closePElement();
        insertElement(t);
        pop();
        framesetOk_ = false;
        return;
    }
    if (n == "textarea") {
        insertElement(t);
        ignoreNextNewline_ = true;
        tokenizer_.setMode(HtmlTokenizer::Mode::RcData, "textarea");
        originalMode_ = mode_;
        framesetOk_ = false;
        mode_ = Mode::Text;
        return;
    }
    if (n == "xmp") {
        if (inScope(p, kButton))
            closePElement();
        reconstructFormatting();
        framesetOk_ = false;
        startRawText(t, HtmlTokenizer::Mode::RawText);
        return;
    }
    if (n == "iframe" || n == "noembed" || (n == "noscript" && scripting_)) {
        if (n == "iframe")
            framesetOk_ = false;
        startRawText(t, HtmlTokenizer::Mode::RawText);
        return;
    }
    if (n == "select") {
        reconstructFormatting();
        insertElement(t);
        framesetOk_ = false;
        mode_ = (mode_ == Mode::InTable || mode_ == Mode::InCaption || mode_ == Mode::InTableBody || mode_ == Mode::InRow ||
                 mode_ == Mode::InCell)
                    ? Mode::InSelectInTable
                    : Mode::InSelect;
        return;
    }
    if (n == "optgroup" || n == "option") {
        if (is(current(), option))
            pop();
        reconstructFormatting();
        insertElement(t);
        return;
    }
    if (n == "rb" || n == "rtc" || n == "rp" || n == "rt") {
        if (inScope(ruby, kDefault))
            generateImpliedEndTags(n == "rt" || n == "rp" ? atom("rtc") : Atom());
        insertElement(t);
        return;
    }
    if (n == "math" || n == "svg") {
        reconstructFormatting();
        insertElement(t, n == "svg" ? Namespace::Svg : Namespace::MathMl);
        if (t.selfClosing)
            pop();
        return;
    }
    if (nameIn(name, {caption, col, colgroup, frame, head, tbody, td, tfoot, th, thead, tr}))
        return;
    reconstructFormatting();
    insertElement(t);
}

void HtmlParser::text(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        insertCharacters(t.data);
        return;
    }
    if (t.type == HtmlToken::EndOfFile) {
        pop();
        mode_ = originalMode_;
        processInMode(mode_, t);
        return;
    }
    if (t.type == HtmlToken::EndTag) {
        tokenizer_.setMode(HtmlTokenizer::Mode::Data);
        Ref<Element> e = current();
        pop();
        mode_ = originalMode_;
        if (is(e.get(), script) && !context_)
            pendingScript_ = e;
    }
}

void HtmlParser::inTable(HtmlToken& t)
{
    if (t.type == HtmlToken::Character && isOneOf(current(), {table, tbody, template_, tfoot, thead, tr})) {
        pendingTableText_.clear();
        originalMode_ = mode_;
        mode_ = Mode::InTableText;
        inTableText(t);
        return;
    }
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    }
    if (t.type == HtmlToken::Doctype)
        return;
    if (t.type == HtmlToken::StartTag) {
        const std::string& n = t.name;
        if (n == "caption") {
            clearStackBackTo({table, template_});
            formatting_.emplace_back();
            insertElement(t);
            mode_ = Mode::InCaption;
            return;
        }
        if (n == "colgroup") {
            clearStackBackTo({table, template_});
            insertElement(t);
            mode_ = Mode::InColumnGroup;
            return;
        }
        if (n == "col") {
            clearStackBackTo({table, template_});
            insertElementNamed(colgroup);
            mode_ = Mode::InColumnGroup;
            inColumnGroup(t);
            return;
        }
        if (n == "tbody" || n == "tfoot" || n == "thead") {
            clearStackBackTo({table, template_});
            insertElement(t);
            mode_ = Mode::InTableBody;
            return;
        }
        if (n == "td" || n == "th" || n == "tr") {
            clearStackBackTo({table, template_});
            insertElementNamed(tbody);
            mode_ = Mode::InTableBody;
            inTableBody(t);
            return;
        }
        if (n == "table") {
            if (!inScope(table, kTable))
                return;
            popUntil(table);
            resetInsertionMode();
            processInMode(mode_, t);
            return;
        }
        if (n == "style" || n == "script" || n == "template") {
            inHead(t);
            return;
        }
        if (n == "input") {
            bool hidden = false;
            for (std::uint32_t k = 0; k < t.attributeCount; ++k)
                if (t.attributes[k].first == "type" && equalsIgnoringCase(t.attributes[k].second, "hidden"))
                    hidden = true;
            if (hidden) {
                insertElement(t);
                pop();
                return;
            }
        }
        if (n == "form") {
            if (form_ || hasOpen(template_))
                return;
            form_ = insertElement(t);
            pop();
            return;
        }
    } else if (t.type == HtmlToken::EndTag) {
        const std::string& n = t.name;
        if (n == "table") {
            if (!inScope(table, kTable))
                return;
            popUntil(table);
            resetInsertionMode();
            return;
        }
        if (n == "body" || n == "caption" || n == "col" || n == "colgroup" || n == "html" || n == "tbody" || n == "td" ||
            n == "tfoot" || n == "th" || n == "thead" || n == "tr")
            return;
        if (n == "template") {
            inHead(t);
            return;
        }
    } else if (t.type == HtmlToken::EndOfFile) {
        inBody(t);
        return;
    }
    // Anything else goes in with foster parenting.
    fosterParenting_ = true;
    inBody(t);
    fosterParenting_ = false;
}

void HtmlParser::inTableText(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        pendingTableText_ += t.data;
        return;
    }
    if (!isAllSpace(pendingTableText_)) {
        fosterParenting_ = true;
        reconstructFormatting();
        insertCharacters(pendingTableText_);
        fosterParenting_ = false;
        framesetOk_ = false;
    } else {
        insertCharacters(pendingTableText_);
    }
    pendingTableText_.clear();
    mode_ = originalMode_;
    processInMode(mode_, t);
}

void HtmlParser::inCaption(HtmlToken& t)
{
    const bool endCaption = t.type == HtmlToken::EndTag && t.name == "caption";
    const bool closes = (t.type == HtmlToken::StartTag &&
                         (t.name == "caption" || t.name == "col" || t.name == "colgroup" || t.name == "tbody" ||
                          t.name == "td" || t.name == "tfoot" || t.name == "th" || t.name == "thead" || t.name == "tr")) ||
                        (t.type == HtmlToken::EndTag && t.name == "table");
    if (endCaption || closes) {
        if (!inScope(caption, kTable))
            return;
        generateImpliedEndTags();
        popUntil(caption);
        clearFormattingToMarker();
        mode_ = Mode::InTable;
        if (closes)
            inTable(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "body" || t.name == "col" || t.name == "colgroup" || t.name == "html" ||
                                        t.name == "tbody" || t.name == "td" || t.name == "tfoot" || t.name == "th" ||
                                        t.name == "thead" || t.name == "tr"))
        return;
    inBody(t);
}

void HtmlParser::inColumnGroup(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::size_t k = 0;
        while (k < t.data.size() && isAsciiSpace(t.data[k]))
            ++k;
        insertCharacters(std::string_view(t.data).substr(0, k));
        t.data.erase(0, k);
        if (t.data.empty())
            return;
    } else if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    } else if (t.type == HtmlToken::StartTag && t.name == "col") {
        insertElement(t);
        pop();
        return;
    } else if (t.type == HtmlToken::StartTag && t.name == "template") {
        inHead(t);
        return;
    } else if (t.type == HtmlToken::EndTag && t.name == "colgroup") {
        if (is(current(), colgroup)) {
            pop();
            mode_ = Mode::InTable;
        }
        return;
    } else if (t.type == HtmlToken::EndTag && t.name == "col") {
        return;
    } else if (t.type == HtmlToken::EndOfFile) {
        inBody(t);
        return;
    }
    if (!is(current(), colgroup))
        return;
    pop();
    mode_ = Mode::InTable;
    inTable(t);
}

void HtmlParser::inTableBody(HtmlToken& t)
{
    if (t.type == HtmlToken::StartTag && t.name == "tr") {
        clearStackBackTo({tbody, tfoot, thead, template_});
        insertElement(t);
        mode_ = Mode::InRow;
        return;
    }
    if (t.type == HtmlToken::StartTag && (t.name == "th" || t.name == "td")) {
        clearStackBackTo({tbody, tfoot, thead, template_});
        insertElementNamed(tr);
        mode_ = Mode::InRow;
        inRow(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "tbody" || t.name == "tfoot" || t.name == "thead")) {
        if (!inScope(atom(t.name), kTable))
            return;
        clearStackBackTo({tbody, tfoot, thead, template_});
        pop();
        mode_ = Mode::InTable;
        return;
    }
    if ((t.type == HtmlToken::StartTag && (t.name == "caption" || t.name == "col" || t.name == "colgroup" ||
                                           t.name == "tbody" || t.name == "tfoot" || t.name == "thead")) ||
        (t.type == HtmlToken::EndTag && t.name == "table")) {
        if (!inScope(tbody, kTable) && !inScope(thead, kTable) && !inScope(tfoot, kTable))
            return;
        clearStackBackTo({tbody, tfoot, thead, template_});
        pop();
        mode_ = Mode::InTable;
        inTable(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "body" || t.name == "caption" || t.name == "col" ||
                                        t.name == "colgroup" || t.name == "html" || t.name == "td" || t.name == "th" ||
                                        t.name == "tr"))
        return;
    inTable(t);
}

void HtmlParser::inRow(HtmlToken& t)
{
    if (t.type == HtmlToken::StartTag && (t.name == "th" || t.name == "td")) {
        clearStackBackTo({tr, template_});
        insertElement(t);
        mode_ = Mode::InCell;
        formatting_.emplace_back();
        return;
    }
    if (t.type == HtmlToken::EndTag && t.name == "tr") {
        if (!inScope(tr, kTable))
            return;
        clearStackBackTo({tr, template_});
        pop();
        mode_ = Mode::InTableBody;
        return;
    }
    if ((t.type == HtmlToken::StartTag && (t.name == "caption" || t.name == "col" || t.name == "colgroup" ||
                                           t.name == "tbody" || t.name == "tfoot" || t.name == "thead" || t.name == "tr")) ||
        (t.type == HtmlToken::EndTag && t.name == "table")) {
        if (!inScope(tr, kTable))
            return;
        clearStackBackTo({tr, template_});
        pop();
        mode_ = Mode::InTableBody;
        inTableBody(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "tbody" || t.name == "tfoot" || t.name == "thead")) {
        if (!inScope(atom(t.name), kTable) || !inScope(tr, kTable))
            return;
        clearStackBackTo({tr, template_});
        pop();
        mode_ = Mode::InTableBody;
        inTableBody(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "body" || t.name == "caption" || t.name == "col" ||
                                        t.name == "colgroup" || t.name == "html" || t.name == "td" || t.name == "th"))
        return;
    inTable(t);
}

void HtmlParser::inCell(HtmlToken& t)
{
    auto closeCell = [&] {
        generateImpliedEndTags();
        popUntilOneOf({td, th});
        clearFormattingToMarker();
        mode_ = Mode::InRow;
    };
    if (t.type == HtmlToken::EndTag && (t.name == "td" || t.name == "th")) {
        if (!inScope(atom(t.name), kTable))
            return;
        closeCell();
        return;
    }
    if (t.type == HtmlToken::StartTag && (t.name == "caption" || t.name == "col" || t.name == "colgroup" ||
                                          t.name == "tbody" || t.name == "td" || t.name == "tfoot" || t.name == "th" ||
                                          t.name == "thead" || t.name == "tr")) {
        if (!inScope(td, kTable) && !inScope(th, kTable))
            return;
        closeCell();
        inRow(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && (t.name == "body" || t.name == "caption" || t.name == "col" ||
                                        t.name == "colgroup" || t.name == "html"))
        return;
    if (t.type == HtmlToken::EndTag && (t.name == "table" || t.name == "tbody" || t.name == "tfoot" ||
                                        t.name == "thead" || t.name == "tr")) {
        if (!inScope(atom(t.name), kTable))
            return;
        closeCell();
        inRow(t);
        return;
    }
    inBody(t);
}

void HtmlParser::inSelect(HtmlToken& t)
{
    if (mode_ == Mode::InSelectInTable) {
        const bool tableTag = t.name == "caption" || t.name == "table" || t.name == "tbody" || t.name == "tfoot" ||
                              t.name == "thead" || t.name == "tr" || t.name == "td" || t.name == "th";
        if (t.type == HtmlToken::StartTag && tableTag) {
            popUntil(select);
            resetInsertionMode();
            processInMode(mode_, t);
            return;
        }
        if (t.type == HtmlToken::EndTag && tableTag) {
            if (!inScope(atom(t.name), kTable))
                return;
            popUntil(select);
            resetInsertionMode();
            processInMode(mode_, t);
            return;
        }
    }
    switch (t.type) {
    case HtmlToken::Character:
        insertCharacters(t.data);
        return;
    case HtmlToken::Comment:
        insertComment(t.data);
        return;
    case HtmlToken::Doctype:
        return;
    case HtmlToken::EndOfFile:
        inBody(t);
        return;
    case HtmlToken::StartTag:
        if (t.name == "html") {
            inBody(t);
        } else if (t.name == "option") {
            if (is(current(), option))
                pop();
            insertElement(t);
        } else if (t.name == "optgroup") {
            if (is(current(), option))
                pop();
            if (is(current(), optgroup))
                pop();
            insertElement(t);
        } else if (t.name == "hr") {
            if (is(current(), option))
                pop();
            if (is(current(), optgroup))
                pop();
            insertElement(t);
            pop();
        } else if (t.name == "select") {
            if (inScope(select, kSelect)) {
                popUntil(select);
                resetInsertionMode();
            }
        } else if (t.name == "input" || t.name == "keygen" || t.name == "textarea") {
            if (!inScope(select, kSelect))
                return;
            popUntil(select);
            resetInsertionMode();
            processInMode(mode_, t);
        } else if (t.name == "script" || t.name == "template") {
            inHead(t);
        }
        return;
    case HtmlToken::EndTag:
        if (t.name == "optgroup") {
            if (is(current(), option) && open_.size() > 1 && is(open_[open_.size() - 2].get(), optgroup))
                pop();
            if (is(current(), optgroup))
                pop();
        } else if (t.name == "option") {
            if (is(current(), option))
                pop();
        } else if (t.name == "select") {
            if (!inScope(select, kSelect))
                return;
            popUntil(select);
            resetInsertionMode();
        } else if (t.name == "template") {
            inHead(t);
        }
        return;
    }
}

void HtmlParser::inTemplate(HtmlToken& t)
{
    if (t.type == HtmlToken::Character || t.type == HtmlToken::Comment || t.type == HtmlToken::Doctype) {
        inBody(t);
        return;
    }
    if (t.type == HtmlToken::StartTag) {
        const std::string& n = t.name;
        if (n == "base" || n == "basefont" || n == "bgsound" || n == "link" || n == "meta" || n == "noframes" ||
            n == "script" || n == "style" || n == "template" || n == "title") {
            inHead(t);
            return;
        }
        Mode next = Mode::InBody;
        if (n == "caption" || n == "colgroup" || n == "tbody" || n == "tfoot" || n == "thead")
            next = Mode::InTable;
        else if (n == "col")
            next = Mode::InColumnGroup;
        else if (n == "tr")
            next = Mode::InTableBody;
        else if (n == "td" || n == "th")
            next = Mode::InRow;
        if (!templateModes_.empty())
            templateModes_.back() = next;
        mode_ = next;
        processInMode(mode_, t);
        return;
    }
    if (t.type == HtmlToken::EndTag) {
        if (t.name == "template")
            inHead(t);
        return;
    }
    // End of file.
    if (!hasOpen(template_))
        return;
    popUntil(template_);
    clearFormattingToMarker();
    if (!templateModes_.empty())
        templateModes_.pop_back();
    resetInsertionMode();
    processInMode(mode_, t);
}

void HtmlParser::afterBody(HtmlToken& t)
{
    if (t.type == HtmlToken::Character && isAllSpace(t.data)) {
        inBody(t);
        return;
    }
    if (t.type == HtmlToken::Comment) {
        if (mode_ == Mode::AfterAfterBody)
            insertComment(t.data, &doc_);
        else if (!open_.empty())
            insertComment(t.data, open_[0].get());
        return;
    }
    if (t.type == HtmlToken::Doctype)
        return;
    if (t.type == HtmlToken::StartTag && t.name == "html") {
        inBody(t);
        return;
    }
    if (t.type == HtmlToken::EndTag && t.name == "html") {
        mode_ = Mode::AfterAfterBody;
        return;
    }
    if (t.type == HtmlToken::EndOfFile) {
        while (!open_.empty())
            pop();
        return;
    }
    mode_ = Mode::InBody;
    inBody(t);
}

void HtmlParser::inFrameset(HtmlToken& t)
{
    if (t.type == HtmlToken::Character) {
        std::string spaces;
        for (char c : t.data)
            if (isAsciiSpace(c))
                spaces += c;
        insertCharacters(spaces);
        return;
    }
    if (t.type == HtmlToken::Comment) {
        insertComment(t.data);
        return;
    }
    if (t.type == HtmlToken::StartTag) {
        if (t.name == "frameset") {
            insertElement(t);
        } else if (t.name == "frame") {
            insertElement(t);
            pop();
        } else if (t.name == "noframes") {
            inHead(t);
        } else if (t.name == "html") {
            inBody(t);
        }
        return;
    }
    if (t.type == HtmlToken::EndTag && t.name == "frameset") {
        if (open_.size() > 1)
            pop();
        if (!is(current(), frameset))
            mode_ = Mode::AfterFrameset;
        return;
    }
    if (t.type == HtmlToken::EndOfFile) {
        while (!open_.empty())
            pop();
    }
}

// ------------------------------------------------------------------------------------------------ fragments ---

void HtmlParser::parseFragment(std::string_view html, Element& context, Node& into)
{
    Document& doc = context.document();
    HtmlParser parser(doc, true);
    parser.context_ = &context;
    // The fragment is built under a temporary <html> root, then moved.
    Ref<Element> root(new Element(&doc, names::html));
    parser.open_.emplace_back(root.get());
    parser.fragmentRoot_ = root.get();
    if (context.hasTag(names::template_)) {
        parser.templateModes_.push_back(Mode::InTemplate);
    }
    Atom n = context.localName();
    if (context.isHtml()) {
        if (n == names::title || n == names::textarea)
            parser.tokenizer_.setMode(HtmlTokenizer::Mode::RcData, n.view());
        else if (n == names::style || n == names::xmp || n == names::iframe || n == names::noembed || n == names::noframes)
            parser.tokenizer_.setMode(HtmlTokenizer::Mode::RawText, n.view());
        else if (n == names::script)
            parser.tokenizer_.setMode(HtmlTokenizer::Mode::ScriptData, "script");
        else if (n == names::plaintext)
            parser.tokenizer_.setMode(HtmlTokenizer::Mode::PlainText);
    }
    for (Node* a = &context; a; a = a->parent()) {
        if (Element* e = toElement(a); e && e->hasTag(names::form)) {
            parser.form_ = e;
            break;
        }
    }
    parser.resetInsertionMode();
    parser.mode_ = parser.mode_ == Mode::Text ? Mode::InBody : parser.mode_;
    parser.append(html);
    parser.finish();
    while (!parser.done())
        parser.run();
    while (Node* c = root->firstChild())
        into.appendChild(c);
}

}  // namespace webkit
