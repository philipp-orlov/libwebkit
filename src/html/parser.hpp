// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The HTML tree builder: the insertion modes of the HTML standard, the adoption agency for misnested formatting
// tags, foster parenting in tables, foreign content (SVG and MathML), templates, and fragments (innerHTML).
//
// The parser stops at every </script> and hands the script element to the caller, which runs it (or fetches it) and
// then calls run() again. Text that the script writes (document.write) goes in at the cursor.
#pragma once

#include <functional>
#include <string_view>
#include <vector>

#include "dom/document.hpp"
#include "html/tokenizer.hpp"

namespace webkit {

class HtmlParser
{
public:
    explicit HtmlParser(Document& doc, bool scripting = true);
    ~HtmlParser();

    void append(std::string_view text) { tokenizer_.append(text); }
    void finish() { tokenizer_.finish(); }
    void insertAtCursor(std::string_view text) { tokenizer_.insertAtCursor(text); }

    /// Build the tree from the input it has. Returns a script element that must run before the parser goes on, or
    /// null when the input is used up.
    Element* run();
    bool done() const { return done_; }

    /// Called when an element is popped off the stack of open elements: <style> has its text, <title> its title.
    std::function<void(Element&)> onElementClosed;

    /// Parse `html` as the children of `context` (innerHTML, insertAdjacentHTML) and put them into `into`.
    static void parseFragment(std::string_view html, Element& context, Node& into);

private:
    enum class Mode : std::uint8_t
    {
        Initial,
        BeforeHtml,
        BeforeHead,
        InHead,
        AfterHead,
        InBody,
        Text,
        InTable,
        InTableText,
        InCaption,
        InColumnGroup,
        InTableBody,
        InRow,
        InCell,
        InSelect,
        InSelectInTable,
        InTemplate,
        AfterBody,
        InFrameset,
        AfterFrameset,
        AfterAfterBody,
    };

    void process(HtmlToken& t);
    void processInMode(Mode mode, HtmlToken& t);
    bool inForeignContent(const HtmlToken& t) const;
    void processForeign(HtmlToken& t);

    void initial(HtmlToken& t);
    void beforeHtml(HtmlToken& t);
    void beforeHead(HtmlToken& t);
    void inHead(HtmlToken& t);
    void afterHead(HtmlToken& t);
    void inBody(HtmlToken& t);
    void text(HtmlToken& t);
    void inTable(HtmlToken& t);
    void inTableText(HtmlToken& t);
    void inCaption(HtmlToken& t);
    void inColumnGroup(HtmlToken& t);
    void inTableBody(HtmlToken& t);
    void inRow(HtmlToken& t);
    void inCell(HtmlToken& t);
    void inSelect(HtmlToken& t);
    void inTemplate(HtmlToken& t);
    void afterBody(HtmlToken& t);
    void inFrameset(HtmlToken& t);

    // The tree.
    Element* current() const { return open_.empty() ? nullptr : open_.back().get(); }
    Element* adjustedCurrent() const;
    Element* createElement(const HtmlToken& t, Namespace ns);
    Element* insertElement(const HtmlToken& t, Namespace ns = Namespace::Html);
    Element* insertElementNamed(Atom name);
    void insertCharacters(std::string_view text);
    void insertComment(const std::string& data, Node* parent = nullptr);
    void insertAtAppropriatePlace(Node* node, Node* overrideTarget = nullptr);
    void pop();
    void popUntil(Atom name);
    void attachDeclarativeShadow(Element& tmpl);
    void popUntilOneOf(std::initializer_list<Atom> names);
    void remove(Element* e);
    bool inScope(Atom name, int kind) const;
    bool elementInScope(Element* e, int kind) const;
    bool hasOpen(Atom name) const;
    void generateImpliedEndTags(Atom except = Atom());
    void generateAllImpliedEndTags();
    void closePElement();
    void resetInsertionMode();
    void clearStackBackTo(std::initializer_list<Atom> names);
    void startRawText(const HtmlToken& t, HtmlTokenizer::Mode mode);

    // Formatting elements.
    void pushFormatting(Element* e);
    void reconstructFormatting();
    void clearFormattingToMarker();
    bool adoptionAgency(Atom name);
    void anyOtherEndTag(Atom name);
    int formattingIndex(Element* e) const;
    int openIndex(Element* e) const;

    Atom atom(std::string_view name) { return doc_.atoms().intern(name); }

    Document& doc_;
    HtmlTokenizer tokenizer_;
    HtmlToken token_;
    std::vector<Ref<Element>> open_;
    std::vector<Ref<Element>> formatting_;  // null: a marker
    std::vector<Mode> templateModes_;
    Ref<Element> head_;
    Ref<Element> form_;
    Mode mode_ = Mode::Initial;
    Mode originalMode_ = Mode::InBody;
    bool scripting_;
    bool framesetOk_ = true;
    bool fosterParenting_ = false;
    bool done_ = false;
    bool ignoreNextNewline_ = false;
    std::string pendingTableText_;
    bool pendingTableTextDirty_ = false;
    Ref<Element> pendingScript_;
    // Fragments.
    Ref<Element> context_;
    Node* fragmentRoot_ = nullptr;
};

}  // namespace webkit
