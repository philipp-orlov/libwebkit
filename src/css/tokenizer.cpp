// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/tokenizer.hpp"

#include <cstdlib>

#include "base/string.hpp"

namespace webkit::css {

namespace {

bool isNameStart(unsigned char c) { return isAsciiAlpha(char(c)) || c == '_' || c >= 0x80; }
bool isName(unsigned char c) { return isNameStart(c) || isAsciiDigit(char(c)) || c == '-'; }
bool isNewline(char c) { return c == '\n' || c == '\r' || c == '\f'; }

class Lexer
{
public:
    Lexer(std::string_view s, std::vector<Token>& out, std::deque<std::string>& storage) : s_(s), out_(out), storage_(storage) {}

    void run()
    {
        while (i_ < s_.size())
            one();
    }

private:
    char at(std::size_t k) const { return i_ + k < s_.size() ? s_[i_ + k] : '\0'; }

    bool validEscape(std::size_t k) const { return at(k) == '\\' && !isNewline(at(k + 1)) && i_ + k + 1 < s_.size(); }

    bool startsIdent(std::size_t k) const
    {
        const auto c = static_cast<unsigned char>(at(k));
        if (c == '-') {
            const auto n = static_cast<unsigned char>(at(k + 1));
            return isNameStart(n) || n == '-' || validEscape(k + 1);
        }
        if (isNameStart(c))
            return true;
        return validEscape(k);
    }

    bool startsNumber(std::size_t k) const
    {
        const char c = at(k);
        if (c == '+' || c == '-')
            return isAsciiDigit(at(k + 1)) || (at(k + 1) == '.' && isAsciiDigit(at(k + 2)));
        if (c == '.')
            return isAsciiDigit(at(k + 1));
        return isAsciiDigit(c);
    }

    // Consume an escape after the backslash; append its UTF-8 to `out`.
    void escape(std::string& out)
    {
        if (i_ >= s_.size()) {
            appendUtf8(out, 0xFFFD);
            return;
        }
        if (isAsciiHex(s_[i_])) {
            std::uint32_t cp = 0;
            int n = 0;
            while (n < 6 && i_ < s_.size() && isAsciiHex(s_[i_])) {
                cp = cp * 16 + std::uint32_t(hexValue(s_[i_]));
                ++i_;
                ++n;
            }
            if (i_ < s_.size() && isAsciiSpace(s_[i_])) {
                if (s_[i_] == '\r' && at(1) == '\n')
                    ++i_;
                ++i_;
            }
            if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                cp = 0xFFFD;
            appendUtf8(out, cp);
            return;
        }
        std::size_t k = i_;
        nextCodePoint(s_, k);
        out.append(s_.data() + i_, k - i_);
        i_ = k;
    }

    // A name; the text is a view into the source when it has no escape.
    std::string_view name()
    {
        std::size_t start = i_;
        while (i_ < s_.size() && isName(static_cast<unsigned char>(s_[i_])))
            ++i_;
        if (!validEscape(0))
            return s_.substr(start, i_ - start);
        std::string& own = storage_.emplace_back(s_.substr(start, i_ - start));
        while (i_ < s_.size()) {
            if (isName(static_cast<unsigned char>(s_[i_]))) {
                own += s_[i_++];
            } else if (validEscape(0)) {
                ++i_;
                escape(own);
            } else {
                break;
            }
        }
        return own;
    }

    void number(Token& t)
    {
        std::size_t start = i_;
        t.isInteger = true;
        if (at(0) == '+' || at(0) == '-')
            ++i_;
        while (isAsciiDigit(at(0)))
            ++i_;
        if (at(0) == '.' && isAsciiDigit(at(1))) {
            t.isInteger = false;
            i_ += 2;
            while (isAsciiDigit(at(0)))
                ++i_;
        }
        if ((at(0) == 'e' || at(0) == 'E') &&
            (isAsciiDigit(at(1)) || ((at(1) == '+' || at(1) == '-') && isAsciiDigit(at(2))))) {
            t.isInteger = false;
            i_ += 2;
            while (isAsciiDigit(at(0)))
                ++i_;
        }
        std::string text(s_.substr(start, i_ - start));
        t.number = std::strtod(text.c_str(), nullptr);
    }

