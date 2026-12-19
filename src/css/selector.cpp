// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/selector.hpp"

#include <algorithm>
#include <deque>

#include "base/string.hpp"
#include "dom/document.hpp"
#include "dom/rare.hpp"

namespace webkit::css {

namespace {


/// The ids, classes and tags of the compounds that must be ancestors of the subject (those to the left of
/// descendant and child combinators, up to the first sibling combinator).
void setAncestorHashes(Selector& s)
{
    int n = 0;
    for (int k = int(s.compounds.size()) - 1; k > 0 && n < 4; --k) {
        const Combinator c = s.compounds[std::size_t(k)].combinator;
        if (c != Combinator::Descendant && c != Combinator::Child)
            break;
        const Compound& ancestor = s.compounds[std::size_t(k - 1)];
        // A shadow host is matched apart (its compound is featureless to the tree's selectors).
        if (std::any_of(ancestor.simples.begin(), ancestor.simples.end(), [](const SimpleSelector& x) {
                return x.pseudo == Pseudo::Host || x.pseudo == Pseudo::HostContext || x.pseudo == Pseudo::Scope;
            }))
            break;
        for (const SimpleSelector& x : ancestor.simples) {
            if (n == 4)
                break;
            if (x.match == Match::Id)
                s.ancestorHashes[n++] = featureHash('#', x.name.view());
            else if (x.match == Match::Class)
                s.ancestorHashes[n++] = featureHash('.', x.name.view());
            else if (x.match == Match::Tag)
                s.ancestorHashes[n++] = featureHash('t', x.name.view());
        }
    }
}

class SelectorParser
{
public:
    /// `nesting`: how many functional pseudo-classes (:is(), :not(), ...) hold these tokens.
    SelectorParser(const Token* t, std::size_t n, AtomTable& atoms, int nesting = 0) : t_(t), n_(n), atoms_(atoms), nesting_(nesting) {}

    // forgiving: :is() and :where() drop the selectors they cannot read instead of failing.
    bool list(SelectorList& out, bool forgiving = false, bool relative = false)
    {
        while (true) {
            skipSpace();
            Selector s;
            std::size_t start = i_;
            bool ok = complex(s, relative);
            skipSpace();
            if (ok && (atEnd() || peek().type == TokenType::Comma)) {
                setAncestorHashes(s);
                out.push_back(std::move(s));
            } else if (forgiving) {
                // Skip to the next comma at this level.
                i_ = start;
                int depth = 0;
                while (!atEnd()) {
                    TokenType ty = peek().type;
                    if (ty == TokenType::Comma && depth == 0)
                        break;
                    if (ty == TokenType::Function || ty == TokenType::LeftParen || ty == TokenType::LeftBracket)
                        ++depth;
                    if (ty == TokenType::RightParen || ty == TokenType::RightBracket)
                        --depth;
                    ++i_;
                }
            } else {
                return false;
            }
            if (atEnd())
                return forgiving || !out.empty();
            ++i_;  // the comma
        }
    }

private:
    bool atEnd() const { return i_ >= n_; }
    const Token& peek(std::size_t k = 0) const
    {
        static const Token end;
        return i_ + k < n_ ? t_[i_ + k] : end;
    }
    void skipSpace()
    {
        while (!atEnd() && peek().type == TokenType::Whitespace)
            ++i_;
    }

    bool complex(Selector& s, bool relative)
    {
        Combinator pending = Combinator::None;
        if (relative) {
            skipSpace();
            pending = combinatorHere();
            if (pending == Combinator::None)
                pending = Combinator::Descendant;
            skipSpace();
            // A relative selector starts at the :has() subject, written as an implicit :scope.
            Compound scope;
            SimpleSelector sc;
            sc.match = Match::PseudoClass;
            sc.pseudo = Pseudo::Scope;
            scope.simples.push_back(sc);
            s.compounds.push_back(std::move(scope));
        }
        while (true) {
            Compound c;
            if (!compound(c, s))
                return false;
            c.combinator = s.compounds.empty() ? Combinator::None : pending;
            s.compounds.push_back(std::move(c));
            // A combinator, or the end.
            bool space = false;
            while (!atEnd() && peek().type == TokenType::Whitespace) {
                space = true;
                ++i_;
            }
            if (atEnd() || peek().type == TokenType::Comma || peek().type == TokenType::RightParen)
                return true;
            pending = combinatorHere();
            if (pending == Combinator::None) {
                if (!space)
                    return false;
                pending = Combinator::Descendant;
            }
            skipSpace();
        }
    }

    Combinator combinatorHere()
    {
        if (peek().type != TokenType::Delim)
            return Combinator::None;
        Combinator c = Combinator::None;
        switch (peek().delim) {
        case '>': c = Combinator::Child; break;
        case '+': c = Combinator::NextSibling; break;
        case '~': c = Combinator::SubsequentSibling; break;
        default: return Combinator::None;
        }
        ++i_;
        return c;
    }

