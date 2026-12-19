// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/parser.hpp"

#include <algorithm>
#include <cctype>

#include "base/string.hpp"
#include "css/values.hpp"
#include "dom/document.hpp"

namespace webkit {
extern const char kUserAgentStyleSheet[];
extern const std::size_t kUserAgentStyleSheetSize;
}

namespace webkit::css {

namespace {

ValueValidator g_validator = nullptr;

bool isSpace(const Token& t) { return t.type == TokenType::Whitespace; }

std::size_t skipSpace(const std::vector<Token>& t, std::size_t k, std::size_t end)
{
    while (k < end && (isSpace(t[k]) || t[k].type == TokenType::CDO || t[k].type == TokenType::CDC))
        ++k;
    return k;
}

// The index of the token that closes the block or function opened at `open`.
std::size_t matching(const std::vector<Token>& t, std::size_t open, std::size_t end)
{
    int depth = 0;
    for (std::size_t k = open; k < end; ++k) {
        switch (t[k].type) {
        case TokenType::LeftBrace:
        case TokenType::LeftBracket:
        case TokenType::LeftParen:
        case TokenType::Function:
            ++depth;
            break;
        case TokenType::RightBrace:
        case TokenType::RightBracket:
        case TokenType::RightParen:
            if (--depth == 0)
                return k;
            break;
        default:
            break;
        }
    }
    return end;
}

bool hasVarFunction(const std::vector<Token>& t, std::size_t b, std::size_t e)
{
    for (std::size_t k = b; k < e; ++k)
        if (t[k].type == TokenType::Function && (equalsIgnoringCase(t[k].text, "var") || equalsIgnoringCase(t[k].text, "env")))
            return true;
    return false;
}

// Reads declarations (and nested rules) into a list. Used for sheets and for style attributes.
class DeclarationReader
{
public:
    DeclarationReader(std::vector<Token>& tokens, std::vector<Declaration>& out, AtomTable& atoms)
        : t_(tokens), out_(out), atoms_(atoms)
    {
    }

    // One declaration in [b, e): "name : value [!important]". False when it is not one.
    bool declaration(std::size_t b, std::size_t e)
    {
        b = skipSpace(t_, b, e);
        if (b >= e || t_[b].type != TokenType::Ident)
            return false;
        std::string_view name = t_[b].text;
        std::size_t k = skipSpace(t_, b + 1, e);
        if (k >= e || t_[k].type != TokenType::Colon)
            return false;
        ++k;
        // The value, without the white space at its ends and without !important.
        std::size_t ve = e;
        while (ve > k && isSpace(t_[ve - 1]))
            --ve;
        bool important = false;
        if (ve >= k + 2 && t_[ve - 1].type == TokenType::Ident && equalsIgnoringCase(t_[ve - 1].text, "important")) {
            std::size_t bang = ve - 2;
            while (bang > k && isSpace(t_[bang]))
                --bang;
            if (t_[bang].type == TokenType::Delim && t_[bang].delim == '!') {
                important = true;
                ve = bang;
                while (ve > k && isSpace(t_[ve - 1]))
                    --ve;
            }
        }
        std::size_t vb = k;
        PropertyId id = propertyByName(name);
        if (id == PropertyId::Custom) {
            Declaration d;
            d.id = id;
            d.custom = atoms_.intern(name);
            d.important = important;
            d.hasVar = hasVarFunction(t_, vb, ve);
            d.begin = std::uint32_t(vb);
            d.count = std::uint32_t(ve - vb);
            out_.push_back(d);
            return true;
        }
        while (vb < ve && isSpace(t_[vb]))
            ++vb;
        if (vb >= ve || id == PropertyId::Unknown)
            return true;  // an unknown property or an empty value: dropped
        const bool var = hasVarFunction(t_, vb, ve);
        if (isLonghand(id)) {
            if (!var && g_validator && !g_validator(id, t_.data() + vb, ve - vb))
                return true;
            Declaration d;
            d.id = id;
            d.important = important;
            d.hasVar = var;
            d.begin = std::uint32_t(vb);
            d.count = std::uint32_t(ve - vb);
            out_.push_back(d);
            return true;
        }
        if (var) {
            Declaration d;
            d.id = id;
            d.important = important;
            d.hasVar = true;
            d.begin = std::uint32_t(vb);
            d.count = std::uint32_t(ve - vb);
            out_.push_back(d);
            return true;
        }
        std::vector<Declaration> parts;
        bool valid = true;
        const bool ok = expandShorthand(id, t_, std::uint32_t(vb), std::uint32_t(ve - vb),
                                        [&](PropertyId longhand, std::uint32_t pb, std::uint32_t pc) {
                                            if (g_validator && !g_validator(longhand, t_.data() + pb, pc))
                                                valid = false;
                                            Declaration d;
                                            d.id = longhand;
                                            d.important = important;
                                            d.begin = pb;
                                            d.count = pc;
                                            d.shorthand = id;
                                            d.shorthandBegin = std::uint32_t(vb);
                                            d.shorthandCount = std::uint32_t(ve - vb);
                                            parts.push_back(d);
                                        });
        if (ok && valid)
            out_.insert(out_.end(), parts.begin(), parts.end());
        return true;
    }

private:
    std::vector<Token>& t_;
    std::vector<Declaration>& out_;
    AtomTable& atoms_;
};

class SheetParser
{
public:
    SheetParser(StyleSheet& sheet, AtomTable& atoms) : s_(sheet), atoms_(atoms) {}

    void run() { rules(0, s_.tokens.size(), 0, nullptr); }

private:
    std::vector<Token>& t() { return s_.tokens; }

    std::uint32_t addCondition(std::uint32_t parent, MediaQueryList list)
    {
        std::vector<MediaQueryList> all = s_.conditions[parent];
        all.push_back(std::move(list));
        s_.conditions.push_back(std::move(all));
        return std::uint32_t(s_.conditions.size() - 1);
    }

    // A list of rules in [b, e). `parentSelector`: the selector text of the enclosing rule (nesting).
    void rules(std::size_t b, std::size_t e, std::uint32_t condition, const std::string* parentSelector)
    {
        const Deeper deeper{depth_};
        if (depth_ > kMaxDepth)
            return;
        std::size_t k = b;
        while (true) {
            k = skipSpace(t(), k, e);
            if (k >= e)
                return;
            if (t()[k].type == TokenType::AtKeyword) {
                k = atRule(k, e, condition, parentSelector);
                continue;
            }
            if (t()[k].type == TokenType::Semicolon || t()[k].type == TokenType::RightBrace) {
                ++k;
                continue;
            }
            k = qualifiedRule(k, e, condition, parentSelector);
        }
    }