    void numeric()
    {
        Token t;
        number(t);
        if (startsIdent(0)) {
            t.type = TokenType::Dimension;
            t.text = name();
            t.unit = unitFromName(t.text);
        } else if (at(0) == '%') {
            ++i_;
            t.type = TokenType::Percentage;
        } else {
            t.type = TokenType::Number;
        }
        out_.push_back(t);
    }

    void string(char quote)
    {
        ++i_;
        std::size_t start = i_;
        // The common case: no escape, no newline.
        while (i_ < s_.size() && s_[i_] != quote && s_[i_] != '\\' && !isNewline(s_[i_]))
            ++i_;
        Token t;
        t.type = TokenType::String;
        if (i_ >= s_.size() || s_[i_] == quote) {
            t.text = s_.substr(start, i_ - start);
            if (i_ < s_.size())
                ++i_;
            out_.push_back(t);
            return;
        }
        std::string& own = storage_.emplace_back(s_.substr(start, i_ - start));
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == quote) {
                ++i_;
                break;
            }
            if (isNewline(c)) {
                t.type = TokenType::BadString;
                break;
            }
            if (c == '\\') {
                ++i_;
                if (i_ >= s_.size())
                    break;
                if (isNewline(s_[i_])) {
                    if (s_[i_] == '\r' && at(1) == '\n')
                        ++i_;
                    ++i_;
                    continue;
                }
                escape(own);
                continue;
            }
            own += c;
            ++i_;
        }
        t.text = own;
        out_.push_back(t);
    }

    void url()
    {
        // After "url(".
        while (i_ < s_.size() && isAsciiSpace(s_[i_]))
            ++i_;
        std::size_t start = i_;
        std::size_t end = s_.size();
        std::string* own = nullptr;
        Token t;
        t.type = TokenType::Url;
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == ')') {
                end = i_;
                ++i_;
                break;
            }
            if (isAsciiSpace(c)) {
                std::size_t end = i_;
                while (i_ < s_.size() && isAsciiSpace(s_[i_]))
                    ++i_;
                if (i_ >= s_.size() || s_[i_] == ')') {
                    if (!own)
                        t.text = s_.substr(start, end - start);
                    if (i_ < s_.size())
                        ++i_;
                    if (own)
                        t.text = *own;
                    out_.push_back(t);
                    return;
                }
                badUrl();
                return;
            }
            if (c == '"' || c == '\'' || c == '(') {
                badUrl();
                return;
            }
            if (c == '\\') {
                if (!validEscape(0)) {
                    badUrl();
                    return;
                }
                if (!own)
                    own = &storage_.emplace_back(s_.substr(start, i_ - start));
                ++i_;
                escape(*own);
                continue;
            }
            if (own)
                *own += c;
            ++i_;
        }
        t.text = own ? std::string_view(*own) : s_.substr(start, end - start);
        out_.push_back(t);
    }

    void badUrl()
    {
        while (i_ < s_.size() && s_[i_] != ')') {
            if (validEscape(0))
                ++i_;
            ++i_;
        }
        if (i_ < s_.size())
            ++i_;
        Token t;
        t.type = TokenType::BadUrl;
        out_.push_back(t);
    }

    void identLike()
    {
        std::string_view n = name();
        Token t;
        if (at(0) == '(') {
            ++i_;
            if (equalsIgnoringCase(n, "url")) {
                std::size_t k = i_;
                while (k < s_.size() && isAsciiSpace(s_[k]))
                    ++k;
                if (k >= s_.size() || (s_[k] != '"' && s_[k] != '\'')) {
                    url();
                    return;
                }
            }
            t.type = TokenType::Function;
        } else {
            t.type = TokenType::Ident;
        }
        t.text = n;
        out_.push_back(t);
    }

    void simple(TokenType type)
    {
        Token t;
        t.type = type;
        out_.push_back(t);
        ++i_;
    }

    void delim(char c)
    {
        Token t;
        t.type = TokenType::Delim;
        t.delim = c;
        out_.push_back(t);
        ++i_;
    }

    void one()
    {
        const char c = s_[i_];
        if (c == '/' && at(1) == '*') {
            std::size_t end = s_.find("*/", i_ + 2);
            i_ = end == std::string_view::npos ? s_.size() : end + 2;
            return;
        }
        if (isAsciiSpace(c)) {
            while (i_ < s_.size() && isAsciiSpace(s_[i_]))
                ++i_;
            if (out_.empty() || out_.back().type != TokenType::Whitespace) {
                Token t;
                t.type = TokenType::Whitespace;
                out_.push_back(t);
            }
            return;
        }
        switch (c) {
        case '"':
        case '\'':
            string(c);
            return;
        case '#':
            if (isName(static_cast<unsigned char>(at(1))) || validEscape(1)) {
                ++i_;
                Token t;
                t.type = TokenType::Hash;
                t.hashIsId = startsIdent(0);
                t.text = name();
                out_.push_back(t);
                return;
            }
            delim(c);
            return;
        case '(':
            simple(TokenType::LeftParen);
            return;
        case ')':
            simple(TokenType::RightParen);
            return;
        case '[':
            simple(TokenType::LeftBracket);
            return;
        case ']':
            simple(TokenType::RightBracket);
            return;
        case '{':
            simple(TokenType::LeftBrace);
            return;
        case '}':
            simple(TokenType::RightBrace);
            return;
        case ',':
            simple(TokenType::Comma);
            return;
        case ':':
            simple(TokenType::Colon);
            return;
        case ';':
            simple(TokenType::Semicolon);
            return;
        case '+':
        case '.':
            if (startsNumber(0)) {
                numeric();
                return;
            }
            delim(c);
            return;
        case '-':
            if (startsNumber(0)) {
                numeric();
                return;
            }
            if (at(1) == '-' && at(2) == '>') {
                i_ += 3;
                Token t;
                t.type = TokenType::CDC;
                out_.push_back(t);
                return;
            }
            if (startsIdent(0)) {
                identLike();
                return;
            }
            delim(c);
            return;
        case '<':
            if (at(1) == '!' && at(2) == '-' && at(3) == '-') {
                i_ += 4;
                Token t;
                t.type = TokenType::CDO;
                out_.push_back(t);
                return;
            }
            delim(c);
            return;
        case '@':
            if (startsIdent(1)) {
                ++i_;
                Token t;
                t.type = TokenType::AtKeyword;
                t.text = name();
                out_.push_back(t);
                return;
            }
            delim(c);
            return;
        case '\\':
            if (validEscape(0)) {
                identLike();
                return;
            }
            delim(c);
            return;
        default:
            break;
        }
        if (isAsciiDigit(c)) {
            numeric();
            return;
        }
        if (isNameStart(static_cast<unsigned char>(c))) {
            identLike();
            return;
        }
        delim(c);
    }

    std::string_view s_;
    std::size_t i_ = 0;
    std::vector<Token>& out_;
    std::deque<std::string>& storage_;
};

}  // namespace