    bool compound(Compound& c, Selector& s)
    {
        std::size_t start = i_;
        // A type selector or "*" (namespace prefixes are read and ignored).
        if (peek().type == TokenType::Ident || (peek().type == TokenType::Delim && peek().delim == '*')) {
            if (peek(1).type == TokenType::Delim && peek(1).delim == '|')
                i_ += 2;
        } else if (peek().type == TokenType::Delim && peek().delim == '|') {
            ++i_;
        }
        if (peek().type == TokenType::Ident) {
            SimpleSelector ss;
            ss.match = Match::Tag;
            ss.name = atoms_.internLower(peek().text);
            c.simples.push_back(ss);
            s.specificity += 1;
            ++i_;
        } else if (peek().type == TokenType::Delim && peek().delim == '*') {
            ++i_;
        }
        while (!atEnd()) {
            const Token& t = peek();
            if (t.type == TokenType::Hash) {
                if (!t.hashIsId)
                    return false;
                SimpleSelector ss;
                ss.match = Match::Id;
                ss.name = atoms_.intern(t.text);
                c.simples.push_back(ss);
                s.specificity += 1 << 20;
                ++i_;
            } else if (t.type == TokenType::Delim && t.delim == '.') {
                if (peek(1).type != TokenType::Ident)
                    return false;
                SimpleSelector ss;
                ss.match = Match::Class;
                ss.name = atoms_.intern(peek(1).text);
                c.simples.push_back(ss);
                s.specificity += 1 << 10;
                i_ += 2;
            } else if (t.type == TokenType::LeftBracket) {
                ++i_;
                if (!attribute(c))
                    return false;
                s.specificity += 1 << 10;
            } else if (t.type == TokenType::Colon) {
                ++i_;
                bool element = false;
                if (peek().type == TokenType::Colon) {
                    element = true;
                    ++i_;
                }
                if (!pseudo(c, s, element))
                    return false;
            } else {
                break;
            }
        }
        return i_ > start;
    }

    bool attribute(Compound& c)
    {
        skipSpace();
        if (peek().type == TokenType::Delim && peek().delim == '|')
            ++i_;
        if (peek().type != TokenType::Ident)
            return false;
        SimpleSelector ss;
        ss.name = atoms_.internLower(peek().text);
        ++i_;
        if (peek().type == TokenType::Delim && peek().delim == '|' && peek(1).type == TokenType::Ident) {
            ss.name = atoms_.internLower(peek(1).text);
            i_ += 2;
        }
        skipSpace();
        if (peek().type == TokenType::RightBracket) {
            ++i_;
            ss.match = Match::AttrExists;
            c.simples.push_back(std::move(ss));
            return true;
        }
        if (peek().type != TokenType::Delim)
            return false;
        char op = peek().delim;
        ++i_;
        if (op == '=') {
            ss.match = Match::AttrEquals;
        } else {
            if (peek().type != TokenType::Delim || peek().delim != '=')
                return false;
            ++i_;
            switch (op) {
            case '~': ss.match = Match::AttrIncludes; break;
            case '|': ss.match = Match::AttrDash; break;
            case '^': ss.match = Match::AttrPrefix; break;
            case '$': ss.match = Match::AttrSuffix; break;
            case '*': ss.match = Match::AttrSubstring; break;
            default: return false;
            }
        }
        skipSpace();
        if (peek().type != TokenType::Ident && peek().type != TokenType::String)
            return false;
        ss.value = std::string(peek().text);
        ++i_;
        skipSpace();
        if (peek().type == TokenType::Ident) {
            ss.caseInsensitive = equalsIgnoringCase(peek().text, "i");
            ++i_;
            skipSpace();
        }
        if (peek().type != TokenType::RightBracket)
            return false;
        ++i_;
        c.simples.push_back(std::move(ss));
        return true;
    }