    std::size_t qualifiedRule(std::size_t b, std::size_t e, std::uint32_t condition, const std::string* parentSelector)
    {
        std::size_t k = b;
        while (k < e && t()[k].type != TokenType::LeftBrace) {
            if (t()[k].type == TokenType::Function || t()[k].type == TokenType::LeftParen || t()[k].type == TokenType::LeftBracket)
                k = matching(t(), k, e);
            ++k;
        }
        if (k >= e)
            return e;
        std::size_t close = matching(t(), k, e);
        std::string selectorText;
        serializeTokens(t().data() + b, k - b, selectorText);
        selectorText = std::string(trimSpace(selectorText));
        if (parentSelector)
            selectorText = nest(*parentSelector, selectorText);
        StyleRule rule;
        rule.condition = condition;
        // (Each "&" holds the whole parent: a few levels of rules with many can make a text of any size.)
        const bool ok = selectorText.size() <= kMaxSelectorText && parseSelectorList(selectorText, atoms_, rule.selectors);
        block(k + 1, close, condition, ok ? &selectorText : nullptr, ok ? &rule : nullptr);
        return close + 1;
    }

    // "&" stands for the parent; without it the nested selector is a descendant.
    static std::string nest(const std::string& parent, const std::string& child)
    {
        std::string out;
        // Each selector of the child list.
        std::size_t start = 0;
        int depth = 0;
        auto emitOne = [&](std::string_view one) {
            one = trimSpace(one);
            if (one.empty())
                return;
            if (!out.empty())
                out += ", ";
            const std::string p = ":is(" + parent + ")";
            if (one.find('&') != std::string_view::npos) {
                for (char c : one) {
                    if (c == '&')
                        out += p;
                    else
                        out += c;
                }
            } else {
                out += p;
                out += ' ';
                out += one;
            }
        };
        for (std::size_t k = 0; k <= child.size(); ++k) {
            if (k == child.size() || (child[k] == ',' && depth == 0)) {
                emitOne(std::string_view(child).substr(start, k - start));
                start = k + 1;
                continue;
            }
            if (child[k] == '(')
                ++depth;
            else if (child[k] == ')')
                --depth;
        }
        return out;
    }

    // The contents of a style rule's block: declarations, then nested rules and at-rules.
    void block(std::size_t b, std::size_t e, std::uint32_t condition, const std::string* selector, StyleRule* rule)
    {
        const Deeper deeper{depth_};
        if (depth_ > kMaxDepth)
            return;
        DeclarationReader reader(t(), s_.decls, atoms_);
        const std::size_t declStart = s_.decls.size();
        std::vector<std::pair<std::size_t, std::size_t>> nested;
        std::vector<std::size_t> atRules;
        std::size_t k = b;
        while (true) {
            k = skipSpace(t(), k, e);
            if (k >= e)
                break;
            if (t()[k].type == TokenType::Semicolon) {
                ++k;
                continue;
            }
            if (t()[k].type == TokenType::AtKeyword) {
                atRules.push_back(k);
                // Skip it for now.
                std::size_t j = k + 1;
                while (j < e && t()[j].type != TokenType::LeftBrace && t()[j].type != TokenType::Semicolon)
                    ++j;
                k = j < e && t()[j].type == TokenType::LeftBrace ? matching(t(), j, e) + 1 : j + 1;
                continue;
            }
            // A declaration ends at ";"; a nested rule has a "{" first.
            std::size_t j = k;
            bool isRule = false;
            while (j < e && t()[j].type != TokenType::Semicolon) {
                if (t()[j].type == TokenType::LeftBrace) {
                    isRule = true;
                    break;
                }
                if (t()[j].type == TokenType::Function || t()[j].type == TokenType::LeftParen ||
                    t()[j].type == TokenType::LeftBracket)
                    j = matching(t(), j, e);
                ++j;
            }
            j = std::min(j, e);  // (a function that does not close ends at e: the ++ above went past it)
            if (isRule) {
                std::size_t close = matching(t(), j, e);
                nested.emplace_back(k, std::min(close + 1, e));
                k = close + 1;
                continue;
            }
            reader.declaration(k, j);
            k = j + 1;
        }
        if (rule && s_.decls.size() > declStart) {
            rule->layer = layer_;
            rule->container = container_;
            rule->scope = scope_;
            rule->declBegin = std::uint32_t(declStart);
            rule->declCount = std::uint32_t(s_.decls.size() - declStart);
            s_.rules.push_back(std::move(*rule));
        } else if (!rule) {
            s_.decls.resize(declStart);
        }
        if (!selector)
            return;
        for (const auto& n : nested)
            qualifiedRule(n.first, n.second, condition, selector);
        for (std::size_t at : atRules)
            atRule(at, e, condition, selector);
    }