Unit unitFromName(std::string_view n)
{
    struct Entry
    {
        const char* name;
        Unit unit;
    };
    static const Entry table[] = {{"px", Unit::Px},     {"em", Unit::Em},     {"rem", Unit::Rem},   {"ex", Unit::Ex},
                                  {"ch", Unit::Ch},     {"vw", Unit::Vw},     {"vh", Unit::Vh},     {"vmin", Unit::Vmin},
                                  {"vmax", Unit::Vmax}, {"pt", Unit::Pt},     {"pc", Unit::Pc},     {"in", Unit::In},
                                  {"cm", Unit::Cm},     {"mm", Unit::Mm},     {"q", Unit::Q},       {"deg", Unit::Deg},
                                  {"rad", Unit::Rad},   {"grad", Unit::Grad}, {"turn", Unit::Turn}, {"s", Unit::S},
                                  {"ms", Unit::Ms},     {"fr", Unit::Fr},     {"dppx", Unit::Dppx}, {"x", Unit::Dppx},
                                  {"dpi", Unit::Dpi},   {"dpcm", Unit::Dpcm}, {"lh", Unit::Lh},     {"svw", Unit::Vw},
                                  {"lvw", Unit::Vw},    {"dvw", Unit::Vw},    {"svh", Unit::Vh},    {"lvh", Unit::Vh},
                                  {"dvh", Unit::Vh},    {"cqw", Unit::Cqw},   {"cqh", Unit::Cqh},    {"rlh", Unit::Lh},
                                  {"cqi", Unit::Cqw},   {"cqb", Unit::Cqh},   {"cqmin", Unit::Cqmin}, {"cqmax", Unit::Cqmax},    {"svmin", Unit::Vmin}, {"dvmin", Unit::Vmin},
                                  {"svmax", Unit::Vmax}, {"dvmax", Unit::Vmax}, {"ic", Unit::Ch},   {"cap", Unit::Ex}};
    for (const Entry& e : table)
        if (equalsIgnoringCase(n, e.name))
            return e.unit;
    return Unit::Unknown;
}