    // Read "an+b" from the tokens up to the closing parenthesis or "of".
    bool nth(int& a, int& b)
    {
        skipSpace();
        std::string text;
        while (!atEnd() && peek().type != TokenType::RightParen &&
               !(peek().type == TokenType::Ident && equalsIgnoringCase(peek().text, "of"))) {
            const Token& t = peek();
            if (t.type == TokenType::Ident)
                text += asciiLower(t.text);
            else if (t.type == TokenType::Number)
                text += (t.number >= 0 && t.text.empty() && !text.empty() && text.back() != '-' && text.back() != '+' ? "+" : "") +
                        formatNumber(t.number);
            else if (t.type == TokenType::Dimension)
                text += formatNumber(t.number) + asciiLower(t.text);
            else if (t.type == TokenType::Delim)
                text += t.delim;
            else if (t.type != TokenType::Whitespace)
                return false;
            ++i_;
        }
        if (text == "odd") {
            a = 2, b = 1;
            return true;
        }
        if (text == "even") {
            a = 2, b = 0;
            return true;
        }
        std::size_t npos = text.find('n');
        if (npos == std::string::npos) {
            char* end = nullptr;
            b = int(std::strtol(text.c_str(), &end, 10));
            a = 0;
            return end && *end == 0 && !text.empty();
        }
        std::string as = text.substr(0, npos);
        a = as.empty() || as == "+" ? 1 : as == "-" ? -1 : std::atoi(as.c_str());
        std::string bs = text.substr(npos + 1);
        b = 0;
        if (!bs.empty()) {
            if (bs[0] != '+' && bs[0] != '-')
                return false;
            b = std::atoi(bs.c_str());
        }
        return true;
    }

    std::shared_ptr<SelectorList> argumentList(bool forgiving, bool relative)
    {
        // The tokens up to the matching parenthesis.
        std::size_t start = i_;
        int depth = 1;
        while (!atEnd()) {
            TokenType ty = peek().type;
            if (ty == TokenType::Function || ty == TokenType::LeftParen)
                ++depth;
            else if (ty == TokenType::RightParen && --depth == 0)
                break;
            ++i_;
        }
        auto list = std::make_shared<SelectorList>();
        SelectorParser inner(t_ + start, i_ - start, atoms_, nesting_ + 1);
        // (Deeper than kMaxNesting the selector is not valid: each level is a call of the parser.)
        bool ok = nesting_ < kMaxNesting && inner.list(*list, forgiving, relative);
        if (!atEnd())
            ++i_;
        if (!ok)
            return nullptr;
        return list;
    }