    std::size_t atRule(std::size_t b, std::size_t e, std::uint32_t condition, const std::string* parentSelector)
    {
        std::string name = asciiLower(t()[b].text);
        std::size_t k = b + 1;
        while (k < e && t()[k].type != TokenType::LeftBrace && t()[k].type != TokenType::Semicolon) {
            if (t()[k].type == TokenType::Function || t()[k].type == TokenType::LeftParen || t()[k].type == TokenType::LeftBracket)
                k = matching(t(), k, e);
            ++k;
        }
        k = std::min(k, e);  // (as in block)
        const std::size_t preludeBegin = b + 1, preludeEnd = k;
        if (k >= e || t()[k].type == TokenType::Semicolon) {
            if (name == "import" && !parentSelector)
                importRule(preludeBegin, preludeEnd, condition);
            else if (name == "layer")
                for (const std::string& n : layerNames(preludeBegin, preludeEnd))
                    layer(n);  // "@layer a, b;" gives the layers their order
            return k + 1;
        }
        const std::size_t close = matching(t(), k, e);
        auto inner = [&](std::uint32_t cond) {
            if (parentSelector) {
                StyleRule rule;
                rule.condition = cond;
                const bool ok = parseSelectorList(*parentSelector, atoms_, rule.selectors);
                block(k + 1, close, cond, ok ? parentSelector : nullptr, ok ? &rule : nullptr);
            } else {
                rules(k + 1, close, cond, nullptr);
            }
        };
        if (name == "media") {
            MediaQueryList list;
            parseMediaQueryList(t().data() + preludeBegin, preludeEnd - preludeBegin, list);
            inner(addCondition(condition, std::move(list)));
        } else if (name == "supports") {
            if (supports(preludeBegin, preludeEnd))
                inner(condition);
        } else if (name == "property" && !parentSelector) {
            propertyRule(preludeBegin, preludeEnd, k + 1, close);
        } else if ((name == "keyframes" || name == "-webkit-keyframes") && !parentSelector) {
            keyframes(preludeBegin, preludeEnd, k + 1, close, condition);
        } else if (name == "container") {
            // [name] <condition>: the condition reads as a media query, on the size of the container.
            ContainerQuery query;
            std::size_t c = skipSpace(t(), preludeBegin, preludeEnd);
            if (c < preludeEnd && t()[c].type == TokenType::Ident && !equalsIgnoringCase(t()[c].text, "not")) {
                query.name = t()[c].text;
                ++c;
            }
            parseMediaQueryList(t().data() + c, preludeEnd - c, query.media);
            query.parent = container_;
            s_.containerQueries.push_back(std::move(query));
            const std::uint32_t outer = container_;
            container_ = std::uint32_t(s_.containerQueries.size() - 1);
            inner(condition);
            container_ = outer;
        } else if (name == "layer") {
            const std::vector<std::string> names = layerNames(preludeBegin, preludeEnd);
            const std::uint32_t outer = layer_;
            layer_ = layer(names.empty() ? std::string_view() : std::string_view(names[0]));
            inner(condition);
            layer_ = outer;
        } else if (name == "scope") {
            // [(<root>)] [to (<limit>)]. With no root (the parent of a <style>), the rules apply everywhere.
            ScopeRule scope;
            bool ok = true, any = false;
            std::size_t c = skipSpace(t(), preludeBegin, preludeEnd);
            for (int part = 0; c < preludeEnd && ok; ++part) {
                if (t()[c].type == TokenType::Ident && equalsIgnoringCase(t()[c].text, "to") && part < 2) {
                    c = skipSpace(t(), c + 1, preludeEnd);
                    part = 1;
                } else if (part > 0) {
                    ok = false;
                    break;
                }
                if (c >= preludeEnd || t()[c].type != TokenType::LeftParen) {
                    ok = false;
                    break;
                }
                const std::size_t close = matching(t(), c, preludeEnd);
                ok = parseSelectorList(t().data() + c + 1, close - c - 1, atoms_, part ? scope.limit : scope.root);
                any = any || !part;
                c = skipSpace(t(), close + 1, preludeEnd);
                if (part)
                    break;
            }
            if (ok && c >= preludeEnd) {
                const std::uint32_t outer = scope_;
                if (any) {
                    scope.parent = scope_;
                    s_.scopes.push_back(std::move(scope));
                    scope_ = std::uint32_t(s_.scopes.size() - 1);
                }
                inner(condition);
                scope_ = outer;
            }
        } else if (name == "-moz-document") {
            inner(condition);
        } else if (name == "font-face") {
            fontFace(k + 1, close);
        } else if (name == "font-feature-values") {
            fontFeatureValues(preludeBegin, preludeEnd, k + 1, close);
        }
        // @page, @counter-style, @starting-style: skipped.
        return close + 1;
    }

    /// @property --name { syntax; inherits; initial-value }. A rule without inherits is invalid.
    void propertyRule(std::size_t pb, std::size_t pe, std::size_t b, std::size_t e)
    {
        const std::size_t n = skipSpace(t(), pb, pe);
        if (n >= pe || t()[n].type != TokenType::Ident || t()[n].text.substr(0, 2) != "--" || skipSpace(t(), n + 1, pe) < pe)
            return;
        PropertyRule rule;
        rule.name = t()[n].text;
        bool inherits = false;
        std::size_t k = b;
        while (k < e) {
            std::size_t j = k;
            while (j < e && t()[j].type != TokenType::Semicolon) {
                if (t()[j].type == TokenType::Function || t()[j].type == TokenType::LeftParen ||
                    t()[j].type == TokenType::LeftBracket || t()[j].type == TokenType::LeftBrace)
                    j = matching(t(), j, e);
                ++j;
            }
            j = std::min(j, e);  // (as in block)
            const std::size_t d = skipSpace(t(), k, j);
            std::size_t colon = d < j ? skipSpace(t(), d + 1, j) : j;
            if (d < j && t()[d].type == TokenType::Ident && colon < j && t()[colon].type == TokenType::Colon) {
                std::size_t vb = skipSpace(t(), colon + 1, j), ve = j;
                while (ve > vb && isSpace(t()[ve - 1]))
                    --ve;
                if (equalsIgnoringCase(t()[d].text, "inherits") && ve == vb + 1 && t()[vb].type == TokenType::Ident) {
                    inherits = true;
                    rule.inherits = equalsIgnoringCase(t()[vb].text, "true");
                } else if (equalsIgnoringCase(t()[d].text, "initial-value")) {
                    rule.initialBegin = std::uint32_t(vb);
                    rule.initialCount = std::uint32_t(ve - vb);
                }
            }
            k = j + 1;
        }
        if (inherits)
            s_.properties.push_back(std::move(rule));
    }

    /// @keyframes: the name, then blocks of keyframe selectors (from, to, percentages).
    void keyframes(std::size_t pb, std::size_t pe, std::size_t b, std::size_t e, std::uint32_t condition)
    {
        const std::size_t n = skipSpace(t(), pb, pe);
        if (n >= pe || (t()[n].type != TokenType::Ident && t()[n].type != TokenType::String))
            return;
        KeyframesRule rule;
        rule.name = t()[n].text;
        rule.condition = condition;
        DeclarationReader reader(t(), s_.decls, atoms_);
        std::size_t k = b;
        while (true) {
            k = skipSpace(t(), k, e);
            if (k >= e)
                break;
            std::size_t open = k;
            std::vector<float> offsets;
            for (; open < e && t()[open].type != TokenType::LeftBrace; ++open) {
                if (t()[open].type == TokenType::Ident && equalsIgnoringCase(t()[open].text, "to"))
                    offsets.push_back(1);
                else if (t()[open].type == TokenType::Ident && equalsIgnoringCase(t()[open].text, "from"))
                    offsets.push_back(0);
                else if (t()[open].type == TokenType::Percentage && t()[open].number >= 0 && t()[open].number <= 100)
                    offsets.push_back(float(t()[open].number / 100));
            }
            if (open >= e)
                break;
            const std::size_t close = matching(t(), open, e);
            if (!offsets.empty()) {
                const std::size_t first = s_.decls.size();
                std::size_t d = open + 1;
                while (d < close) {
                    std::size_t j = d;
                    while (j < close && t()[j].type != TokenType::Semicolon) {
                        if (t()[j].type == TokenType::Function || t()[j].type == TokenType::LeftParen ||
                            t()[j].type == TokenType::LeftBracket || t()[j].type == TokenType::LeftBrace)
                            j = matching(t(), j, close);
                        ++j;
                    }
                    j = std::min(j, close);  // (as in block)
                    reader.declaration(d, j);
                    d = j + 1;
                }
                for (float offset : offsets)
                    rule.frames.push_back({offset, std::uint32_t(first), std::uint32_t(s_.decls.size() - first)});
            }
            k = close + 1;
        }
        s_.keyframes.push_back(std::move(rule));
    }

