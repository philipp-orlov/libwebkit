// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Style sheets and declaration blocks. A sheet keeps its tokens; a declaration is a property and a range of them,
// so the cascade reads values without parsing text again. Shorthands are split into longhands here, unless they
// hold var(), which can only be resolved per element. Media queries, @supports, @import, @font-face, @layer,
// @container, @property, the end keyframes of @keyframes and CSS nesting are read; @page is skipped.
#pragma once

#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/atom.hpp"
#include "base/url.hpp"
#include "css/properties.hpp"
#include "css/selector.hpp"

namespace webkit {
class Document;
class Element;
}

namespace webkit::css {

struct Declaration
{
    PropertyId id = PropertyId::Unknown;
    bool important = false;
    bool hasVar = false;
    Atom custom;  ///< the name of a custom property (--name)
    std::uint32_t begin = 0;
    std::uint32_t count = 0;
    /// A longhand that came from a shorthand: the shorthand and the tokens of its value (for the text of the block).
    PropertyId shorthand = PropertyId::Unknown;
    std::uint32_t shorthandBegin = 0;
    std::uint32_t shorthandCount = 0;
};

/// A style attribute (element.style).
struct DeclarationBlock
{
    std::string source;
    std::deque<std::string> storage;
    std::vector<Token> tokens;
    std::vector<Declaration> decls;
};

DeclarationBlock* parseDeclarationBlock(std::string_view text, Document& doc);
void destroyDeclarationBlock(DeclarationBlock* block);
std::string serializeDeclarationBlock(const DeclarationBlock& block);
/// The value of a property in the block, as text ("" when it is not set).
std::string blockPropertyValue(const DeclarationBlock& block, std::string_view name);
bool blockPropertyImportant(const DeclarationBlock& block, std::string_view name);
/// element.style.setProperty and removeProperty: they rewrite the style attribute.
void setInlineProperty(Element& element, std::string_view name, std::string_view value, bool important);
void removeInlineProperty(Element& element, std::string_view name);

// ----------------------------------------------------------------------------------------------- media ---

struct MediaFeature
{
    enum class Name : std::uint8_t
    {
        Width,
        Height,
        AspectRatio,
        Orientation,
        Resolution,
        PrefersColorScheme,
        PrefersReducedMotion,
        Hover,
        Pointer,
        DisplayMode,
        ForcedColors,
        PrefersContrast,
        Color,
        Scripting,
        Unknown,
    };
    enum class Op : std::uint8_t
    {
        Exists,
        Eq,
        Lt,
        Le,
        Gt,
        Ge,
    };
    Name name = Name::Unknown;
    Op op = Op::Exists;
    float value = 0;      ///< px, dppx, or a ratio
    std::string keyword;  ///< for keyword features
    Op op2 = Op::Exists;  ///< the second half of "a < width < b"
    float value2 = 0;
};

struct MediaQuery
{
    bool negate = false;
    bool invalid = false;
    enum class Type : std::uint8_t
    {
        All,
        Screen,
        Print,
        Other,
    } type = Type::All;
    std::vector<MediaFeature> features;  ///< all must hold
};

/// An empty list matches everything.
struct MediaQueryList
{
    std::vector<MediaQuery> queries;
    bool empty() const { return queries.empty(); }
};

struct MediaEnvironment
{
    float width = 800;
    float height = 600;
    float devicePixelRatio = 1;
    bool dark = false;
    bool print = false;
    bool reducedMotion = false;
};

bool parseMediaQueryList(const Token* tokens, std::size_t count, MediaQueryList& out);
MediaQueryList parseMediaQueryList(std::string_view text);
bool evaluate(const MediaQueryList& list, const MediaEnvironment& env);

// ---------------------------------------------------------------------------------------------- sheets ---

struct StyleSheet;

struct StyleRule
{
    SelectorList selectors;
    std::uint32_t declBegin = 0;
    std::uint32_t declCount = 0;
    std::uint32_t condition = 0;  ///< index into StyleSheet::conditions; 0: none
    std::uint32_t layer = 0;      ///< index into StyleSheet::layers; 0: no layer
    std::uint32_t container = 0;  ///< index into StyleSheet::containerQueries; 0: none
    std::uint32_t scope = 0;      ///< index into StyleSheet::scopes; 0: none
};

/// An @scope rule: the rules in it apply to the elements in a scope root (an element that matches `root`, with its
/// descendants), and not to a limit (a descendant of the root that matches `limit`) or what it holds.
struct ScopeRule
{
    SelectorList root;
    SelectorList limit;
    std::uint32_t parent = 0;  ///< an @scope around this one, which must hold too
};

/// An @container rule: the rules in it apply when the nearest container of the name (any, when empty) has a size
/// that meets the condition.
struct ContainerQuery
{
    std::string name;
    MediaQueryList media;     ///< width and height are those of the container's content box
    std::uint32_t parent = 0;  ///< an @container around this one, which must hold too
};

/// An @keyframes rule: the declarations of each keyframe, in the order of the rule.
struct KeyframesRule
{
    struct Frame
    {
        float offset = 0;  ///< 0..1
        std::uint32_t begin = 0, count = 0;  ///< a range of StyleSheet::decls
    };
    std::string name;
    std::uint32_t condition = 0;
    std::vector<Frame> frames;
};

/// An @property rule: a registered custom property.
struct PropertyRule
{
    std::string name;  ///< with its "--"
    bool inherits = true;
    std::uint32_t initialBegin = 0;  ///< the initial value: a range of StyleSheet::tokens
    std::uint32_t initialCount = 0;  ///< 0: none
};

/// One name of an @font-feature-values rule (`@font-feature-values Inter { @styleset { disambiguation: 2; } }`).
struct FontFeatureValue
{
    std::string family;  ///< in lowercase
    std::string kind;    ///< styleset, character-variant, stylistic, swash, ornaments, annotation
    std::string name;
    std::vector<int> values;
};

struct ImportRule
{
    Url url;
    MediaQueryList media;
    std::uint32_t condition = 0;
    std::shared_ptr<StyleSheet> sheet;  ///< filled in by the loader
};

struct FontFaceRule
{
    std::string family;
    std::vector<Url> sources;
    int weight = 400;
    int weightMax = -1;  ///< the end of a range of weights (a variable font: `font-weight: 200 900`); 0 for one weight;
                         ///< -1: the rule has no font-weight, the font has the weights of its own weight axis
    float sizeAdjust = 1;  ///< size-adjust: the glyphs and the metrics of the font are this much of the font size
    bool italic = false;
    std::vector<std::pair<char32_t, char32_t>> ranges;  ///< unicode-range, first and last; empty for all characters
};

struct StyleSheet
{
    Url baseUrl;
    std::string source;
    std::deque<std::string> storage;
    std::vector<Token> tokens;
    std::vector<Declaration> decls;
    std::vector<StyleRule> rules;
    std::vector<std::vector<MediaQueryList>> conditions{1};  ///< all lists of an entry must match
    /// The cascade layers by their full names ("a.b"), in the order they first come; entry 0 is "", no layer.
    std::vector<std::string> layers{1};
    std::vector<ContainerQuery> containerQueries{1};  ///< entry 0: none
    std::vector<ScopeRule> scopes{1};                 ///< entry 0: none
    std::vector<KeyframesRule> keyframes;
    std::vector<PropertyRule> properties;
    std::vector<ImportRule> imports;
    std::vector<FontFaceRule> fontFaces;
    std::vector<FontFeatureValue> fontFeatureValues;
    MediaQueryList media;  ///< from the media attribute of <link> or <style>
    bool userAgent = false;
};

std::shared_ptr<StyleSheet> parseStyleSheet(std::string text, const Url& baseUrl, AtomTable& atoms);

/// The style sheet of the browser (src/css/html.css), parsed once.
const StyleSheet& userAgentStyleSheet();
/// The rules that the user agent adds in quirks mode.
const StyleSheet& quirksStyleSheet();

/// Set by the style module: is this value valid for this longhand? Declarations that are not valid are dropped
/// when the sheet is parsed, so an earlier fallback stays in force.
using ValueValidator = bool (*)(PropertyId id, const Token* tokens, std::size_t count);
void setValueValidator(ValueValidator validator);

}  // namespace webkit::css