    bool pseudo(Compound& c, Selector& s, bool element)
    {
        const Token& t = peek();
        SimpleSelector ss;
        ss.match = Match::PseudoClass;
        if (t.type == TokenType::Ident) {
            std::string n = asciiLower(t.text);
            ++i_;
            struct Entry
            {
                const char* name;
                Pseudo pseudo;
            };
            static const Entry pseudoElements[] = {{"before", Pseudo::Before},       {"after", Pseudo::After},
                                                   {"marker", Pseudo::Marker},       {"placeholder", Pseudo::Placeholder},
                                                   {"selection", Pseudo::Selection}, {"first-line", Pseudo::FirstLine},
                                                   {"first-letter", Pseudo::FirstLetter}, {"backdrop", Pseudo::Backdrop},
                                                   {"-webkit-scrollbar", Pseudo::Scrollbar},
                                                   {"-webkit-scrollbar-thumb", Pseudo::ScrollbarThumb},
                                                   {"-webkit-scrollbar-track", Pseudo::ScrollbarTrack},
                                                   {"-webkit-scrollbar-corner", Pseudo::ScrollbarCorner},
                                                   {"-webkit-slider-thumb", Pseudo::SliderThumb},
                                                   {"-webkit-slider-runnable-track", Pseudo::SliderTrack},
                                                   {"-webkit-search-cancel-button", Pseudo::SearchCancel},
                                                   {"-webkit-search-decoration", Pseudo::SearchDecoration},
                                                   {"-webkit-inner-spin-button", Pseudo::SpinButton}};
            for (const Entry& e : pseudoElements) {
                if (n == e.name && (element || n == "before" || n == "after" || n == "first-line" || n == "first-letter")) {
                    s.pseudoElement = e.pseudo;
                    s.specificity += 1;
                    return true;
                }
            }
            if (element) {
                // An unknown pseudo-element (::-webkit-scrollbar, say) matches nothing.
                ss.pseudo = Pseudo::Never;
                c.simples.push_back(ss);
                return true;
            }
            static const Entry classes[] = {
                {"hover", Pseudo::Hover},           {"active", Pseudo::Active},
                {"focus", Pseudo::Focus},           {"focus-visible", Pseudo::FocusVisible},
                {"focus-within", Pseudo::FocusWithin}, {"visited", Pseudo::Visited},
                {"link", Pseudo::Link},             {"any-link", Pseudo::AnyLink},
                {"checked", Pseudo::Checked},       {"disabled", Pseudo::Disabled},
                {"enabled", Pseudo::Enabled},       {"required", Pseudo::Required},
                {"optional", Pseudo::Optional},     {"read-only", Pseudo::ReadOnly},
                {"read-write", Pseudo::ReadWrite},  {"placeholder-shown", Pseudo::PlaceholderShown},
                {"root", Pseudo::Root},             {"empty", Pseudo::Empty},
                {"first-child", Pseudo::FirstChild}, {"last-child", Pseudo::LastChild},
                {"only-child", Pseudo::OnlyChild},  {"first-of-type", Pseudo::FirstOfType},
                {"last-of-type", Pseudo::LastOfType}, {"only-of-type", Pseudo::OnlyOfType},
                {"target", Pseudo::Target},         {"scope", Pseudo::Scope},
                {"host", Pseudo::Host},
                {"defined", Pseudo::Defined},       {"default", Pseudo::Default},
                {"indeterminate", Pseudo::Indeterminate}, {"valid", Pseudo::Valid},
                {"invalid", Pseudo::Invalid},       {"open", Pseudo::Open},
                {"user-invalid", Pseudo::Never},    {"user-valid", Pseudo::Valid},
                {"autofill", Pseudo::Never},        {"-webkit-autofill", Pseudo::Never},
                {"fullscreen", Pseudo::Fullscreen},  {"-webkit-full-screen", Pseudo::Fullscreen},      {"modal", Pseudo::Never},
                {"popover-open", Pseudo::PopoverOpen},    {"in-range", Pseudo::Valid},
                {"out-of-range", Pseudo::Never},    {"playing", Pseudo::Never},
                {"paused", Pseudo::Never},
            };
            for (const Entry& e : classes) {
                if (n == e.name) {
                    ss.pseudo = e.pseudo;
                    c.simples.push_back(ss);
                    s.specificity += 1 << 10;
                    return true;
                }
            }
            // A vendor pseudo-class this engine lacks: matches nothing, keeps the rest of the list valid.
            if (!n.empty() && n[0] == '-') {
                ss.pseudo = Pseudo::Never;
                c.simples.push_back(ss);
                return true;
            }
            return false;
        }
        if (t.type != TokenType::Function)
            return false;
        std::string n = asciiLower(t.text);
        ++i_;
        if (element && n == "part") {
            // ::part(names): the names up to the parenthesis.
            bool ok = true;
            for (; !atEnd() && peek().type != TokenType::RightParen; ++i_) {
                if (peek().type == TokenType::Ident)
                    s.parts.emplace_back(peek().text);
                else
                    ok = ok && peek().type == TokenType::Whitespace;
            }
            if (!atEnd())
                ++i_;
            if (!ok || s.parts.empty())
                return false;
            s.pseudoElement = Pseudo::Part;
            s.specificity += 1;
            return true;
        }
        if (element) {
            // ::slotted(S); others match nothing.
            std::shared_ptr<SelectorList> arg = argumentList(false, false);
            if (n != "slotted") {
                ss.pseudo = Pseudo::Never;
                c.simples.push_back(ss);
                return true;
            }
            if (!arg)
                return false;
            s.pseudoElement = Pseudo::Slotted;
            s.slotted = arg;
            std::uint32_t most = 0;
            for (const Selector& inner : *arg)
                most = std::max(most, inner.specificity);
            s.specificity += 1 + most;
            return true;
        }
        if (n == "host" || n == "host-context") {
            ss.pseudo = n == "host" ? Pseudo::Host : Pseudo::HostContext;
            ss.list = argumentList(false, false);
            if (!ss.list)
                return false;
            std::uint32_t most = 0;
            for (const Selector& inner : *ss.list)
                most = std::max(most, inner.specificity);
            s.specificity += (1 << 10) + most;
            c.simples.push_back(std::move(ss));
            return true;
        }
        if (n == "not" || n == "is" || n == "where" || n == "matches" || n == "-webkit-any" || n == "has") {
            ss.pseudo = n == "not" ? Pseudo::Not : n == "where" ? Pseudo::Where : n == "has" ? Pseudo::Has : Pseudo::Is;
            ss.list = argumentList(ss.pseudo == Pseudo::Is || ss.pseudo == Pseudo::Where, ss.pseudo == Pseudo::Has);
            if (!ss.list)
                return false;
            if (ss.pseudo != Pseudo::Where) {
                std::uint32_t most = 0;
                for (const Selector& inner : *ss.list)
                    most = std::max(most, inner.specificity);
                s.specificity += most;
            }
            c.simples.push_back(std::move(ss));
            return true;
        }
        if (n == "nth-child" || n == "nth-last-child" || n == "nth-of-type" || n == "nth-last-of-type") {
            ss.pseudo = n == "nth-child" ? Pseudo::NthChild : n == "nth-last-child" ? Pseudo::NthLastChild
                        : n == "nth-of-type" ? Pseudo::NthOfType : Pseudo::NthLastOfType;
            if (!nth(ss.a, ss.b))
                return false;
            s.specificity += 1 << 10;
            if (peek().type == TokenType::Ident && equalsIgnoringCase(peek().text, "of")) {
                ++i_;
                ss.list = argumentList(false, false);
                if (!ss.list)
                    return false;
            } else {
                if (peek().type != TokenType::RightParen)
                    return false;
                ++i_;
            }
            c.simples.push_back(std::move(ss));
            return true;
        }
        // Other functional pseudo-classes: :lang(), :dir(), :host(), ... read the argument.
        std::size_t start = i_;
        int depth = 1;
        while (!atEnd()) {
            TokenType ty = peek().type;
            if (ty == TokenType::Function || ty == TokenType::LeftParen)
                ++depth;
            else if (ty == TokenType::RightParen && --depth == 0)
                break;
            ++i_;
        }
        std::string arg;
        serializeTokens(t_ + start, i_ - start, arg);
        if (!atEnd())
            ++i_;
        if (n == "lang") {
            ss.pseudo = Pseudo::Lang;
            ss.value = asciiLower(trimSpace(arg));
        } else if (n == "dir") {
            ss.pseudo = trimSpace(arg) == "ltr" ? Pseudo::Where : Pseudo::Never;
            ss.list = std::make_shared<SelectorList>();
            if (ss.pseudo == Pseudo::Where)
                ss.list->emplace_back();
            if (ss.pseudo == Pseudo::Where)
                ss.list->back().compounds.emplace_back();
        } else {
            ss.pseudo = Pseudo::Never;
        }
        s.specificity += 1 << 10;
        c.simples.push_back(std::move(ss));
        return true;
    }