    void importRule(std::size_t b, std::size_t e, std::uint32_t condition)
    {
        // Imports come before all other rules; later ones are ignored by the standard, but taken here.
        std::size_t k = skipSpace(t(), b, e);
        if (k >= e)
            return;
        std::string_view href;
        if (t()[k].type == TokenType::String || t()[k].type == TokenType::Url) {
            href = t()[k].text;
            ++k;
        } else if (t()[k].type == TokenType::Function && equalsIgnoringCase(t()[k].text, "url")) {
            std::size_t j = skipSpace(t(), k + 1, e);
            if (j < e && t()[j].type == TokenType::String)
                href = t()[j].text;
            k = matching(t(), k, e) + 1;
        } else {
            return;
        }
        ImportRule rule;
        rule.url = Url::parse(href, &s_.baseUrl);
        rule.condition = condition;
        // "layer(...)" and "supports(...)" before the media list.
        k = skipSpace(t(), k, e);
        while (k < e && (t()[k].type == TokenType::Function || (t()[k].type == TokenType::Ident && equalsIgnoringCase(t()[k].text, "layer")))) {
            if (t()[k].type == TokenType::Function) {
                if (equalsIgnoringCase(t()[k].text, "supports")) {
                    std::size_t close = matching(t(), k, e);
                    if (!supportsCondition(k + 1, close))
                        return;
                    k = close + 1;
                } else {
                    k = matching(t(), k, e) + 1;
                }
            } else {
                ++k;
            }
            k = skipSpace(t(), k, e);
        }
        k = std::min(k, e);  // (a function that does not close ends at e)
        parseMediaQueryList(t().data() + k, e - k, rule.media);
        if (rule.url.valid)
            s_.imports.push_back(std::move(rule));
    }

    /// The ranges of "U+0-7F, U+0400-04FF, U+4??" at `p`; the text ends at the first other character.
    static std::vector<std::pair<char32_t, char32_t>> unicodeRanges(const char* p)
    {
        std::vector<std::pair<char32_t, char32_t>> out;
        auto hex = [&p](char32_t& first, char32_t& last) {
            int n = 0;
            first = last = 0;
            for (; n < 6 && (std::isxdigit(static_cast<unsigned char>(*p)) || *p == '?'); ++n, ++p) {
                const char32_t d = *p == '?' ? 0 : char32_t(std::isdigit(static_cast<unsigned char>(*p)) ? *p - '0' : (*p | 0x20) - 'a' + 10);
                first = first * 16 + d;
                last = last * 16 + (*p == '?' ? 15 : d);
            }
            return n > 0;
        };
        for (;;) {
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',')
                ++p;
            if ((*p | 0x20) != 'u' || p[1] != '+')
                break;
            p += 2;
            char32_t first, last, a, b;
            if (!hex(first, last))
                break;
            if (*p == '-') {
                ++p;
                if (!hex(a, b))
                    break;
                last = b;
            }
            if (first <= last)
                out.emplace_back(first, last);
        }
        return out;
    }

    /// @font-feature-values: the families, then a block for each kind (@styleset) with names and their numbers.
    void fontFeatureValues(std::size_t pb, std::size_t pe, std::size_t b, std::size_t e)
    {
        std::vector<std::string> families(1);
        for (std::size_t k = pb; k < pe; ++k) {
            const Token& tok = t()[k];
            if (tok.type == TokenType::Comma)
                families.emplace_back();
            else if (tok.type == TokenType::Ident || tok.type == TokenType::String)
                families.back() += (families.back().empty() ? "" : " ") + asciiLower(tok.text);
        }
        for (std::size_t k = b; k < e; ++k) {
            if (t()[k].type != TokenType::AtKeyword)
                continue;
            const std::string kind = asciiLower(t()[k].text);
            std::size_t open = k + 1;
            while (open < e && t()[open].type != TokenType::LeftBrace)
                ++open;
            if (open >= e)
                break;
            const std::size_t close = matching(t(), open, e);
            FontFeatureValue value;
            for (std::size_t j = open + 1; j <= close && j < e; ++j) {
                const Token& tok = t()[j];
                if (tok.type == TokenType::Ident && value.name.empty()) {
                    value.name = tok.text;
                } else if (tok.type == TokenType::Number && !value.name.empty()) {
                    value.values.push_back(int(tok.number));
                } else if (tok.type == TokenType::Semicolon || j == close) {
                    for (const std::string& family : families)
                        if (!value.name.empty() && !value.values.empty() && !family.empty())
                            s_.fontFeatureValues.push_back(FontFeatureValue{family, kind, value.name, value.values});
                    value = FontFeatureValue();
                }
            }
            k = close;
        }
    }

    void fontFace(std::size_t b, std::size_t e)
    {
        FontFaceRule face;
        std::size_t k = b;
        while (k < e) {
            k = skipSpace(t(), k, e);
            std::size_t j = k;
            while (j < e && t()[j].type != TokenType::Semicolon) {
                if (t()[j].type == TokenType::Function)
                    j = matching(t(), j, e);
                ++j;
            }
            j = std::min(j, e);  // (as in block)
            if (k < j && t()[k].type == TokenType::Ident) {
                std::string prop = asciiLower(t()[k].text);
                std::size_t v = k + 1;
                while (v < j && (isSpace(t()[v]) || t()[v].type == TokenType::Colon))
                    ++v;
                if (prop == "font-family") {
                    std::string text;
                    for (std::size_t x = v; x < j; ++x) {
                        if (t()[x].type == TokenType::String || t()[x].type == TokenType::Ident) {
                            if (!text.empty())
                                text += ' ';
                            text += t()[x].text;
                        }
                    }
                    face.family = text;
                } else if (prop == "src") {
                    // The last declaration counts. A source in a format the system does not read (EOT, SVG) is left out.
                    face.sources.clear();
                    for (std::size_t x = v; x < j; ++x) {
                        if (t()[x].type == TokenType::Url)
                            face.sources.push_back(Url::parse(t()[x].text, &s_.baseUrl));
                        else if (t()[x].type == TokenType::Function && equalsIgnoringCase(t()[x].text, "url")) {
                            std::size_t s = skipSpace(t(), x + 1, j);
                            if (s < j && t()[s].type == TokenType::String)
                                face.sources.push_back(Url::parse(t()[s].text, &s_.baseUrl));
                        } else if (t()[x].type == TokenType::Function && equalsIgnoringCase(t()[x].text, "format") &&
                                   !face.sources.empty()) {
                            std::size_t s = skipSpace(t(), x + 1, j);
                            if (s < j && (t()[s].type == TokenType::String || t()[s].type == TokenType::Ident) &&
                                (equalsIgnoringCase(t()[s].text, "embedded-opentype") || equalsIgnoringCase(t()[s].text, "svg")))
                                face.sources.pop_back();
                        }
                    }
                } else if (prop == "font-weight" && v < j) {
                    face.weightMax = 0;
                    if (t()[v].type == TokenType::Number) {
                        face.weight = int(t()[v].number);
                        // A second number: the font has each weight of the range.
                        const std::size_t second = skipSpace(t(), v + 1, j);
                        if (second < j && t()[second].type == TokenType::Number && t()[second].number > t()[v].number)
                            face.weightMax = int(t()[second].number);
                    } else if (t()[v].type == TokenType::Ident && equalsIgnoringCase(t()[v].text, "bold"))
                        face.weight = 700;
                } else if (prop == "size-adjust" && v < j && t()[v].type == TokenType::Percentage && t()[v].number > 0) {
                    face.sizeAdjust = float(t()[v].number) / 100;
                } else if (prop == "font-style" && v < j) {
                    face.italic = t()[v].type == TokenType::Ident &&
                                  (equalsIgnoringCase(t()[v].text, "italic") || equalsIgnoringCase(t()[v].text, "oblique"));
                } else if (prop == "unicode-range" && v < j && t()[v].type == TokenType::Ident) {
                    // The tokens do not keep the hex digits: read the text from the first "U" on.
                    face.ranges = unicodeRanges(t()[v].text.data());
                }
            }
            k = j + 1;
        }
        if (!face.family.empty() && !face.sources.empty())
            s_.fontFaces.push_back(std::move(face));
    }

