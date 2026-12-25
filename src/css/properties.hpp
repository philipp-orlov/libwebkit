// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The CSS properties the engine knows: longhands (which the cascade computes), shorthands (expanded into longhands
// when the sheet is parsed, or at cascade time when they hold var()), and the logical names of the horizontal
// left-to-right writing mode (margin-inline-start is margin-left).
#pragma once

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "css/tokenizer.hpp"

namespace webkit::css {

// X(Id, "name", inherited)
#if WEBKIT_WITH_FILTERS && !defined(__APPLE__)
#define WEBKIT_BACKDROP_PROPERTY(X) X(BackdropFilter, "backdrop-filter", false)
#else
#define WEBKIT_BACKDROP_PROPERTY(X)
#endif
#if WEBKIT_WITH_TRANSFORMS_3D
#define WEBKIT_SPACE_PROPERTIES(X)                                                                                     \
    X(Perspective, "perspective", false) X(PerspectiveOrigin, "perspective-origin", false)                           \
    X(TransformStyle, "transform-style", false) X(BackfaceVisibility, "backface-visibility", false)
#else
#define WEBKIT_SPACE_PROPERTIES(X)
#endif
#define WEBKIT_LONGHANDS(X)                                                                                            \
    X(Display, "display", false) X(Position, "position", false) X(Float, "float", false) X(Clear, "clear", false)      \
    X(BoxSizing, "box-sizing", false) X(Visibility, "visibility", true) X(OverflowX, "overflow-x", false)              \
    X(OverflowY, "overflow-y", false) X(ZIndex, "z-index", false) X(Opacity, "opacity", false)                       \
    X(Top, "top", false) X(Right, "right", false) X(Bottom, "bottom", false) X(Left, "left", false)                  \
    X(Width, "width", false) X(Height, "height", false) X(MinWidth, "min-width", false)                              \
    X(MinHeight, "min-height", false) X(MaxWidth, "max-width", false) X(MaxHeight, "max-height", false)              \
    X(MarginTop, "margin-top", false) X(MarginRight, "margin-right", false) X(MarginBottom, "margin-bottom", false)  \
    X(MarginLeft, "margin-left", false) X(PaddingTop, "padding-top", false) X(PaddingRight, "padding-right", false)  \
    X(PaddingBottom, "padding-bottom", false) X(PaddingLeft, "padding-left", false)                                   \
    X(BorderTopWidth, "border-top-width", false) X(BorderRightWidth, "border-right-width", false)                    \
    X(BorderBottomWidth, "border-bottom-width", false) X(BorderLeftWidth, "border-left-width", false)                \
    X(BorderTopStyle, "border-top-style", false) X(BorderRightStyle, "border-right-style", false)                    \
    X(BorderBottomStyle, "border-bottom-style", false) X(BorderLeftStyle, "border-left-style", false)                \
    X(BorderTopColor, "border-top-color", false) X(BorderRightColor, "border-right-color", false)                    \
    X(BorderBottomColor, "border-bottom-color", false) X(BorderLeftColor, "border-left-color", false)                \
    X(BorderTopLeftRadius, "border-top-left-radius", false) X(BorderTopRightRadius, "border-top-right-radius", false) \
    X(BorderBottomRightRadius, "border-bottom-right-radius", false)                                                   \
    X(BorderBottomLeftRadius, "border-bottom-left-radius", false) X(OutlineWidth, "outline-width", false)            \
    X(OutlineStyle, "outline-style", false) X(OutlineColor, "outline-color", false)                                   \
    X(OutlineOffset, "outline-offset", false) X(Color, "color", true) X(BackgroundColor, "background-color", false)  \
    X(BackgroundImage, "background-image", false) X(BackgroundRepeat, "background-repeat", false)                    \
    X(BackgroundPositionX, "background-position-x", false) X(BackgroundPositionY, "background-position-y", false)    \
    X(BackgroundSize, "background-size", false) X(BackgroundClip, "background-clip", false)                          \
    X(FontFamily, "font-family", true) X(FontSize, "font-size", true) X(FontWeight, "font-weight", true)              \
    X(FontStyle, "font-style", true) X(FontVariant, "font-variant", true) X(LineHeight, "line-height", true)         \
    X(TextAlign, "text-align", true) X(TextDecorationLine, "text-decoration-line", false)                            \
    X(TextDecorationColor, "text-decoration-color", false) X(TextDecorationStyle, "text-decoration-style", false)    \
    X(TextTransform, "text-transform", true) X(TextIndent, "text-indent", true) X(TextOverflow, "text-overflow", false) \
    X(WhiteSpace, "white-space", true) X(WordBreak, "word-break", true) X(OverflowWrap, "overflow-wrap", true)        \
    X(LetterSpacing, "letter-spacing", true) X(WordSpacing, "word-spacing", true)                                     \
    X(VerticalAlign, "vertical-align", false) X(ListStyleType, "list-style-type", true)                              \
    X(ListStylePosition, "list-style-position", true) X(ListStyleImage, "list-style-image", true)                    \
    X(FlexDirection, "flex-direction", false) X(FlexWrap, "flex-wrap", false) X(FlexGrow, "flex-grow", false)        \
    X(FlexShrink, "flex-shrink", false) X(FlexBasis, "flex-basis", false) X(Order, "order", false)                   \
    X(JustifyContent, "justify-content", false) X(AlignItems, "align-items", false)                                  \
    X(AlignSelf, "align-self", false) X(AlignContent, "align-content", false) X(JustifyItems, "justify-items", false) \
    X(JustifySelf, "justify-self", false) X(RowGap, "row-gap", false) X(ColumnGap, "column-gap", false)              \
    X(GridTemplateColumns, "grid-template-columns", false) X(GridTemplateRows, "grid-template-rows", false)          \
    X(GridTemplateAreas, "grid-template-areas", false) X(GridAutoFlow, "grid-auto-flow", false)                      \
    X(GridAutoColumns, "grid-auto-columns", false) X(GridAutoRows, "grid-auto-rows", false)                          \
    X(GridColumnStart, "grid-column-start", false) X(GridColumnEnd, "grid-column-end", false)                       \
    X(GridRowStart, "grid-row-start", false) X(GridRowEnd, "grid-row-end", false) X(Content, "content", false)      \
    X(Cursor, "cursor", true) X(PointerEvents, "pointer-events", true) X(ScrollbarWidth, "scrollbar-width", false) X(BoxShadow, "box-shadow", false)             \
    X(TextShadow, "text-shadow", true) X(Transform, "transform", false) X(TransformOrigin, "transform-origin", false) X(BorderCollapse, "border-collapse", true)   \
    X(Translate, "translate", false) X(Rotate, "rotate", false) X(Scale, "scale", false) WEBKIT_SPACE_PROPERTIES(X)                                \
    X(BorderSpacing, "border-spacing", true) X(TableLayout, "table-layout", false) X(CaptionSide, "caption-side", true) \
    X(ObjectFit, "object-fit", false) X(AspectRatio, "aspect-ratio", false) X(Direction, "direction", true)          \
    X(Quotes, "quotes", true) X(CounterReset, "counter-reset", false) X(CounterIncrement, "counter-increment", false) X(CounterSet, "counter-set", false) \
    X(UserSelect, "user-select", true) X(Resize, "resize", false) X(Appearance, "appearance", false)                  \
    X(ColumnCount, "column-count", false) X(Filter, "filter", false) WEBKIT_BACKDROP_PROPERTY(X) X(ClipPath, "clip-path", false) X(Clip, "clip", false)                 \
    X(Isolation, "isolation", false) X(Contain, "contain", false) X(ContentVisibility, "content-visibility", false)   \
    X(WebkitLineClamp, "-webkit-line-clamp", false) X(TextBoxTrim, "text-box-trim", false) X(TextBoxEdge, "text-box-edge", true) X(TabSize, "tab-size", true) X(FontVariantAlternates, "font-variant-alternates", true) X(FontOpticalSizing, "font-optical-sizing", true) X(FontFeatureSettings, "font-feature-settings", true) X(FontVariantNumeric, "font-variant-numeric", true) X(FontKerning, "font-kerning", true) X(TextRendering, "text-rendering", true) X(FontSizeAdjust, "font-size-adjust", true) X(FontVariationSettings, "font-variation-settings", true) X(FontSmoothing, "-webkit-font-smoothing", true) X(ColorScheme, "color-scheme", true) \
    X(AccentColor, "accent-color", true) X(CaretColor, "caret-color", true) X(Hyphens, "hyphens", true)              \
    X(MaskImage, "mask-image", false) X(Fill, "fill", true) X(Stroke, "stroke", true)                               \
    X(StrokeWidth, "stroke-width", true) X(FillOpacity, "fill-opacity", true) X(StrokeOpacity, "stroke-opacity", true) \
    X(FillRule, "fill-rule", true) X(StrokeLinecap, "stroke-linecap", true) X(StrokeLinejoin, "stroke-linejoin", true) \
    X(StopColor, "stop-color", false) X(StopOpacity, "stop-opacity", false) X(MaskRepeat, "mask-repeat", false)      \
    X(StrokeDasharray, "stroke-dasharray", true) X(StrokeDashoffset, "stroke-dashoffset", true)                      \
    X(TextAnchor, "text-anchor", true) X(DominantBaseline, "dominant-baseline", true)                                \
    X(VectorEffect, "vector-effect", false)                                                                          \
    X(MaskPositionX, "mask-position-x", false) X(MaskPositionY, "mask-position-y", false) X(MaskSize, "mask-size", false) \
    X(MaskClip, "mask-clip", false) X(MaskOrigin, "mask-origin", false) X(MaskComposite, "mask-composite", false)     \
    X(ContainerType, "container-type", false) X(ContainerName, "container-name", false)                           \
    X(AnimationName, "animation-name", false) X(AnimationFillMode, "animation-fill-mode", false)                     \
    X(AnimationIterationCount, "animation-iteration-count", false)                                                 \
    X(AnimationDuration, "animation-duration", false) X(AnimationDelay, "animation-delay", false)                   \
    X(AnimationTimingFunction, "animation-timing-function", false)                                                  \
    X(AnimationDirection, "animation-direction", false) X(AnimationPlayState, "animation-play-state", false)        \
    X(TransitionProperty, "transition-property", false) X(TransitionDuration, "transition-duration", false)         \
    X(TransitionDelay, "transition-delay", false) X(TransitionTimingFunction, "transition-timing-function", false)

// Shorthands: X(Id, "name")
#define WEBKIT_SHORTHANDS(X)                                                                                           \
    X(Margin, "margin") X(Padding, "padding") X(Border, "border") X(BorderTop, "border-top")                         \
    X(BorderRight, "border-right") X(BorderBottom, "border-bottom") X(BorderLeft, "border-left")                     \
    X(BorderWidth, "border-width") X(BorderStyle, "border-style") X(BorderColor, "border-color")                    \
    X(BorderRadius, "border-radius") X(Background, "background") X(BackgroundPosition, "background-position")       \
    X(Mask, "mask") X(MaskPosition, "mask-position")                                                                \
    X(Font, "font") X(Flex, "flex") X(FlexFlow, "flex-flow") X(Gap, "gap") X(ListStyle, "list-style")               \
    X(Overflow, "overflow") X(Outline, "outline") X(TextDecoration, "text-decoration") X(Inset, "inset")            \
    X(PlaceItems, "place-items") X(PlaceContent, "place-content") X(PlaceSelf, "place-self") X(TextBox, "text-box")                        \
    X(GridColumn, "grid-column") X(GridRow, "grid-row") X(GridArea, "grid-area") X(GridTemplate, "grid-template")   \
    X(Grid, "grid") X(MarginInline, "margin-inline") X(MarginBlock, "margin-block")                                 \
    X(PaddingInline, "padding-inline") X(PaddingBlock, "padding-block") X(InsetInline, "inset-inline")              \
    X(InsetBlock, "inset-block") X(BorderInline, "border-inline") X(BorderBlock, "border-block")                    \
    X(GridGap, "grid-gap") X(WordWrap, "word-wrap") X(Container, "container") X(Animation, "animation")       \
    X(Transition, "transition")

enum class PropertyId : std::uint16_t
{
#define WEBKIT_PROPERTY_ENUM(id, name, inherited) id,
    WEBKIT_LONGHANDS(WEBKIT_PROPERTY_ENUM)
#undef WEBKIT_PROPERTY_ENUM
    LonghandCount,
#define WEBKIT_SHORTHAND_ENUM(id, name) id,
    WEBKIT_SHORTHANDS(WEBKIT_SHORTHAND_ENUM)
#undef WEBKIT_SHORTHAND_ENUM
    Custom,   ///< --name
    Unknown,
};

constexpr std::size_t kLonghandCount = std::size_t(PropertyId::LonghandCount);

inline bool isLonghand(PropertyId id) { return id < PropertyId::LonghandCount; }
inline bool isShorthand(PropertyId id) { return id > PropertyId::LonghandCount && id < PropertyId::Custom; }

/// The property of a name (lower case), the logical aliases mapped to their physical property.
PropertyId propertyByName(std::string_view name);
std::string_view propertyName(PropertyId id);
bool isInherited(PropertyId id);

/// Split a shorthand into longhands: `emit(PropertyId longhand, std::uint32_t begin, std::uint32_t count)` for each,
/// ranges into `tokens`. Tokens for defaults are appended to `tokens` (so indexes stay valid). False when the value
/// is not valid for the shorthand. White space tokens in the range are allowed.
bool expandShorthand(PropertyId shorthand, std::vector<Token>& tokens, std::uint32_t begin, std::uint32_t count,
                     const std::function<void(PropertyId, std::uint32_t, std::uint32_t)>& emit);

}  // namespace webkit::css
