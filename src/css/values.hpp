// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// CSS values from tokens: colors (names, hex, rgb, hsl, hwb, system colors), lengths with their units, calc(),
// min(), max() and clamp(). A length that depends on its containing block keeps its percentage for layout.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "css/tokenizer.hpp"

namespace webkit::css {

struct Color
{
    std::uint8_t r = 0, g = 0, b = 0, a = 0;
    static constexpr Color rgb(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255) { return {r, g, b, a}; }
    bool transparent() const { return a == 0; }
    friend bool operator==(Color x, Color y) { return x.r == y.r && x.g == y.g && x.b == y.b && x.a == y.a; }
    friend bool operator!=(Color x, Color y) { return !(x == y); }
};

/// A color from one value (a hash, an identifier or a function and its arguments). `currentColor` is set for the
/// keyword currentcolor (the caller uses the color property then).
bool parseColor(const Token* tokens, std::size_t count, Color& out, bool* currentColor = nullptr, bool dark = false);
bool isColorValue(const Token* tokens, std::size_t count);
bool isNamedColor(std::string_view name);
std::string serializeColor(Color c);

/// What a length resolves against.
struct LengthContext
{
    float fontSize = 16;      ///< em
    float rootFontSize = 16;  ///< rem
    float viewportWidth = 800;
    float viewportHeight = 600;
    float containerWidth = -1;   ///< cqw, cqi: of the nearest query container; negative: the viewport's
    float containerHeight = -1;  ///< cqh, cqb
    bool* usedViewport = nullptr;  ///< set to true when a length takes the size of the viewport (vw, vh, vmin, vmax)
    float lineHeight = 19.2f; ///< lh
    /// ch and ex: the advance of "0" and the x-height of the element's font, asked for when such a unit comes. Null:
    /// half of em.
    float (*fontUnit)(void* data, bool ex) = nullptr;
    void* fontUnitData = nullptr;
};

struct LengthExpression;

/// A length after units are applied: px plus a percentage of the basis. min(), max() and clamp() of terms that both
/// have parts keep an expression (a few terms) in `expr`.
struct Length
{
    enum Kind : std::uint8_t
    {
        Fixed,
        Percent,
        Calc,
        Auto,
        None,
        MinContent,
        MaxContent,
        FitContent,
        Expression,  ///< min/max/clamp of mixed terms
    };
    Kind kind = Auto;
    float px = 0;
    float percent = 0;
    const LengthExpression* expr = nullptr;

    static Length fixed(float v) { return Length{Fixed, v, 0, nullptr}; }
    static Length pct(float p) { return Length{Percent, 0, p, nullptr}; }
    static Length autoLength() { return Length{}; }
    bool isAuto() const { return kind == Auto; }
    bool isFixed() const { return kind == Fixed; }
    bool hasPercent() const { return kind == Percent || kind == Calc || kind == Expression; }
    bool isSpecified() const { return kind == Fixed || kind == Percent || kind == Calc || kind == Expression; }
    /// The value against `basis`; `fallback` for auto and the content keywords.
    float resolve(float basis, float fallback = 0) const;
};

struct LengthExpression
{
    enum Op : std::uint8_t
    {
        Min,
        Max,
        Clamp,
    };
    Op op;
    std::uint8_t count;
    float px[4];
    float percent[4];
};

/// Allocates the rare LengthExpression (in the style arena).
using ExpressionAllocator = LengthExpression* (*)(void* context);

/// A length or percentage from one value: a dimension, a percentage, 0, or calc()/min()/max()/clamp(). False when
/// the value is not one.
bool parseLength(const Token* tokens, std::size_t count, const LengthContext& context, Length& out,
                 bool allowUnitless = false, ExpressionAllocator alloc = nullptr, void* allocContext = nullptr);
/// A number, or calc() of numbers.
bool parseNumber(const Token* tokens, std::size_t count, double& out);
/// An angle in degrees.
bool parseAngle(const Token* tokens, std::size_t count, double& degrees);

/// The px of one unit, for the absolute and font-relative units.
float unitToPx(Unit unit, float value, const LengthContext& context);

/// The end of the value that starts at `begin` (a function runs to its closing parenthesis). White space before
/// it is skipped. Returns the index after the value.
std::size_t valueEnd(const Token* tokens, std::size_t begin, std::size_t end);

}  // namespace webkit::css