    // @supports: "(prop: value)", "not", "and", "or", "selector(...)".
    bool supports(std::size_t b, std::size_t e) { return supportsCondition(b, e); }

    bool supportsCondition(std::size_t b, std::size_t e)
    {
        std::size_t k = skipSpace(t(), b, e);
        if (k < e && t()[k].type == TokenType::Ident && equalsIgnoringCase(t()[k].text, "not"))
            return !supportsInParens(skipSpace(t(), k + 1, e), e, &k);
        bool result = supportsInParens(k, e, &k);
        while (true) {
            k = skipSpace(t(), k, e);
            if (k >= e || t()[k].type != TokenType::Ident)
                return result;
            const bool isAnd = equalsIgnoringCase(t()[k].text, "and");
            const bool next = supportsInParens(skipSpace(t(), k + 1, e), e, &k);
            result = isAnd ? (result && next) : (result || next);
        }
    }

    bool supportsInParens(std::size_t k, std::size_t e, std::size_t* after)
    {
        if (k >= e) {
            *after = e;
            return false;
        }
        const Token& tok = t()[k];
        const std::size_t close = matching(t(), k, e);
        *after = close + 1;
        if (tok.type == TokenType::Function) {
            if (equalsIgnoringCase(tok.text, "selector")) {
                SelectorList list;
                return parseSelectorList(t().data() + k + 1, close - k - 1, atoms_, list);
            }
            return false;
        }
        if (tok.type != TokenType::LeftParen)
            return false;
        std::size_t inner = skipSpace(t(), k + 1, close);
        if (inner < close && (t()[inner].type == TokenType::LeftParen || t()[inner].type == TokenType::Function ||
                              (t()[inner].type == TokenType::Ident && equalsIgnoringCase(t()[inner].text, "not"))))
            return supportsCondition(k + 1, close);
        // A declaration.
        std::vector<Declaration> scratch;
        DeclarationReader reader(t(), scratch, atoms_);
        if (inner >= close || t()[inner].type != TokenType::Ident)
            return false;
        PropertyId id = propertyByName(t()[inner].text);
        if (id == PropertyId::Unknown)
            return false;
        reader.declaration(k + 1, close);
        return !scratch.empty() || id == PropertyId::Custom;
    }

    /// The index in StyleSheet::layers of the layer "name" in the current layer; registered when it is new. An
    /// empty name makes an anonymous layer, which no other rule can name.
    std::uint32_t layer(std::string_view name)
    {
        std::string full = s_.layers[layer_];
        if (!full.empty())
            full += '.';
        if (name.empty())
            full += "\x01" + std::to_string(anonymousLayers_++);
        else
            full += name;
        auto it = std::find(s_.layers.begin(), s_.layers.end(), full);
        if (it != s_.layers.end())
            return std::uint32_t(it - s_.layers.begin());
        s_.layers.push_back(std::move(full));
        return std::uint32_t(s_.layers.size() - 1);
    }

    /// The names of an @layer prelude ("a, b.c"), as written.
    std::vector<std::string> layerNames(std::size_t b, std::size_t e)
    {
        std::vector<std::string> names(1);
        for (std::size_t k = b; k < e; ++k) {
            const Token& tok = t()[k];
            if (tok.type == TokenType::Comma)
                names.emplace_back();
            else if (tok.type == TokenType::Ident)
                names.back() += tok.text;
            else if (tok.type == TokenType::Delim && tok.delim == '.')
                names.back() += '.';
        }
        if (names.size() == 1 && names[0].empty())
            names.clear();
        return names;
    }

    /// One more level of rules in rules while it lives (rules and block call each other once for each level).
    struct Deeper
    {
        int& depth;
        explicit Deeper(int& d) : depth(++d) {}
        ~Deeper() { --depth; }
    };
    static constexpr int kMaxDepth = 64;                     ///< deeper rules are dropped (each level is a call)
    static constexpr std::size_t kMaxSelectorText = 1 << 16; ///< a longer nested selector is dropped

