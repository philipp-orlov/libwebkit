// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "html/tokenizer.hpp"

#include <algorithm>
#include <cstring>

#include "base/string.hpp"
#include "html/entities.hpp"

namespace webkit {

const Entity* findEntity(std::string_view name)
{
    const Entity* b = entitiesBegin();
    const Entity* e = entitiesEnd();
    const Entity* it = std::lower_bound(b, e, name, [](const Entity& x, std::string_view n) { return std::string_view(x.name) < n; });
    return it != e && std::string_view(it->name) == name ? it : nullptr;
}

namespace {

// Numeric references to 0x80..0x9F mean windows-1252.
const std::uint16_t kC1Replacements[32] = {0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                           0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D,   0x017D, 0x8F,
                                           0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                           0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178};

bool isAlnum(char c) { return isAsciiAlpha(c) || isAsciiDigit(c); }

}  // namespace

std::size_t HtmlTokenizer::decodeReference(std::string_view s, std::size_t i, bool inAttribute, std::string& out)
{
    std::size_t j = i + 1;
    if (j >= s.size())
        return 0;
    if (s[j] == '#') {
        ++j;
        bool hex = false;
        if (j < s.size() && (s[j] == 'x' || s[j] == 'X')) {
            hex = true;
            ++j;
        }
        std::size_t start = j;
        std::uint32_t cp = 0;
        while (j < s.size() && (hex ? isAsciiHex(s[j]) : isAsciiDigit(s[j]))) {
            if (cp < 0x110000)
                cp = cp * (hex ? 16 : 10) + std::uint32_t(hexValue(s[j]));
            ++j;
        }
        if (j == start)
            return 0;
        if (j < s.size() && s[j] == ';')
            ++j;
        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            cp = 0xFFFD;
        else if (cp >= 0x80 && cp <= 0x9F)
            cp = kC1Replacements[cp - 0x80];
        appendUtf8(out, cp);
        return j - i;
    }
    if (!isAlnum(s[j]))
        return 0;
    // The longest name that is an entity.
    std::size_t end = j;
    while (end < s.size() && end - j < 32 && isAlnum(s[end]))
        ++end;
    if (end < s.size() && s[end] == ';') {
        if (const Entity* e = findEntity(s.substr(j, end + 1 - j))) {
            out += e->value;
            return end + 1 - i;
        }
    }
    for (std::size_t k = end; k > j; --k) {
        const Entity* e = findEntity(s.substr(j, k - j));
        if (!e)
            continue;
        // A legacy reference in an attribute stays as it is when a letter, a digit or "=" follows it.
        if (inAttribute && k < s.size() && (isAlnum(s[k]) || s[k] == '='))
            return 0;
        out += e->value;
        return k - i;
    }
    return 0;
}

void HtmlTokenizer::next(HtmlToken& token)
{
    token.clear();
    if (pos_ >= input_.size()) {
        token.type = HtmlToken::EndOfFile;
        return;
    }
    switch (mode_) {
    case Mode::RcData:
        readRawText(token, true);
        return;
    case Mode::RawText:
    case Mode::ScriptData:
        readRawText(token, false);
        return;
    case Mode::PlainText:
        token.type = HtmlToken::Character;
        token.data.assign(input_, pos_, std::string::npos);
        pos_ = input_.size();
        return;
    case Mode::Data:
        break;
    }
    if (input_[pos_] == '<') {
        const std::size_t save = pos_;
        if (readTag(token))
            return;
        pos_ = save;
        // A "<" that starts no tag is text.
        token.clear();
        token.type = HtmlToken::Character;
        token.data += '<';
        ++pos_;
        readText(token);
        return;
    }
    token.type = HtmlToken::Character;
    readText(token);
}

void HtmlTokenizer::readText(HtmlToken& token)
{
    token.type = HtmlToken::Character;
    while (pos_ < input_.size()) {
        const char c = input_[pos_];
        if (c == '<')
            break;
        if (c == '&') {
            std::size_t used = decodeReference(input_, pos_, false, token.data);
            if (used) {
                pos_ += used;
                continue;
            }
        }
        if (c == '\r') {
            // CR LF and lone CR become LF.
            token.data += '\n';
            ++pos_;
            if (pos_ < input_.size() && input_[pos_] == '\n')
                ++pos_;
            continue;
        }
        if (c == 0) {
            ++pos_;
            continue;
        }
        // Copy a run of plain bytes at once (an "&" that starts no reference is one of them).
        std::size_t run = c == '&' ? pos_ + 1 : pos_;
        while (run < input_.size() && input_[run] != '<' && input_[run] != '&' && input_[run] != '\r' && input_[run] != 0)
            ++run;
        token.data.append(input_, pos_, run - pos_);
        pos_ = run;
    }
}

bool HtmlTokenizer::atAppropriateEndTag(std::size_t at) const
{
    // "</" + the tag name + white space, "/" or ">".
    if (at + 2 + endTag_.size() > input_.size() || input_[at] != '<' || input_[at + 1] != '/')
        return false;
    for (std::size_t k = 0; k < endTag_.size(); ++k)
        if (toAsciiLower(input_[at + 2 + k]) != endTag_[k])
            return false;
    const std::size_t after = at + 2 + endTag_.size();
    if (after >= input_.size())
        return true;
    const char c = input_[after];
    return isAsciiSpace(c) || c == '/' || c == '>';
}

void HtmlTokenizer::readRawText(HtmlToken& token, bool decode)
{
    if (atAppropriateEndTag(pos_)) {
        mode_ = Mode::Data;
        readTag(token);
        return;
    }
    token.type = HtmlToken::Character;
    while (pos_ < input_.size()) {
        if (input_[pos_] == '<' && atAppropriateEndTag(pos_))
            return;
        const char c = input_[pos_];
        if (decode && c == '&') {
            std::size_t used = decodeReference(input_, pos_, false, token.data);
            if (used) {
                pos_ += used;
                continue;
            }
        }
        if (c == '\r') {
            token.data += '\n';
            ++pos_;
            if (pos_ < input_.size() && input_[pos_] == '\n')
                ++pos_;
            continue;
        }
        if (c == 0) {
            token.data += "\xEF\xBF\xBD";
            ++pos_;
            continue;
        }
        token.data += c;
        ++pos_;
    }
}

bool HtmlTokenizer::readTag(HtmlToken& token)
{
    // input_[pos_] is '<'.
    std::size_t p = pos_ + 1;
    if (p >= input_.size())
        return false;
    const char c = input_[p];
    if (c == '!') {
        pos_ = p + 1;
        readMarkupDeclaration(token);
        return true;
    }
    if (c == '?') {
        pos_ = p;
        readBogusComment(token);
        return true;
    }
    bool end = false;
    if (c == '/') {
        end = true;
        ++p;
        if (p >= input_.size())
            return false;
        if (input_[p] == '>') {
            // "</>" is dropped.
            pos_ = p + 1;
            token.type = HtmlToken::Character;
            return true;
        }
        if (!isAsciiAlpha(input_[p])) {
            pos_ = p;
            readBogusComment(token);
            return true;
        }
    } else if (!isAsciiAlpha(c)) {
        return false;
    }
    token.type = end ? HtmlToken::EndTag : HtmlToken::StartTag;
    while (p < input_.size() && !isAsciiSpace(input_[p]) && input_[p] != '/' && input_[p] != '>') {
        const char ch = input_[p];
        if (ch == 0)
            token.name += "\xEF\xBF\xBD";
        else
            token.name += toAsciiLower(ch);
        ++p;
    }
    // Attributes.
    while (true) {
        while (p < input_.size() && (isAsciiSpace(input_[p]) || input_[p] == '/')) {
            if (input_[p] == '/' && p + 1 < input_.size() && input_[p + 1] == '>') {
                token.selfClosing = true;
                pos_ = p + 2;
                return true;
            }
            ++p;
        }
        if (p >= input_.size()) {
            // A tag cut off by the end of the input is dropped.
            pos_ = p;
            token.type = HtmlToken::Character;
            token.name.clear();
            token.attributeCount = 0;
            return true;
        }
        if (input_[p] == '>') {
            pos_ = p + 1;
            return true;
        }
        // An attribute name.
        if (token.attributeCount == token.attributes.size())
            token.attributes.emplace_back();
        auto& attr = token.attributes[token.attributeCount];
        attr.first.clear();
        attr.second.clear();
        do {
            attr.first += toAsciiLower(input_[p]);
            ++p;
        } while (p < input_.size() && !isAsciiSpace(input_[p]) && input_[p] != '/' && input_[p] != '>' && input_[p] != '=');
        while (p < input_.size() && isAsciiSpace(input_[p]))
            ++p;
        if (p < input_.size() && input_[p] == '=') {
            ++p;
            while (p < input_.size() && isAsciiSpace(input_[p]))
                ++p;
            if (p < input_.size() && (input_[p] == '"' || input_[p] == '\'')) {
                const char quote = input_[p++];
                while (p < input_.size() && input_[p] != quote) {
                    if (input_[p] == '&') {
                        std::size_t used = decodeReference(input_, p, true, attr.second);
                        if (used) {
                            p += used;
                            continue;
                        }
                    }
                    if (input_[p] == '\r') {
                        attr.second += '\n';
                        ++p;
                        if (p < input_.size() && input_[p] == '\n')
                            ++p;
                        continue;
                    }
                    attr.second += input_[p++];
                }
                if (p < input_.size())
                    ++p;
            } else {
                while (p < input_.size() && !isAsciiSpace(input_[p]) && input_[p] != '>') {
                    if (input_[p] == '&') {
                        std::size_t used = decodeReference(input_, p, true, attr.second);
                        if (used) {
                            p += used;
                            continue;
                        }
                    }
                    attr.second += input_[p++];
                }
            }
        }
        // The first of two attributes with the same name wins.
        bool duplicate = false;
        for (std::uint32_t k = 0; k < token.attributeCount; ++k)
            if (token.attributes[k].first == attr.first)
                duplicate = true;
        if (!duplicate)
            ++token.attributeCount;
    }
}

void HtmlTokenizer::readBogusComment(HtmlToken& token)
{
    token.type = HtmlToken::Comment;
    std::size_t end = input_.find('>', pos_);
    if (end == std::string::npos)
        end = input_.size();
    token.data.assign(input_, pos_, end - pos_);
    pos_ = end < input_.size() ? end + 1 : end;
}

void HtmlTokenizer::readMarkupDeclaration(HtmlToken& token)
{
    // After "<!".
    if (input_.compare(pos_, 2, "--") == 0) {
        token.type = HtmlToken::Comment;
        std::size_t start = pos_ + 2;
        // "<!-->" and "<!--->" are empty comments.
        if (input_.compare(start, 1, ">") == 0) {
            pos_ = start + 1;
            return;
        }
        if (input_.compare(start, 2, "->") == 0) {
            pos_ = start + 2;
            return;
        }
        std::size_t end = input_.find("--", start);
        while (end != std::string::npos) {
            if (input_.compare(end + 2, 1, ">") == 0) {
                token.data.assign(input_, start, end - start);
                pos_ = end + 3;
                return;
            }
            if (input_.compare(end + 2, 2, "!>") == 0) {
                token.data.assign(input_, start, end - start);
                pos_ = end + 4;
                return;
            }
            end = input_.find("--", end + 1);
        }
        token.data.assign(input_, start, std::string::npos);
        pos_ = input_.size();
        return;
    }
    if (input_.size() - pos_ >= 7 && equalsIgnoringCase(std::string_view(input_).substr(pos_, 7), "doctype")) {
        token.type = HtmlToken::Doctype;
        std::size_t p = pos_ + 7;
        while (p < input_.size() && isAsciiSpace(input_[p]))
            ++p;
        while (p < input_.size() && !isAsciiSpace(input_[p]) && input_[p] != '>')
            token.name += toAsciiLower(input_[p++]);
        std::size_t end = input_.find('>', p);
        if (end == std::string::npos)
            end = input_.size();
        std::string rest = asciiLower(std::string_view(input_).substr(p, end - p));
        // The public identifier: enough to tell the quirks mode doctypes.
        std::size_t q = rest.find("public");
        if (q != std::string::npos) {
            std::size_t open = rest.find_first_of("\"'", q);
            if (open != std::string::npos) {
                std::size_t close = rest.find(rest[open], open + 1);
                token.data = rest.substr(open + 1, close == std::string::npos ? std::string::npos : close - open - 1);
            }
        }
        if (token.name.empty())
            token.forceQuirks = true;
        pos_ = end < input_.size() ? end + 1 : end;
        return;
    }
    if (allowCdata_ && input_.compare(pos_, 7, "[CDATA[") == 0) {
        std::size_t end = input_.find("]]>", pos_ + 7);
        token.type = HtmlToken::Character;
        token.data.assign(input_, pos_ + 7, end == std::string::npos ? std::string::npos : end - pos_ - 7);
        pos_ = end == std::string::npos ? input_.size() : end + 3;
        return;
    }
    readBogusComment(token);
}

}  // namespace webkit