    const Token* t_;
    std::size_t n_;
    std::size_t i_ = 0;
    AtomTable& atoms_;
    int nesting_;
    static constexpr int kMaxNesting = 32;
};

// ----------------------------------------------------------------------------------------------- matching ---

bool isLink(const Element& e)
{
    return (e.hasTag(names::a) || e.hasTag(names::area) || e.hasTag(names::link)) && e.hasAttribute(names::href);
}

bool isFormControl(const Element& e)
{
    using namespace names;
    return e.hasTag(input) || e.hasTag(button) || e.hasTag(select) || e.hasTag(textarea) || e.hasTag(option) ||
           e.hasTag(optgroup) || e.hasTag(fieldset);
}

bool isDisabled(const Element& e)
{
    if (!isFormControl(e))
        return false;
    if (e.hasAttribute(names::disabled))
        return true;
    for (Element* p = e.parentElement(); p; p = p->parentElement())
        if (p->hasTag(names::fieldset) && p->hasAttribute(names::disabled))
            return true;
    return false;
}

bool isChecked(const Element& e)
{
    if (e.hasTag(names::input)) {
        std::string_view type = e.attribute(names::type);
        if (!equalsIgnoringCase(type, "checkbox") && !equalsIgnoringCase(type, "radio"))
            return false;
        if (const ElementRare* r = e.rareIfExists(); r && r->checkedDirty)
            return r->checked;
        return e.hasAttribute(names::checked);
    }
    if (e.hasTag(names::option)) {
        if (optionSelected(e))
            return true;
    }
    return (e.state() & StateChecked) != 0;
}

bool isTextField(const Element& e)
{
    if (e.hasTag(names::textarea))
        return true;
    if (!e.hasTag(names::input))
        return false;
    std::string_view t = e.attribute(names::type);
    return t.empty() || equalsIgnoringCase(t, "text") || equalsIgnoringCase(t, "search") || equalsIgnoringCase(t, "email") ||
           equalsIgnoringCase(t, "url") || equalsIgnoringCase(t, "tel") || equalsIgnoringCase(t, "password") ||
           equalsIgnoringCase(t, "number");
}

std::string_view controlValue(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->valueDirty)
        return r->value.view();
    return e.attribute(names::value);
}

bool nthMatches(int a, int b, int index)  // index from 1
{
    if (a == 0)
        return index == b;
    int diff = index - b;
    return diff % a == 0 && diff / a >= 0;
}

bool sameType(const Element* a, const Element& b) { return a->localName() == b.localName() && a->ns() == b.ns(); }

bool matchAttribute(const SimpleSelector& s, const Element& e)
{
    const DomString* v = e.findAttribute(s.name);
    if (!v && e.isHtml() == false) {
        // SVG attributes keep their case; selectors were lower-cased.
        for (const Attribute& a : e.attributes())
            if (equalsIgnoringCase(a.name.view(), s.name.view()))
                v = &a.value;
    }
    if (!v)
        return false;
    if (s.match == Match::AttrExists)
        return true;
    std::string_view val = v->view();
    std::string_view want = s.value;
    std::string lowerVal, lowerWant;
    if (s.caseInsensitive || s.name == names::type) {
        lowerVal = asciiLower(val);
        lowerWant = asciiLower(want);
        val = lowerVal;
        want = lowerWant;
    }
    switch (s.match) {
    case Match::AttrEquals:
        return val == want;
    case Match::AttrIncludes: {
        bool found = false;
        forEachToken(val, [&](std::string_view t) { found = found || t == want; });
        return found && !want.empty();
    }
    case Match::AttrDash:
        return val == want || (val.size() > want.size() && val.substr(0, want.size()) == want && val[want.size()] == '-');
    case Match::AttrPrefix:
        return !want.empty() && val.substr(0, want.size()) == want;
    case Match::AttrSuffix:
        return !want.empty() && val.size() >= want.size() && val.substr(val.size() - want.size()) == want;
    case Match::AttrSubstring:
        return !want.empty() && val.find(want) != std::string_view::npos;
    default:
        return false;
    }
}

bool matchCompound(const Compound& c, const Element& e, const MatchContext& ctx);
bool matchFrom(const Selector& s, int k, const Element& e, const MatchContext& ctx);

bool matchPseudo(const SimpleSelector& s, const Element& e, const MatchContext& ctx)
{
    switch (s.pseudo) {
    // (The element notes each state that a selector reads: a change of another state changes no style.)
    case Pseudo::Hover:
        e.noteStateRead(StateHover, ctx.insideHas);
        return e.state() & StateHover;
    case Pseudo::Active:
        e.noteStateRead(StateActive, ctx.insideHas);
        return e.state() & StateActive;
    case Pseudo::Focus:
        e.noteStateRead(StateFocus, ctx.insideHas);
        return e.state() & StateFocus;
    case Pseudo::FocusVisible:
        e.noteStateRead(StateFocusVisible, ctx.insideHas);
        return e.state() & StateFocusVisible;
    case Pseudo::FocusWithin:
        e.noteStateRead(StateFocus | StateFocusWithin, ctx.insideHas);
        return e.state() & (StateFocus | StateFocusWithin);
    case Pseudo::Visited:
        return false;
    case Pseudo::Link:
    case Pseudo::AnyLink:
        return isLink(e);
    case Pseudo::Checked:
        return isChecked(e);
    case Pseudo::Disabled:
        return isDisabled(e);
    case Pseudo::Enabled:
        return isFormControl(e) && !isDisabled(e);
    case Pseudo::Required:
        return isFormControl(e) && e.hasAttribute(staticAtoms().intern("required"));
    case Pseudo::Optional:
        return isFormControl(e) && !e.hasAttribute(staticAtoms().intern("required"));
    case Pseudo::ReadOnly:
        return !(isTextField(e) && !e.hasAttribute(names::readonly) && !isDisabled(e));
    case Pseudo::ReadWrite:
        return isTextField(e) && !e.hasAttribute(names::readonly) && !isDisabled(e);
    case Pseudo::PlaceholderShown:
        return isTextField(e) && e.hasAttribute(names::placeholder) && controlValue(e).empty();
    case Pseudo::Root:
        return e.parent() && e.parent()->isDocument();
    case Pseudo::Empty:
        for (Node* c = e.firstChild(); c; c = c->nextSibling())
            if (c->isElement() || (c->isText() && !static_cast<Text*>(c)->data().empty()))
                return false;
        return true;
    case Pseudo::FirstChild:
        for (Node* p = e.previousSibling(); p; p = p->previousSibling())
            if (p->isElement())
                return false;
        return e.parent() != nullptr;
    case Pseudo::LastChild:
        for (Node* n = e.nextSibling(); n; n = n->nextSibling())
            if (n->isElement())
                return false;
        return e.parent() != nullptr;
    case Pseudo::OnlyChild:
        for (Node* p = e.previousSibling(); p; p = p->previousSibling())
            if (p->isElement())
                return false;
        for (Node* n = e.nextSibling(); n; n = n->nextSibling())
            if (n->isElement())
                return false;
        return e.parent() != nullptr;
    case Pseudo::FirstOfType:
        for (Node* p = e.previousSibling(); p; p = p->previousSibling())
            if (Element* pe = toElement(p); pe && sameType(pe, e))
                return false;
        return true;
    case Pseudo::LastOfType:
        for (Node* n = e.nextSibling(); n; n = n->nextSibling())
            if (Element* ne = toElement(n); ne && sameType(ne, e))
                return false;
        return true;
    case Pseudo::OnlyOfType:
        for (Node* p = e.previousSibling(); p; p = p->previousSibling())
            if (Element* pe = toElement(p); pe && sameType(pe, e))
                return false;
        for (Node* n = e.nextSibling(); n; n = n->nextSibling())
            if (Element* ne = toElement(n); ne && sameType(ne, e))
                return false;
        return true;
    case Pseudo::NthChild:
    case Pseudo::NthLastChild: {
        if (!e.parent())
            return false;
        if (s.list && !matchesAny(*s.list, e, ctx))
            return false;
        int index = 1;
        const bool last = s.pseudo == Pseudo::NthLastChild;
        for (Node* p = last ? e.nextSibling() : e.previousSibling(); p; p = last ? p->nextSibling() : p->previousSibling())
            if (Element* pe = toElement(p); pe && (!s.list || matchesAny(*s.list, *pe, ctx)))
                ++index;
        return nthMatches(s.a, s.b, index);
    }
    case Pseudo::NthOfType:
    case Pseudo::NthLastOfType: {
        int index = 1;
        const bool last = s.pseudo == Pseudo::NthLastOfType;
        for (Node* p = last ? e.nextSibling() : e.previousSibling(); p; p = last ? p->nextSibling() : p->previousSibling())
            if (Element* pe = toElement(p); pe && sameType(pe, e))
                ++index;
        return nthMatches(s.a, s.b, index);
    }
    case Pseudo::Not:
        return !matchesAny(*s.list, e, ctx);
    case Pseudo::Is:
    case Pseudo::Where:
        return matchesAny(*s.list, e, ctx);
    case Pseudo::Has: {
        MatchContext inner = ctx;
        inner.scope = &e;
        inner.insideHas = true;
        for (Node* n = e.firstChild(); n; n = n->traverseNext(&e))
            if (Element* d = toElement(n); d && matchesAny(*s.list, *d, inner))
                return true;
        // Sibling relations (:has(+ x), :has(~ x)).
        for (Node* n = e.nextSibling(); n; n = n->nextSibling())
            if (Element* d = toElement(n); d && matchesAny(*s.list, *d, inner))
                return true;
        return false;
    }
    case Pseudo::Target:
        return ctx.target && e.id() == ctx.target;
    case Pseudo::Scope:
        return ctx.scope ? &e == ctx.scope : (e.parent() && e.parent()->isDocument());
    case Pseudo::Lang: {
        for (const Element* p = &e; p; p = p->parentElement()) {
            if (p->hasAttribute(names::lang)) {
                std::string lang = asciiLower(p->attribute(names::lang));
                return lang == s.value || (lang.size() > s.value.size() && lang.compare(0, s.value.size(), s.value) == 0 &&
                                           lang[s.value.size()] == '-');
            }
        }
        return false;
    }
    case Pseudo::Defined:
        return true;
    case Pseudo::Default:
        return isChecked(e);
    case Pseudo::Indeterminate:
        return false;
    case Pseudo::Valid:
        return isFormControl(e) || e.hasTag(names::form);
    case Pseudo::Invalid:
        return false;
    case Pseudo::Open:
        return (e.hasTag(names::details) || e.hasTag(names::dialog)) && e.hasAttribute(names::open);
    case Pseudo::PopoverOpen:
        return (e.state() & StatePopoverOpen) && e.hasAttribute(names::popover);
    case Pseudo::Fullscreen:
        return e.state() & StateFullscreen;
    case Pseudo::Host:
        return ctx.host == &e && (!s.list || s.list->empty() || matchesAny(*s.list, e, MatchContext()));
    case Pseudo::HostContext:
        if (ctx.host != &e)
            return false;
        for (const Element* a = &e; a; a = a->parentElement())
            if (matchesAny(*s.list, *a, MatchContext()))
                return true;
        return false;
    default:
        return false;
    }
}

bool matchSimple(const SimpleSelector& s, const Element& e, const MatchContext& ctx)
{
    switch (s.match) {
    case Match::Universal:
        return true;
    case Match::Tag:
        if (e.isHtml())
            return e.localName() == s.name;
        return equalsIgnoringCase(e.localName().view(), s.name.view());
    case Match::Id:
        // (In quirks mode ids and classes match in any case.)
        return e.id() == s.name || (e.document().quirksMode && equalsIgnoringCase(e.id().view(), s.name.view()));
    case Match::Class:
        if (e.hasClass(s.name))
            return true;
        if (e.document().quirksMode)
            for (Atom c : e.classes())
                if (equalsIgnoringCase(c.view(), s.name.view()))
                    return true;
        return false;
    case Match::PseudoClass:
        return matchPseudo(s, e, ctx);
    case Match::PseudoElement:
        return false;
    default:
        return matchAttribute(s, e);
    }
}

bool matchCompound(const Compound& c, const Element& e, const MatchContext& ctx)
{
    if (ctx.host == &e) {
        // In the rules of its shadow tree the host has no features: only :host and :host-context() match it.
        bool host = false;
        for (const SimpleSelector& s : c.simples) {
            if (s.match == Match::PseudoClass && (s.pseudo == Pseudo::Host || s.pseudo == Pseudo::HostContext))
                host = true;
            else if (s.match != Match::Universal)
                return false;
            if (!matchSimple(s, e, ctx))
                return false;
        }
        return host;
    }
    for (const SimpleSelector& s : c.simples)
        if (!matchSimple(s, e, ctx))
            return false;
    return true;
}

/// The element above `e` for combinators: at the top of a shadow tree whose rules are matched, the host.
const Element* parentFor(const Element& e, const MatchContext& ctx)
{
    if (ctx.host == &e)
        return nullptr;  // (the rules of a shadow tree see nothing above its host)
    if (const Element* p = e.parentElement())
        return p;
    const Node* p = e.parent();
    if (ctx.host && p && p->isShadowRoot() && static_cast<const DocumentFragment*>(p)->host() == ctx.host)
        return ctx.host;
    return nullptr;
}

// Does compound k (and everything to its left) match with `e` as the subject of compound k?
bool matchFrom(const Selector& s, int k, const Element& e, const MatchContext& ctx)
{
    if (!matchCompound(s.compounds[k], e, ctx))
        return false;
    if (k == 0)
        return true;
    switch (s.compounds[k].combinator) {
    case Combinator::Child: {
        const Element* p = parentFor(e, ctx);
        return p && matchFrom(s, k - 1, *p, ctx);
    }
    case Combinator::Descendant:
        for (const Element* p = parentFor(e, ctx); p; p = parentFor(*p, ctx))
            if (matchFrom(s, k - 1, *p, ctx))
                return true;
        return false;
    case Combinator::NextSibling:
        for (Node* n = e.previousSibling(); n; n = n->previousSibling())
            if (Element* pe = toElement(n))
                return matchFrom(s, k - 1, *pe, ctx);
        return false;
    case Combinator::SubsequentSibling:
        for (Node* n = e.previousSibling(); n; n = n->previousSibling())
            if (Element* pe = toElement(n); pe && matchFrom(s, k - 1, *pe, ctx))
                return true;
        return false;
    case Combinator::None:
        return true;
    }
    return false;
}

}  // namespace