    StyleSheet& s_;
    AtomTable& atoms_;
    int depth_ = 0;
    std::uint32_t layer_ = 0;  ///< the layer of the rules being read: an index into StyleSheet::layers
    std::uint32_t anonymousLayers_ = 0;
    std::uint32_t container_ = 0;  ///< the @container of the rules being read: an index into containerQueries
    std::uint32_t scope_ = 0;      ///< the @scope of the rules being read: an index into scopes
};

// --------------------------------------------------------------------------------------------------- media ---

bool parseFeatureValue(const Token* t, std::size_t n, MediaFeature& f, float& out)
{
    while (n && t->type == TokenType::Whitespace) {
        ++t;
        --n;
    }
    while (n && t[n - 1].type == TokenType::Whitespace)
        --n;
    if (!n)
        return false;
    if (f.name == MediaFeature::Name::Resolution) {
        if (t->type == TokenType::Dimension) {
            out = t->unit == Unit::Dpi ? float(t->number / 96) : t->unit == Unit::Dpcm ? float(t->number * 2.54 / 96) : float(t->number);
            return true;
        }
        if (t->type == TokenType::Number) {
            out = float(t->number);
            return true;
        }
        return false;
    }
    if (f.name == MediaFeature::Name::AspectRatio) {
        if (n >= 3 && t[0].type == TokenType::Number) {
            std::size_t k = 1;
            while (k < n && t[k].type == TokenType::Whitespace)
                ++k;
            if (k < n && t[k].type == TokenType::Delim && t[k].delim == '/') {
                ++k;
                while (k < n && t[k].type == TokenType::Whitespace)
                    ++k;
                if (k < n && t[k].type == TokenType::Number && t[k].number != 0) {
                    out = float(t[0].number / t[k].number);
                    return true;
                }
            }
        }
        if (t->type == TokenType::Number) {
            out = float(t->number);
            return true;
        }
        return false;
    }
    if (t->type == TokenType::Ident) {
        f.keyword = asciiLower(t->text);
        return true;
    }
    LengthContext context;
    Length len;
    if (!parseLength(t, n, context, len) || len.kind != Length::Fixed)
        return false;
    out = len.px;
    return true;
}

MediaFeature::Name featureName(std::string_view name, MediaFeature::Op& op)
{
    using N = MediaFeature::Name;
    std::string n = asciiLower(name);
    op = MediaFeature::Op::Eq;
    if (n.compare(0, 4, "min-") == 0) {
        op = MediaFeature::Op::Ge;
        n = n.substr(4);
    } else if (n.compare(0, 4, "max-") == 0) {
        op = MediaFeature::Op::Le;
        n = n.substr(4);
    } else if (n.compare(0, 12, "-webkit-min-") == 0) {
        op = MediaFeature::Op::Ge;
        n = n.substr(12);
    } else if (n.compare(0, 12, "-webkit-max-") == 0) {
        op = MediaFeature::Op::Le;
        n = n.substr(12);
    }
    // inline-size and block-size: of a container (horizontal writing only).
    if (n == "width" || n == "device-width" || n == "inline-size")
        return N::Width;
    if (n == "height" || n == "device-height" || n == "block-size")
        return N::Height;
    if (n == "aspect-ratio" || n == "device-aspect-ratio")
        return N::AspectRatio;
    if (n == "orientation")
        return N::Orientation;
    if (n == "resolution" || n == "device-pixel-ratio")
        return N::Resolution;
    if (n == "prefers-color-scheme")
        return N::PrefersColorScheme;
    if (n == "prefers-reduced-motion")
        return N::PrefersReducedMotion;
    if (n == "hover" || n == "any-hover")
        return N::Hover;
    if (n == "pointer" || n == "any-pointer")
        return N::Pointer;
    if (n == "display-mode")
        return N::DisplayMode;
    if (n == "forced-colors")
        return N::ForcedColors;
    if (n == "prefers-contrast")
        return N::PrefersContrast;
    if (n == "color")
        return N::Color;
    if (n == "scripting")
        return N::Scripting;
    return N::Unknown;
}

MediaFeature::Op flip(MediaFeature::Op op)
{
    using O = MediaFeature::Op;
    switch (op) {
    case O::Lt: return O::Gt;
    case O::Le: return O::Ge;
    case O::Gt: return O::Lt;
    case O::Ge: return O::Le;
    default: return op;
    }
}

// The comparison operator at t[k] ("<", "<=", ">", ">=", "="); its length in tokens.
std::size_t readOp(const Token* t, std::size_t k, std::size_t n, MediaFeature::Op& op)
{
    using O = MediaFeature::Op;
    if (k >= n || t[k].type != TokenType::Delim)
        return 0;
    const char c = t[k].delim;
    const bool eq = k + 1 < n && t[k + 1].type == TokenType::Delim && t[k + 1].delim == '=';
    if (c == '<') {
        op = eq ? O::Le : O::Lt;
        return eq ? 2 : 1;
    }
    if (c == '>') {
        op = eq ? O::Ge : O::Gt;
        return eq ? 2 : 1;
    }
    if (c == '=') {
        op = O::Eq;
        return 1;
    }
    return 0;
}

bool parseFeature(const Token* t, std::size_t n, MediaFeature& f)
{
    // Inside the parentheses.
    std::size_t k = 0;
    while (k < n && t[k].type == TokenType::Whitespace)
        ++k;
    if (k >= n)
        return false;
    if (t[k].type == TokenType::Ident) {
        MediaFeature::Op op;
        f.name = featureName(t[k].text, op);
        std::size_t j = k + 1;
        while (j < n && t[j].type == TokenType::Whitespace)
            ++j;
        if (j >= n) {
            f.op = MediaFeature::Op::Exists;
            return true;
        }
        if (t[j].type == TokenType::Colon) {
            f.op = op;
            return parseFeatureValue(t + j + 1, n - j - 1, f, f.value);
        }
        // "width >= 600px"
        MediaFeature::Op rop;
        std::size_t used = readOp(t, j, n, rop);
        if (!used)
            return false;
        f.op = rop;
        return parseFeatureValue(t + j + used, n - j - used, f, f.value);
    }
    // "600px <= width" or "400px < width < 800px".
    std::size_t j = k;
    while (j < n && !(t[j].type == TokenType::Delim && (t[j].delim == '<' || t[j].delim == '>' || t[j].delim == '=')))
        ++j;
    MediaFeature::Op op1;
    std::size_t used = readOp(t, j, n, op1);
    if (!used)
        return false;
    std::size_t nameAt = j + used;
    while (nameAt < n && t[nameAt].type == TokenType::Whitespace)
        ++nameAt;
    if (nameAt >= n || t[nameAt].type != TokenType::Ident)
        return false;
    MediaFeature::Op ignored;
    f.name = featureName(t[nameAt].text, ignored);
    float first;
    if (!parseFeatureValue(t + k, j - k, f, first))
        return false;
    f.op = flip(op1);
    f.value = first;
    std::size_t rest = nameAt + 1;
    while (rest < n && t[rest].type == TokenType::Whitespace)
        ++rest;
    if (rest < n) {
        MediaFeature::Op op2;
        std::size_t used2 = readOp(t, rest, n, op2);
        if (!used2)
            return false;
        f.op2 = op2;
        return parseFeatureValue(t + rest + used2, n - rest - used2, f, f.value2);
    }
    return true;
}

bool compare(float actual, MediaFeature::Op op, float value)
{
    using O = MediaFeature::Op;
    switch (op) {
    case O::Eq: return std::abs(actual - value) < 0.01f;
    case O::Lt: return actual < value;
    case O::Le: return actual <= value + 0.001f;
    case O::Gt: return actual > value;
    case O::Ge: return actual >= value - 0.001f;
    case O::Exists: return actual != 0;
    }
    return false;
}

bool evaluateFeature(const MediaFeature& f, const MediaEnvironment& env)
{
    using N = MediaFeature::Name;
    float actual = 0;
    switch (f.name) {
    case N::Width: actual = env.width; break;
    case N::Height: actual = env.height; break;
    case N::AspectRatio: actual = env.height > 0 ? env.width / env.height : 0; break;
    case N::Resolution: actual = env.devicePixelRatio; break;
    case N::Color: actual = 8; break;
    case N::Orientation:
        return f.op == MediaFeature::Op::Exists || f.keyword == (env.height >= env.width ? "portrait" : "landscape");
    case N::PrefersColorScheme:
        return f.op == MediaFeature::Op::Exists || f.keyword == (env.dark ? "dark" : "light");
    case N::PrefersReducedMotion:
        return f.op == MediaFeature::Op::Exists ? env.reducedMotion : f.keyword == (env.reducedMotion ? "reduce" : "no-preference");
    case N::Hover:
        return f.op == MediaFeature::Op::Exists || f.keyword == "hover";
    case N::Pointer:
        return f.op == MediaFeature::Op::Exists || f.keyword == "fine";
    case N::DisplayMode:
        return f.keyword == "browser";
    case N::ForcedColors:
        return f.op != MediaFeature::Op::Exists && f.keyword == "none";
    case N::PrefersContrast:
        return f.op != MediaFeature::Op::Exists && f.keyword == "no-preference";
    case N::Scripting:
        return f.op == MediaFeature::Op::Exists || f.keyword == "enabled";
    case N::Unknown:
        return false;
    }
    if (!compare(actual, f.op, f.value))
        return false;
    // "a < width < b": the second comparison reads "width op2 b".
    if (f.op2 != MediaFeature::Op::Exists && !compare(actual, f.op2, f.value2))
        return false;
    return true;
}

}  // namespace