void tokenize(std::string_view source, std::vector<Token>& out, std::deque<std::string>& storage)
{
    Lexer(source, out, storage).run();
}

namespace {

/// A name as CSS writes it (CSSOM, serialize an identifier): characters that would end it or change its kind are
/// escaped. A hash name may start with a digit.
void serializeName(std::string_view name, std::string& out, bool identifier)
{
    static const char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        const bool digit = c >= '0' && c <= '9';
        if (c >= 0x80 || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c == '-' && !(identifier && i == 0 && name.size() == 1)) ||
            (digit && !(identifier && (i == 0 || (i == 1 && name[0] == '-'))))) {
            out += char(c);
        } else if (digit || c < 0x20 || c == 0x7F) {
            out += '\\';
            if (c >= 0x10)
                out += hex[c >> 4];
            out += hex[c & 15];
            out += ' ';
        } else {
            out += '\\';
            out += char(c);
        }
    }
}

}  // namespace

void serializeTokens(const Token* tokens, std::size_t count, std::string& out)
{
    for (std::size_t k = 0; k < count; ++k) {
        const Token& t = tokens[k];
        // White space is a token of its own: add a space only where two tokens would read as one.
        if (k > 0) {
            auto wordLike = [](TokenType type) {
                return type == TokenType::Ident || type == TokenType::Number || type == TokenType::Dimension ||
                       type == TokenType::Percentage || type == TokenType::Hash || type == TokenType::AtKeyword;
            };
            const TokenType prev = tokens[k - 1].type;
            // "#" and "@" do not join the word before them ("i#a" is one compound selector).
            const bool joins = wordLike(t.type) && t.type != TokenType::Hash && t.type != TokenType::AtKeyword;
            if (wordLike(prev) && (joins || t.type == TokenType::Function || t.type == TokenType::Url))
                out += ' ';
        }
        switch (t.type) {
        case TokenType::Ident:
            serializeName(t.text, out, true);
            break;
        case TokenType::Function:
            serializeName(t.text, out, true);
            out += '(';
            break;
        case TokenType::AtKeyword:
            out += '@';
            serializeName(t.text, out, true);
            break;
        case TokenType::Hash:
            out += '#';
            serializeName(t.text, out, t.hashIsId);
            break;
        case TokenType::String:
        case TokenType::BadString:
            out += '"';
            for (char c : t.text) {
                if (c == '"' || c == '\\')
                    out += '\\';
                out += c;
            }
            out += '"';
            break;
        case TokenType::Url:
            out += "url(\"";
            out += t.text;
            out += "\")";
            break;
        case TokenType::BadUrl:
            out += "url()";
            break;
        case TokenType::Delim:
            out += t.delim;
            break;
        case TokenType::Number:
            out += formatNumber(t.number);
            break;
        case TokenType::Percentage:
            out += formatNumber(t.number);
            out += '%';
            break;
        case TokenType::Dimension:
            out += formatNumber(t.number);
            out += t.text;
            break;
        case TokenType::Whitespace:
            out += ' ';
            break;
        case TokenType::CDO:
            out += "<!--";
            break;
        case TokenType::CDC:
            out += "-->";
            break;
        case TokenType::Colon:
            out += ':';
            break;
        case TokenType::Semicolon:
            out += ';';
            break;
        case TokenType::Comma:
            out += ',';
            break;
        case TokenType::LeftBracket:
            out += '[';
            break;
        case TokenType::RightBracket:
            out += ']';
            break;
        case TokenType::LeftParen:
            out += '(';
            break;
        case TokenType::RightParen:
            out += ')';
            break;
        case TokenType::LeftBrace:
            out += '{';
            break;
        case TokenType::RightBrace:
            out += '}';
            break;
        case TokenType::End:
            break;
        }
    }
}

}  // namespace webkit::css