bool parseSelectorList(const Token* tokens, std::size_t count, AtomTable& atoms, SelectorList& out)
{
    // Trim white space at both ends.
    while (count && tokens->type == TokenType::Whitespace) {
        ++tokens;
        --count;
    }
    while (count && tokens[count - 1].type == TokenType::Whitespace)
        --count;
    if (!count)
        return false;
    SelectorParser parser(tokens, count, atoms);
    return parser.list(out);
}

bool parseSelectorList(std::string_view text, AtomTable& atoms, SelectorList& out)
{
    std::vector<Token> tokens;
    std::deque<std::string> storage;
    tokenize(text, tokens, storage);
    return parseSelectorList(tokens.data(), tokens.size(), atoms, out);
}

std::uint32_t featureHash(char kind, std::string_view name) noexcept
{
    std::uint32_t h = 2166136261u ^ static_cast<unsigned char>(kind);
    h *= 16777619u;
    for (char c : name) {
        h ^= static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        h *= 16777619u;
    }
    return h ? h : 1;
}

void AncestorFilter::addElement(const Element& element)
{
    add(featureHash('t', element.localName().view()));
    if (element.id())
        add(featureHash('#', element.id().view()));
    for (Atom c : element.classes())
        add(featureHash('.', c.view()));
}

bool matches(const Selector& selector, const Element& element, const MatchContext& context)
{
    if (selector.compounds.empty())
        return true;
    return matchFrom(selector, int(selector.compounds.size()) - 1, element, context);
}

bool matchesAny(const SelectorList& list, const Element& element, const MatchContext& context)
{
    for (const Selector& s : list)
        if (s.pseudoElement == Pseudo::None && matches(s, element, context))
            return true;
    return false;
}

std::string serializeSelector(const Selector& selector)
{
    std::string out;
    for (const Compound& c : selector.compounds) {
        switch (c.combinator) {
        case Combinator::Descendant: out += ' '; break;
        case Combinator::Child: out += " > "; break;
        case Combinator::NextSibling: out += " + "; break;
        case Combinator::SubsequentSibling: out += " ~ "; break;
        case Combinator::None: break;
        }
        if (c.simples.empty())
            out += '*';
        for (const SimpleSelector& s : c.simples) {
            switch (s.match) {
            case Match::Tag: out += s.name.view(); break;
            case Match::Id: out += '#'; out += s.name.view(); break;
            case Match::Class: out += '.'; out += s.name.view(); break;
            case Match::PseudoClass: out += ":?"; break;
            default:
                out += '[';
                out += s.name.view();
                if (s.match != Match::AttrExists) {
                    out += "=\"";
                    out += s.value;
                    out += '"';
                }
                out += ']';
            }
        }
    }
    return out;
}

}  // namespace webkit::css
