// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The CSS tokenizer of CSS Syntax Level 3. A token's text points into the source or, when the source had escapes,
// into the storage the caller keeps; both must live as long as the tokens.
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace webkit::css {

enum class TokenType : std::uint8_t
{
    Ident,
    Function,
    AtKeyword,
    Hash,
    String,
    BadString,
    Url,
    BadUrl,
    Delim,
    Number,
    Percentage,
    Dimension,
    Whitespace,
    CDO,
    CDC,
    Colon,
    Semicolon,
    Comma,
    LeftBracket,
    RightBracket,
    LeftParen,
    RightParen,
    LeftBrace,
    RightBrace,
    End,
};

enum class Unit : std::uint8_t
{
    None,
    Px,
    Em,
    Rem,
    Ex,
    Ch,
    Vw,
    Vh,
    Vmin,
    Vmax,
    Cqw,  ///< also cqi
    Cqh,  ///< also cqb
    Cqmin,
    Cqmax,
    Pt,
    Pc,
    In,
    Cm,
    Mm,
    Q,
    Deg,
    Rad,
    Grad,
    Turn,
    S,
    Ms,
    Fr,
    Dppx,
    Dpi,
    Dpcm,
    Lh,
    Unknown,
};

struct Token
{
    TokenType type = TokenType::End;
    Unit unit = Unit::None;
    bool isInteger = false;
    bool hashIsId = false;  ///< a hash token that is a valid identifier (#foo, not #123)
    char delim = 0;
    double number = 0;
    std::string_view text;  ///< identifier, function name (without "("), string, url, hash (without "#"), unit
};

Unit unitFromName(std::string_view name);

/// Append the tokens of `source` to `out`. Escaped strings go into `storage`.
void tokenize(std::string_view source, std::vector<Token>& out, std::deque<std::string>& storage);

/// Write tokens back as CSS text (for custom properties, cssText and the like).
void serializeTokens(const Token* tokens, std::size_t count, std::string& out);

}  // namespace webkit::css