void setValueValidator(ValueValidator validator) { g_validator = validator; }

bool parseMediaQueryList(const Token* t, std::size_t n, MediaQueryList& out)
{
    std::size_t k = 0;
    while (k < n) {
        MediaQuery q;
        bool expectType = true;
        // Up to the next top-level comma.
        std::size_t end = k;
        int depth = 0;
        while (end < n) {
            if (t[end].type == TokenType::LeftParen || t[end].type == TokenType::Function)
                ++depth;
            else if (t[end].type == TokenType::RightParen)
                --depth;
            else if (t[end].type == TokenType::Comma && depth == 0)
                break;
            ++end;
        }
        bool sawOr = false;
        for (std::size_t j = k; j < end; ++j) {
            const Token& tok = t[j];
            if (tok.type == TokenType::Whitespace)
                continue;
            if (tok.type == TokenType::Ident) {
                std::string w = asciiLower(tok.text);
                if (w == "and")
                    continue;
                if (w == "or") {
                    sawOr = true;
                    continue;
                }
                if (w == "not" && expectType) {
                    q.negate = true;
                    continue;
                }
                if (w == "only" && expectType)
                    continue;
                if (expectType) {
                    q.type = w == "all" ? MediaQuery::Type::All : w == "screen" ? MediaQuery::Type::Screen
                             : w == "print" ? MediaQuery::Type::Print : MediaQuery::Type::Other;
                    expectType = false;
                    continue;
                }
                q.invalid = true;
                continue;
            }
            if (tok.type == TokenType::LeftParen) {
                std::size_t close = j;
                int d = 0;
                for (; close < end; ++close) {
                    if (t[close].type == TokenType::LeftParen || t[close].type == TokenType::Function)
                        ++d;
                    else if (t[close].type == TokenType::RightParen && --d == 0)
                        break;
                }
                // "(not (x))" and nested groups: taken as the inner feature.
                std::size_t ib = j + 1;
                while (ib < close && t[ib].type == TokenType::Whitespace)
                    ++ib;
                bool innerNot = false;
                if (ib < close && t[ib].type == TokenType::Ident && equalsIgnoringCase(t[ib].text, "not")) {
                    innerNot = true;
                    ++ib;
                    while (ib < close && t[ib].type == TokenType::Whitespace)
                        ++ib;
                }
                MediaFeature f;
                bool ok;
                if (ib < close && t[ib].type == TokenType::LeftParen) {
                    std::size_t ie = ib + 1;
                    int dd = 1;
                    while (ie < close && dd > 0) {
                        if (t[ie].type == TokenType::LeftParen)
                            ++dd;
                        else if (t[ie].type == TokenType::RightParen)
                            --dd;
                        if (dd > 0)
                            ++ie;
                    }
                    ok = parseFeature(t + ib + 1, ie - ib - 1, f);
                } else {
                    ok = parseFeature(t + ib, close - ib, f);
                }
                if (!ok)
                    q.invalid = true;
                else if (innerNot) {
                    // Keep "not (feature)" as a query of its own, negated.
                    MediaQuery nq;
                    nq.negate = true;
                    nq.features.push_back(f);
                    out.queries.push_back(nq);
                    q.invalid = true;
                    sawOr = true;
                } else {
                    if (sawOr && !q.features.empty()) {
                        out.queries.push_back(q);
                        q.features.clear();
                    }
                    q.features.push_back(f);
                }
                expectType = false;
                j = close;
                continue;
            }
            q.invalid = true;
        }
        if (!(q.invalid && sawOr))
            out.queries.push_back(std::move(q));
        k = end + 1;
    }
    return true;
}

MediaQueryList parseMediaQueryList(std::string_view text)
{
    MediaQueryList list;
    std::vector<Token> tokens;
    std::deque<std::string> storage;
    tokenize(text, tokens, storage);
    parseMediaQueryList(tokens.data(), tokens.size(), list);
    return list;
}

