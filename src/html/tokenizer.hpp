// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The HTML tokenizer. It reads the whole input as it has it and hands out one token at a time; the tree builder
// switches it into the raw text modes (script, style, title, textarea, ...) as the standard says. document.write
// puts text at the cursor.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace webkit {

struct HtmlToken
{
    enum Type : std::uint8_t
    {
        StartTag,
        EndTag,
        Character,
        Comment,
        Doctype,
        EndOfFile,
    };
    Type type = EndOfFile;
    bool selfClosing = false;
    bool forceQuirks = false;
    std::string name;  ///< tag or doctype name, lower case
    std::string data;  ///< text or comment; doctype: the public identifier
    std::vector<std::pair<std::string, std::string>> attributes;
    std::uint32_t attributeCount = 0;  ///< the attributes in use (the rest keep their buffers)

    void clear()
    {
        selfClosing = forceQuirks = false;
        name.clear();
        data.clear();
        attributeCount = 0;
    }
};

class HtmlTokenizer
{
public:
    enum class Mode : std::uint8_t
    {
        Data,
        RcData,     ///< title, textarea: references decoded, ends at the end tag
        RawText,    ///< style, xmp, iframe, noembed, noframes, noscript
        ScriptData,
        PlainText,
    };

    void append(std::string_view text) { input_.append(text.data(), text.size()); }
    /// Put text at the cursor (document.write from a running script).
    void insertAtCursor(std::string_view text) { input_.insert(pos_, text.data(), text.size()); }
    void finish() { finished_ = true; }
    bool finished() const { return finished_; }
    bool atEnd() const { return pos_ >= input_.size(); }

    /// The next token into `token`. EndOfFile at the end of the input.
    void next(HtmlToken& token);
    /// Set by the tree builder after a start tag; `endTag` is the tag that ends the raw text.
    void setMode(Mode mode, std::string_view endTag = {})
    {
        mode_ = mode;
        endTag_.assign(endTag.data(), endTag.size());
    }
    Mode mode() const { return mode_; }
    /// CDATA sections are allowed in foreign content (svg, math).
    void setAllowCdata(bool allow) { allowCdata_ = allow; }

    /// Decode the character reference at s[i] ('&'), append it to `out`, and return the bytes it used (0: none).
    static std::size_t decodeReference(std::string_view s, std::size_t i, bool inAttribute, std::string& out);

private:
    void readText(HtmlToken& token);
    void readRawText(HtmlToken& token, bool decode);
    bool readTag(HtmlToken& token);
    void readMarkupDeclaration(HtmlToken& token);
    void readBogusComment(HtmlToken& token);
    bool atAppropriateEndTag(std::size_t at) const;

    std::string input_;
    std::size_t pos_ = 0;
    Mode mode_ = Mode::Data;
    std::string endTag_;
    bool finished_ = false;
    bool allowCdata_ = false;
};

}  // namespace webkit