bool evaluate(const MediaQueryList& list, const MediaEnvironment& env)
{
    if (list.empty())
        return true;
    for (const MediaQuery& q : list.queries) {
        if (q.invalid)
            continue;
        bool match = q.type == MediaQuery::Type::All || (q.type == MediaQuery::Type::Screen && !env.print) ||
                     (q.type == MediaQuery::Type::Print && env.print);
        for (const MediaFeature& f : q.features)
            if (match && !evaluateFeature(f, env))
                match = false;
        if (q.negate)
            match = !match;
        if (match)
            return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------------- sheets ---

std::shared_ptr<StyleSheet> parseStyleSheet(std::string text, const Url& baseUrl, AtomTable& atoms)
{
    auto sheet = std::make_shared<StyleSheet>();
    sheet->baseUrl = baseUrl;
    sheet->source = std::move(text);
    tokenize(sheet->source, sheet->tokens, sheet->storage);
    sheet->tokens.reserve(sheet->tokens.size() + sheet->tokens.size() / 4 + 16);
    SheetParser(*sheet, atoms).run();
    return sheet;
}

const StyleSheet& userAgentStyleSheet()
{
    static std::shared_ptr<StyleSheet> sheet = [] {
        auto s = parseStyleSheet(std::string(kUserAgentStyleSheet, kUserAgentStyleSheetSize), Url::parse("about:blank"),
                                 staticAtoms());
        s->userAgent = true;
        return s;
    }();
    return *sheet;
}

const StyleSheet& quirksStyleSheet()
{
    // Tables do not inherit these in quirks mode, and a form has a bottom margin (as the quirks.css of browsers).
    static std::shared_ptr<StyleSheet> sheet = [] {
        auto s = parseStyleSheet("table { font-weight: initial; font-style: initial; font-variant: initial; font-size: initial;"
                                 " line-height: initial; white-space: initial; text-align: initial; }"
                                 " form { margin-bottom: 1em; }",
                                 Url::parse("about:blank"), staticAtoms());
        s->userAgent = true;
        return s;
    }();
    return *sheet;
}

// --------------------------------------------------------------------------------------- declaration blocks ---

DeclarationBlock* parseDeclarationBlock(std::string_view text, Document& doc)
{
    auto* block = new DeclarationBlock();
    block->source.assign(text.data(), text.size());
    tokenize(block->source, block->tokens, block->storage);
    DeclarationReader reader(block->tokens, block->decls, doc.atoms());
    const std::size_t n = block->tokens.size();
    std::size_t k = 0;
    while (k < n) {
        std::size_t j = k;
        while (j < n && block->tokens[j].type != TokenType::Semicolon) {
            if (block->tokens[j].type == TokenType::Function || block->tokens[j].type == TokenType::LeftParen)
                j = matching(block->tokens, j, n);
            ++j;
        }
        reader.declaration(k, std::min(j, n));
        k = j + 1;
    }
    return block;
}

void destroyDeclarationBlock(DeclarationBlock* block) { delete block; }

static std::string declarationText(const DeclarationBlock& block, const Declaration& d)
{
    std::string out;
    serializeTokens(block.tokens.data() + d.begin, d.count, out);
    return std::string(trimSpace(out));
}

/// The text of the declarations that `keep` takes. The longhands of one shorthand are that shorthand again, as it was
/// written, when all of them are kept.
template <class Keep>
static std::string blockText(const DeclarationBlock& block, Keep&& keep)
{
    std::string out;
    auto add = [&](std::string_view name, const std::string& value, bool important) {
        if (!out.empty())
            out += ' ';
        out += name;
        out += ": ";
        out += value;
        if (important)
            out += " !important";
        out += ';';
    };
    const std::vector<Declaration>& decls = block.decls;
    for (std::size_t i = 0; i < decls.size(); ++i) {
        const Declaration& d = decls[i];
        if (d.shorthand != PropertyId::Unknown) {
            std::size_t j = i;
            bool all = true;
            while (j < decls.size() && decls[j].shorthand == d.shorthand && decls[j].shorthandBegin == d.shorthandBegin) {
                all = all && keep(decls[j]);
                ++j;
            }
            if (all) {
                std::string value;
                serializeTokens(block.tokens.data() + d.shorthandBegin, d.shorthandCount, value);
                add(propertyName(d.shorthand), std::string(trimSpace(value)), d.important);
                i = j - 1;
                continue;
            }
        }
        if (keep(d))
            add(d.id == PropertyId::Custom ? d.custom.view() : propertyName(d.id), declarationText(block, d), d.important);
    }
    return out;
}

std::string serializeDeclarationBlock(const DeclarationBlock& block)
{
    return blockText(block, [](const Declaration&) { return true; });
}

std::string blockPropertyValue(const DeclarationBlock& block, std::string_view name)
{
    PropertyId id = propertyByName(name);
    for (auto it = block.decls.rbegin(); it != block.decls.rend(); ++it) {
        if (it->id == id && (id != PropertyId::Custom || it->custom.view() == name))
            return declarationText(block, *it);
    }
    if (isShorthand(id)) {
        // The shorthand as it was written.
        for (auto it = block.decls.rbegin(); it != block.decls.rend(); ++it)
            if (it->shorthand == id) {
                std::string value;
                serializeTokens(block.tokens.data() + it->shorthandBegin, it->shorthandCount, value);
                return std::string(trimSpace(value));
            }
        // A shorthand set as a whole: the values of its longhands, when they came from one declaration.
        std::string out;
        std::vector<Token> scratch = block.tokens;
        std::vector<PropertyId> longhands;
        Token probe;
        probe.type = TokenType::Ident;
        probe.text = "initial";
        scratch.push_back(probe);
        expandShorthand(id, scratch, std::uint32_t(scratch.size() - 1), 1,
                        [&](PropertyId p, std::uint32_t, std::uint32_t) { longhands.push_back(p); });
        std::string first;
        for (std::size_t k = 0; k < longhands.size(); ++k) {
            std::string v = blockPropertyValue(block, propertyName(longhands[k]));
            if (v.empty())
                return std::string();
            if (k == 0)
                first = v;
            else if (v != first && id != PropertyId::Font && id != PropertyId::Background && id != PropertyId::Border)
                return std::string();
        }
        return first;
    }
    return std::string();
}

bool blockPropertyImportant(const DeclarationBlock& block, std::string_view name)
{
    PropertyId id = propertyByName(name);
    for (auto it = block.decls.rbegin(); it != block.decls.rend(); ++it)
        if (it->id == id)
            return it->important;
    return false;
}

static std::string withoutProperty(const DeclarationBlock& block, std::string_view name)
{
    PropertyId id = propertyByName(name);
    // The longhands a shorthand covers go too.
    std::vector<PropertyId> covered{id};
    if (isShorthand(id)) {
        std::vector<Token> scratch;
        Token probe;
        probe.type = TokenType::Ident;
        probe.text = "initial";
        scratch.push_back(probe);
        expandShorthand(id, scratch, 0, 1, [&](PropertyId p, std::uint32_t, std::uint32_t) { covered.push_back(p); });
    }
    return blockText(block, [&](const Declaration& d) {
        return !(std::find(covered.begin(), covered.end(), d.id) != covered.end() &&
                 (d.id != PropertyId::Custom || d.custom.view() == name));
    });
}

void setInlineProperty(Element& element, std::string_view name, std::string_view value, bool important)
{
    std::string text = element.inlineStyle() ? withoutProperty(*element.inlineStyle(), name) : std::string();
    value = trimSpace(value);
    if (!value.empty()) {
        if (!text.empty())
            text += ' ';
        text += name;
        text += ": ";
        text += value;
        if (important)
            text += " !important";
        text += ';';
    }
    StyleObjectWrite allow(element.document());
    element.setAttribute(names::style_attr, text);
}

void removeInlineProperty(Element& element, std::string_view name)
{
    if (!element.inlineStyle())
        return;
    StyleObjectWrite allow(element.document());
    element.setAttribute(names::style_attr, withoutProperty(*element.inlineStyle(), name));
}

}  // namespace webkit::css
