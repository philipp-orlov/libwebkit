// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The computed style of an element: plain data in the style arena of the document, rebuilt by each style pass.
// Lengths that depend on the containing block keep their percentage; everything else is in px.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

#include "base/atom.hpp"
#include "css/tokenizer.hpp"
#include "css/values.hpp"
#include "style/matrix4.hpp"
#if WEBKIT_WITH_CLIP_PATH
#include "style/clip_style.hpp"
#endif
#if WEBKIT_WITH_FILTERS
#include "style/filter_style.hpp"
#endif

namespace webkit {

namespace platform {
class Font;
}

using css::Color;
using css::Length;

enum class Display : std::uint8_t
{
    None,
    Inline,
    Block,
    InlineBlock,
    ListItem,
    Flex,
    InlineFlex,
    Grid,
    InlineGrid,
    Table,
    InlineTable,
    TableRowGroup,
    TableHeaderGroup,
    TableFooterGroup,
    TableRow,
    TableCell,
    TableColumn,
    TableColumnGroup,
    TableCaption,
    Contents,
    FlowRoot,
    LineBreak,  ///< <br>
    WordBreakOpportunity,  ///< <wbr>
};

enum class Position : std::uint8_t { Static, Relative, Absolute, Fixed, Sticky };
enum class FloatType : std::uint8_t { None, Left, Right };
enum class Clear : std::uint8_t { None, Left, Right, Both };
enum class BoxSizing : std::uint8_t { ContentBox, BorderBox };

/// The native look of a search field: the size of its magnifying glass and of its clear button, and the room that the
/// glass takes before the text (Safari: 11px and 15px for the 11px font of a field, 21px and 33px for 24px).
inline float searchIconSize(float fontSize) { return std::round(0.77f * fontSize + 2.5f); }
inline float searchIconRoom(float fontSize) { return std::round(1.385f * fontSize); }
/// The arrows of a number field: the width and the height of their capsule (Safari: 10.5px and 13px for the 11px font
/// of a field, 17px and 21px for 20px).
inline float numberArrowsWidth(float fontSize) { return 0.72f * fontSize + 2.6f; }
inline float numberArrowsHeight(float fontSize) { return 0.89f * fontSize + 3.2f; }
/// The parts that a search field or a number field shows (ComputedStyle::fieldParts).
enum : std::uint8_t { FieldGlass = 1, FieldClear = 2, FieldArrows = 4 };
enum class Overflow : std::uint8_t { Visible, Hidden, Clip, Scroll, Auto };
enum class Visibility : std::uint8_t { Visible, Hidden, Collapse };
enum class BorderStyle : std::uint8_t { None, Hidden, Dotted, Dashed, Solid, Double, Groove, Ridge, Inset, Outset, Auto };
enum class TextAlign : std::uint8_t { Start, Left, Right, Center, Justify, End };
enum class WhiteSpace : std::uint8_t { Normal, Pre, Nowrap, PreWrap, PreLine, BreakSpaces };
enum class TextTransform : std::uint8_t { None, Uppercase, Lowercase, Capitalize };
enum class VerticalAlign : std::uint8_t { Baseline, Sub, Super, Top, TextTop, Middle, Bottom, TextBottom, Length };
enum class ListStyleType : std::uint8_t
{
    None,
    Disc,
    Circle,
    Square,
    Decimal,
    DecimalLeadingZero,
    LowerAlpha,
    UpperAlpha,
    LowerRoman,
    UpperRoman,
    LowerGreek,
    DisclosureOpen,
    DisclosureClosed,
    String,
};
enum class FlexDirection : std::uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : std::uint8_t { Nowrap, Wrap, WrapReverse };
enum class Align : std::uint8_t
{
    Auto,
    Normal,
    Stretch,
    Start,
    End,
    Center,
    Baseline,
    SpaceBetween,
    SpaceAround,
    SpaceEvenly,
    Left,
    Right,
    LastBaseline,
};
enum class Cursor : std::uint8_t { Auto, Default, Pointer, Text, Move, NotAllowed, Wait, Crosshair, Help, Grab, Grabbing, ResizeEW, ResizeNS, None };
enum class WordBreak : std::uint8_t { Normal, BreakAll, KeepAll };
enum class TextOverflow : std::uint8_t { Clip, Ellipsis };
enum class ObjectFit : std::uint8_t { Fill, Contain, Cover, None, ScaleDown };
enum class ContainerType : std::uint8_t { Normal, Size, InlineSize };
enum class BackgroundRepeat : std::uint8_t { Repeat, RepeatX, RepeatY, NoRepeat };
enum class BackgroundSizeKind : std::uint8_t { Lengths, Cover, Contain };
enum class BackgroundClip : std::uint8_t { BorderBox, PaddingBox, ContentBox, Text };
/// The box of a mask layer (mask-clip, mask-origin). NoClip: only for mask-clip.
enum class MaskBox : std::uint8_t { BorderBox, PaddingBox, ContentBox, NoClip };
/// How a mask layer goes onto the layers under it (mask-composite).
enum class MaskComposite : std::uint8_t { Add, Subtract, Intersect, Exclude };
enum TextDecorationLine : std::uint8_t
{
    DecorationNone = 0,
    DecorationUnderline = 1,
    DecorationOverline = 2,
    DecorationLineThrough = 4,
};

struct Gradient
{
    bool radial = false;
    bool conic = false;  ///< conic: `angle` is "from <angle>", the stops are parts of the turn; the center as for radial
    bool repeating = false;
    float angle = 180;  ///< degrees, for linear: 180 is "to bottom"
    bool toCorner = false;  ///< "to top right": the angle is of a square box, the painter turns it for the box
    bool circle = false;    ///< radial: a circle (else an ellipse)
    std::uint8_t extent = 0;  ///< radial: 0 farthest-corner, 1 closest-side, 2 closest-corner, 3 farthest-side, 4 the radii
    Length centerX = Length::pct(50), centerY = Length::pct(50);  ///< radial: "at <position>"
    Length radiusX, radiusY;  ///< radial, extent 4
    std::uint8_t count = 0;
    Color colors[10];
    float stops[10];  ///< 0..1, or -1 for an even spread
    float stopPx[10] = {};  ///< px to add to a stop: a length, or the px of a calc()
};

struct BackgroundImage
{
    const char* url = nullptr;  ///< an absolute URL
    const Gradient* gradient = nullptr;
    bool none() const { return !url && !gradient; }
};

struct Shadow
{
    float x = 0, y = 0, blur = 0, spread = 0;
    Color color;
    bool inset = false;
    const Shadow* next = nullptr;  ///< the next shadow of the list (under this one)
};

/// One function of a transform. Translate: x in px, x as a part of the width, y in px, y as a part of the height. Scale:
/// x, y. Rotate: radians. Skew: x, y in radians. Matrix: a, b, c, d, e, f.
struct TransformOp
{
#if WEBKIT_WITH_TRANSFORMS_3D
    /// Translate: x, its percentage, y, its percentage, z. Scale: x, y, z. Rotate: the angle and the axis. Perspective:
    /// 1 / the distance.
    enum Kind : std::uint8_t { Translate, Scale, Rotate, Skew, Matrix, Matrix3D, Perspective };
    static constexpr int kValues = 16;
#else
    enum Kind : std::uint8_t { Translate, Scale, Rotate, Skew, Matrix };
    static constexpr int kValues = 6;
#endif
    Kind kind = Matrix;
    float v[kValues] = {};
};

/// The functions of a transform as one 2D matrix [a c e; b d f], in their order. A translation by a percentage moves by a
/// part of the box's size: `ew` is the part of the width in e, `eh` that of the height, `fw` and `fh` the same for f.
/// The functions are kept too (a few), for the animations: they change a transform function by function.
struct Transform
{
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    float ew = 0, eh = 0, fw = 0, fh = 0;
    static constexpr std::uint8_t kMaxOps = 6, kNoOps = 0xFF;
    std::uint8_t opCount = 0;  ///< kNoOps: more functions than `ops` holds
    TransformOp ops[kMaxOps];
#if WEBKIT_WITH_TRANSFORMS_3D
    /// The same functions in space, with the parts of the width and the height in the last column. The 2D matrix is the
    /// part of it that a flat drawing uses.
    Matrix4 full;
    float widths[4] = {0, 0, 0, 0}, heights[4] = {0, 0, 0, 0};

    /// The functions have an effect in space.
    bool deep() const
    {
        const float* m = full.m;
        return m[2] != 0 || m[3] != 0 || m[6] != 0 || m[7] != 0 || m[8] != 0 || m[9] != 0 || m[10] != 1 || m[11] != 0 || m[14] != 0 ||
               m[15] != 1 || widths[2] != 0 || widths[3] != 0 || heights[2] != 0 || heights[3] != 0;
    }
    /// The 2D matrix from the full one.
    void flatten()
    {
        a = full.m[0], b = full.m[1], c = full.m[4], d = full.m[5], e = full.m[12], f = full.m[13];
        ew = widths[0], fw = widths[1], eh = heights[0], fh = heights[1];
    }
    /// The matrix for a box of this size (about its corner).
    Matrix4 matrix4(float width, float height) const
    {
        Matrix4 r = full;
        for (int i = 0; i < 4; ++i)
            r.m[12 + i] += widths[i] * width + heights[i] * height;
        return r;
    }
    /// Add a function at the end.
    void append(const TransformOp& op)
    {
        const float* v = op.v;
        Matrix4 r;
        switch (op.kind) {
        case TransformOp::Translate:
            for (int i = 0; i < 4; ++i)
                widths[i] += full.m[i] * v[1], heights[i] += full.m[4 + i] * v[3];
            r = Matrix4::translation(v[0], v[2], v[4]);
            break;
        case TransformOp::Scale: r.m[0] = v[0], r.m[5] = v[1], r.m[10] = v[2]; break;
        case TransformOp::Rotate: {
            const float length = std::sqrt(v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
            if (length == 0)
                break;
            const float x = v[1] / length, y = v[2] / length, z = v[3] / length, si = std::sin(v[0]), co = std::cos(v[0]), k = 1 - co;
            r.m[0] = co + x * x * k, r.m[1] = y * x * k + z * si, r.m[2] = z * x * k - y * si;
            r.m[4] = x * y * k - z * si, r.m[5] = co + y * y * k, r.m[6] = z * y * k + x * si;
            r.m[8] = x * z * k + y * si, r.m[9] = y * z * k - x * si, r.m[10] = co + z * z * k;
            break;
        }
        case TransformOp::Skew: r.m[1] = std::tan(v[1]), r.m[4] = std::tan(v[0]); break;
        case TransformOp::Matrix: r = Matrix4::flat({v[0], v[1], v[2], v[3], v[4], v[5]}); break;
        case TransformOp::Matrix3D: std::copy(v, v + 16, r.m); break;
        case TransformOp::Perspective: r.m[11] = -v[0]; break;
        }
        full = full * r;
        flatten();
        if (opCount < kMaxOps)
            ops[opCount++] = op;
        else
            opCount = kNoOps;
    }
#else
    /// Multiply by a matrix from the right.
    void multiply(float a2, float b2, float c2, float d2, float e2, float f2)
    {
        const float na = a * a2 + c * b2, nb = b * a2 + d * b2, nc = a * c2 + c * d2, nd = b * c2 + d * d2;
        const float ne = a * e2 + c * f2 + e, nf = b * e2 + d * f2 + f;
        a = na, b = nb, c = nc, d = nd, e = ne, f = nf;
    }
    /// Add a function at the end.
    void append(const TransformOp& op)
    {
        const float* v = op.v;
        switch (op.kind) {
        case TransformOp::Translate:
            multiply(1, 0, 0, 1, v[0], v[2]);
            ew += a * v[1], eh += c * v[3];
            fw += b * v[1], fh += d * v[3];
            break;
        case TransformOp::Scale: multiply(v[0], 0, 0, v[1], 0, 0); break;
        case TransformOp::Rotate: multiply(std::cos(v[0]), std::sin(v[0]), -std::sin(v[0]), std::cos(v[0]), 0, 0); break;
        case TransformOp::Skew: multiply(1, std::tan(v[1]), std::tan(v[0]), 1, 0, 0); break;
        case TransformOp::Matrix: multiply(v[0], v[1], v[2], v[3], v[4], v[5]); break;
        }
        if (opCount < kMaxOps)
            ops[opCount++] = op;
        else
            opCount = kNoOps;
    }
#endif

    /// The matrix for a box of this size, about the point (ox, oy) of the box: a, b, c, d, e, f.
    void matrix(float width, float height, float ox, float oy, float out[6]) const
    {
        const float tx = e + ew * width + eh * height, ty = f + fw * width + fh * height;
        out[0] = a, out[1] = b, out[2] = c, out[3] = d;
        out[4] = ox + tx - (a * ox + c * oy);
        out[5] = oy + ty - (b * ox + d * oy);
    }
};

struct GridTrack
{
    enum Kind : std::uint8_t { Fixed, Percent, Fr, Auto, MinContent, MaxContent, Calc };
    Kind kind = Auto;
    float value = 0;
    Kind minKind = Auto;  ///< minmax(min, value)
    float minValue = 0;
    bool hasMin = false;
    const Length* length = nullptr;  ///< for Calc: a calc(), min(), max() or clamp() of a length and a percent
};

/// A [name] of a grid line. `line`: the index of the line, 0 before the first track.
struct GridLineName
{
    std::uint16_t line;
    const char* name;
};

struct GridTrackList
{
    std::uint16_t count = 0;
    std::uint16_t autoRepeatAt = 0xFFFF;  ///< repeat(auto-fill / auto-fit, ...): the first repeated track
    std::uint16_t autoRepeatCount = 0;
    std::uint16_t nameCount = 0;
    const GridLineName* names = nullptr;  ///< by line (the names in an auto repeat are not kept)
    GridTrack tracks[1];  ///< `count` of them (allocated longer)
};

struct GridLine
{
    std::int16_t line = 0;  ///< 0: auto; negative counts from the end
    std::int16_t span = 0;  ///< "span n"
};

/// The image layers of a background or a mask after the first one (background-image: a, b). Each property has its
/// own list. A layer past the end of a list takes the value at the start again; the first layer is the start.
struct MoreLayers
{
    static constexpr int kMax = 7;
    std::uint8_t images = 0, repeats = 0, xs = 0, ys = 0, sizes = 0;
    BackgroundImage image[kMax];
    BackgroundRepeat repeat[kMax];
    Length x[kMax], y[kMax];
    BackgroundSizeKind sizeKind[kMax];
    Length sizeW[kMax], sizeH[kMax];
    // Masks only.
    std::uint8_t clips = 0, origins = 0, composites = 0;
    MaskBox clip[kMax], origin[kMax];
    MaskComposite composite[kMax];
};

/// mask-image with its size, position, repeat, boxes and composite. Not inherited.
struct MaskStyle
{
    const MoreLayers* more = nullptr;  ///< the layers after the first one
    BackgroundImage image;
    BackgroundRepeat repeat = BackgroundRepeat::Repeat;
    Length positionX = Length::pct(0), positionY = Length::pct(0);
    BackgroundSizeKind sizeKind = BackgroundSizeKind::Lengths;
    Length sizeW, sizeH;
    MaskBox clip = MaskBox::BorderBox, origin = MaskBox::BorderBox;
    MaskComposite composite = MaskComposite::Add;
};

/// The paint of SVG fill and stroke.
struct SvgPaint
{
    enum Kind : std::uint8_t { None, Solid, CurrentColor, Url };
    Kind kind = None;
    Color color;
    const char* url = nullptr;  ///< the id of a gradient (url(#id))
};

/// The SVG properties. Styles share one (the parent's, or the initial one) until a declaration sets one of them.
struct SvgStyle
{
    SvgPaint fill{SvgPaint::Solid, Color::rgb(0, 0, 0), nullptr};
    SvgPaint stroke;
    float strokeWidth = 1;
    bool strokeWidthPercent = false;  ///< strokeWidth is a percent of the diagonal of the SVG viewport
    float fillOpacity = 1;
    float strokeOpacity = 1;
    bool fillEvenOdd = false;
    std::uint8_t lineCap = 0;   ///< butt, round, square
    std::uint8_t lineJoin = 0;  ///< miter, round, bevel
    std::uint8_t textAnchor = 0;        ///< start, middle, end
    std::uint8_t dominantBaseline = 0;  ///< auto, middle, central, hanging, text-before-edge, text-after-edge
    std::uint8_t dashCount = 0;         ///< 0: a solid stroke
    float dashes[6] = {0, 0, 0, 0, 0, 0};
    float dashOffset = 0;
    // stop-color and stop-opacity: not inherited in CSS, but only <stop> elements use them.
    SvgPaint stopColor{SvgPaint::Solid, Color::rgb(0, 0, 0), nullptr};
    float stopOpacity = 1;

    static const SvgStyle& initial();
};

struct CustomProperty
{
    Atom name;
    const css::Token* tokens;  ///< null: the name has no value here (initial, or invalid), whatever the parent has
    std::uint32_t count;
};

/// The custom properties of an element: the ones it declares, then those of `parent` (its inherited table). An
/// element shares the table of its parent when it declares none, so a page with many variables keeps one copy.
struct CustomProperties
{
    const CustomProperties* parent = nullptr;
    std::uint32_t depth = 1;  ///< tables in the chain
    std::uint32_t count = 0;
    CustomProperty items[1];  ///< sorted by name pointer
};

/// The value of a custom property, or null.
inline const CustomProperty* findCustomProperty(const CustomProperties* vars, Atom name)
{
    for (; vars; vars = vars->parent) {
        const CustomProperty* b = vars->items;
        const CustomProperty* e = vars->items + vars->count;
        const CustomProperty* it =
            std::lower_bound(b, e, name.data(), [](const CustomProperty& p, const AtomData* n) { return p.name.data() < n; });
        if (it != e && it->name == name)
            return it->tokens ? it : nullptr;
    }
    return nullptr;
}

inline const CustomProperty* findCustomProperty(const CustomProperties* vars, std::string_view name)
{
    for (; vars; vars = vars->parent)
        for (std::uint32_t i = 0; i < vars->count; ++i)
            if (vars->items[i].name.view() == name)
                return vars->items[i].tokens ? &vars->items[i] : nullptr;
    return nullptr;
}

struct ComputedStyle
{
    // ---- inherited ----
    Color color = Color::rgb(0, 0, 0);
    const char* fontFamily = "serif";
    float fontSize = 16;
    std::uint16_t fontWeight = 400;
    bool italic = false;
    bool smallCaps = false;
    float lineHeight = -1;        ///< px; -1: normal
    float lineHeightFactor = 0;   ///< a number value (inherited as the number)
    TextAlign textAlign = TextAlign::Start;
    bool alignBlocks = false;  ///< text-align: -webkit-center (<center>, align=center): it centers block children too
    WhiteSpace whiteSpace = WhiteSpace::Normal;
    TextTransform textTransform = TextTransform::None;
    bool fontSmoothing = true;  ///< -webkit-font-smoothing: false for antialiased and none (thinner glyphs)
    Length textIndent = Length::fixed(0);
    float letterSpacing = 0;
    float wordSpacing = 0;
    Visibility visibility = Visibility::Visible;
    ListStyleType listStyleType = ListStyleType::Disc;
    bool listStyleInside = false;
    const char* listStyleString = nullptr;
    const char* listStyleImage = nullptr;
    Cursor cursor = Cursor::Auto;
    bool pointerEventsNone = false;
    bool scrollbarsNone = false;  ///< scrollbar-width: none, or a ::-webkit-scrollbar that has no size: no scroll bars
    /// A rule for ::-webkit-scrollbar matches: the bars have the look of the page (ElementRare::barStyle and the
    /// styles of the parts), they always show and they take room. The width of the vertical bar and the height of
    /// the horizontal bar; -1: the bars of the system.
    float scrollbarWidth = -1, scrollbarHeight = -1;
    bool nonScalingStroke = false;  ///< vector-effect: non-scaling-stroke
    bool masked = false;  ///< mask-image is not none
    const MaskStyle* mask = nullptr;  ///< the mask layer, when a mask property is set
    const SvgStyle* svg = &SvgStyle::initial();
    WordBreak wordBreak = WordBreak::Normal;
    bool overflowWrapAnywhere = false;
    bool borderCollapse = false;
    float borderSpacingH = 0;
    float borderSpacingV = 0;
    bool captionBottom = false;
    bool rtl = false;
    bool userSelectNone = false;
    const Shadow* textShadow = nullptr;
    float tabSize = 8;
    const char* fontFeatures = nullptr;  ///< font-feature-settings as "tag=value,tag=value"; null: normal
    const char* fontVariantNumeric = nullptr;  ///< font-variant-numeric as features ("tnum=1,zero=1"); null: normal
    const char* fontVariations = nullptr;      ///< font-variation-settings as "@wght=450,@opsz=14"; null: normal
    const char* fontAlternatesText = nullptr;  ///< font-variant-alternates as CSS gives it ("styleset(a, b)"); null: normal
    const char* fontAlternates = nullptr;      ///< its features for the font family, from @font-feature-values ("ss02=1")
    bool fontKerningNone = false;              ///< font-kerning: none (auto and normal: the font kerns)
    bool fontOpticalSizingNone = false;        ///< font-optical-sizing: none (auto: the optical size axis follows the font size)
    std::uint8_t textRendering = 0;            ///< text-rendering: auto, optimizespeed (no kerning, no ligatures), optimizelegibility, geometricprecision
    float fontSizeAdjust = 0;                  ///< font-size-adjust: the x-height that the font shows, as a part of font-size; 0: none
    /// The features and variations of the font, for platform::FontDescription::features (the later entries win).
    std::string fontFeatureText() const
    {
        std::string out = textRendering == 1 ? "kern=0,liga=0,clig=0" : fontKerningNone ? "kern=0" : "";
        for (const char* part : {fontVariantNumeric, fontAlternates, fontFeatures, fontVariations}) {
            if (part)
                out += (out.empty() ? "" : ",") + std::string(part);
        }
        // ("!opsz": the optical size does not follow the font size.)
        if (fontOpticalSizingNone)
            out += (out.empty() ? "" : ",") + std::string("!opsz");
        return out;
    }
    std::uint8_t colorScheme = 0;  ///< color-scheme: 1 light, 2 dark; 0: normal (the schemes of the page)
    bool dark = false;             ///< the used color scheme is dark (system colors, light-dark())
    const CustomProperties* vars = nullptr;

    // ---- not inherited ----
    Display display = Display::Inline;
    Display originalDisplay = Display::Inline;  ///< before blockification (static position of absolute boxes)
    Position position = Position::Static;
    FloatType floating = FloatType::None;
    Clear clear = Clear::None;
    BoxSizing boxSizing = BoxSizing::ContentBox;
    Overflow overflowX = Overflow::Visible;
    Overflow overflowY = Overflow::Visible;
    bool zIndexAuto = true;
    int zIndex = 0;
    float opacity = 1;
    Length top, right, bottom, left;
    Length width, height;
    Length minWidth, minHeight;  ///< auto: 0, except for flex items
    Length maxWidth = Length{Length::None}, maxHeight = Length{Length::None};
    Length margin[4] = {Length::fixed(0), Length::fixed(0), Length::fixed(0), Length::fixed(0)};
    Length padding[4] = {Length::fixed(0), Length::fixed(0), Length::fixed(0), Length::fixed(0)};
    float borderWidth[4] = {3, 3, 3, 3};  ///< "medium"; the used width is 0 without a style
    BorderStyle borderStyle[4] = {BorderStyle::None, BorderStyle::None, BorderStyle::None, BorderStyle::None};
    Color borderColor[4];
    Length radius[4] = {Length::fixed(0), Length::fixed(0), Length::fixed(0), Length::fixed(0)};
    float outlineWidth = 3;
    BorderStyle outlineStyle = BorderStyle::None;
    Color outlineColor;
    float outlineOffset = 0;
    Color backgroundColor;
    BackgroundImage backgroundImage;
    const MoreLayers* backgroundMore = nullptr;  ///< the image layers after the first one (under it)
    BackgroundRepeat backgroundRepeat = BackgroundRepeat::Repeat;
    Length backgroundPositionX = Length::pct(0), backgroundPositionY = Length::pct(0);
    BackgroundSizeKind backgroundSizeKind = BackgroundSizeKind::Lengths;
    Length backgroundSizeW, backgroundSizeH;
    BackgroundClip backgroundClip = BackgroundClip::BorderBox;
    std::uint8_t textDecorationLine = DecorationNone;
    Color textDecorationColor;
    bool textDecorationColorCurrent = true;
    std::uint8_t decorationsInEffect = DecorationNone;  ///< with those of the ancestors (they apply to descendants)
    Color decorationColorInEffect;
    VerticalAlign verticalAlign = VerticalAlign::Baseline;
    Length verticalAlignLength;
    FlexDirection flexDirection = FlexDirection::Row;
    FlexWrap flexWrap = FlexWrap::Nowrap;
    float flexGrow = 0;
    float flexShrink = 1;
    Length flexBasis;  ///< auto
    bool flexBasisContent = false;
    int order = 0;
    Align justifyContent = Align::Normal;
    Align alignItems = Align::Normal;
    Align alignSelf = Align::Auto;
    Align alignContent = Align::Normal;
    Align justifyItems = Align::Normal;
    Align justifySelf = Align::Auto;
    Length rowGap, columnGap;  ///< auto: normal
    const GridTrackList* gridColumns = nullptr;
    const GridTrackList* gridRows = nullptr;
    const GridTrackList* gridAutoColumns = nullptr;
    const GridTrackList* gridAutoRows = nullptr;
    const char* gridAreas = nullptr;  ///< the strings of grid-template-areas, rows separated by '\n'
    GridLine gridColumnStart, gridColumnEnd, gridRowStart, gridRowEnd;
    const char* gridColumnStartName = nullptr;  ///< a line or area name, with gridColumnStart.line as its nth
    const char* gridColumnEndName = nullptr;
    const char* gridRowStartName = nullptr;
    const char* gridRowEndName = nullptr;
    bool gridAutoFlowColumn = false;
    const char* content = nullptr;  ///< ::before and ::after: the text; null: none
    const char* contentImage = nullptr;
    /// counter-reset, counter-increment, counter-set: names and values with a space between ("a 0 b 2"); null: none.
    const char* counterReset = nullptr;
    const char* counterIncrement = nullptr;
    const char* counterSet = nullptr;
    const Shadow* boxShadow = nullptr;
    const Transform* transform = nullptr;
    const Transform* translate = nullptr;  ///< the translate, rotate and scale properties; null for none
    const Transform* rotate = nullptr;
    const Transform* scale = nullptr;
    Length transformOriginX = Length::pct(50), transformOriginY = Length::pct(50);  ///< in the border box
#if WEBKIT_WITH_TRANSFORMS_3D
    float transformOriginZ = 0;
    float perspective = -1;  ///< the distance of the eye for the children, in px; below 0: none
    Length perspectiveOriginX = Length::pct(50), perspectiveOriginY = Length::pct(50);
    bool preserve3d = false;      ///< transform-style: preserve-3d
    bool backfaceHidden = false;
#endif
    TextOverflow textOverflow = TextOverflow::Clip;
    bool webkitBox = false;  ///< display: -webkit-box (laid out as flex; as a block when -webkit-line-clamp counts its lines)
    ObjectFit objectFit = ObjectFit::Fill;
    float aspectRatio = 0;
    bool tableLayoutFixed = false;
    std::uint8_t lineClamp = 0;
    std::uint8_t textBoxTrim = 0;      ///< text-box-trim: bit 1 the start, bit 2 the end
    std::uint8_t textBoxEdgeOver = 0;  ///< text-box-edge, the top: 0 auto (the text), 1 the capitals, 2 the x-height, 3 the text
    std::uint8_t textBoxEdgeUnder = 0; ///< the bottom: 0 the text, 1 the baseline
    bool isLink = false;  ///< an <a href> or inside one (for the pointer and the status text)
    bool hasFilterOrClip = false;
#if WEBKIT_WITH_CLIP_PATH
    const ClipShape* clipPath = nullptr;
#endif
#if WEBKIT_WITH_FILTERS
    const FilterStyle* filter = nullptr;          ///< null: none, or one that this engine cannot read (a url)
    const FilterStyle* backdropFilter = nullptr;
#endif
    bool appearanceNone = false;  ///< appearance: none: a control draws no parts of its own (the arrow of a select)
    bool appearanceTextfield = false;  ///< appearance: textfield: a search field is a plain text field
    /// An <input> of the type search or number: its parts (FieldGlass: only in the native look; the page hides a part
    /// with display: none or appearance: none on ::-webkit-search-decoration, ::-webkit-search-cancel-button and
    /// ::-webkit-inner-spin-button), and what its width without a CSS width gets more than its characters need.
    std::uint8_t fieldParts = 0;
    float fieldWidthAdjust = 0;
    std::uint16_t listRows = 0;   ///< a <select> that is a list box (multiple, or a size above 1): the rows it shows; else 0
    bool controlStyled = false;   ///< the page gave the form control a background or a border: it has no native look
    bool clipEmpty = false;  ///< clip: rect() without an area: an absolutely positioned box does not show
    ContainerType containerType = ContainerType::Normal;
    const char* containerName = nullptr;  ///< the names, each between spaces (" a b "); null: none
    // The animations, as comma lists ("a,none"); null: the initial value.
    const char* animationName = nullptr;
    const char* animationFillMode = nullptr;
    const char* animationIterationCount = nullptr;
    // The times, timing functions, directions and play states of the animations and the transitions, as CSS text
    // (comma lists); null: the initial value.
    const char* animationDuration = nullptr;
    const char* animationDelay = nullptr;
    const char* animationTiming = nullptr;
    const char* animationDirection = nullptr;
    const char* animationPlayState = nullptr;
    const char* transitionProperty = nullptr;
    const char* transitionDuration = nullptr;
    const char* transitionDelay = nullptr;
    const char* transitionTiming = nullptr;

    // Filled by layout: the font of this style.
    mutable platform::Font* font = nullptr;

    bool isFloating() const { return floating != FloatType::None; }
    bool isOutOfFlow() const { return position == Position::Absolute || position == Position::Fixed; }
    bool isPositioned() const { return position != Position::Static; }
#if WEBKIT_WITH_TRANSFORMS_3D
    /// (A perspective and preserve-3d make a stacking context and hold the fixed boxes, as a transform does.)
    bool transformed() const { return transform || translate || rotate || scale || perspective >= 0 || preserve3d; }
    /// The children are in one space with the box. (What makes one picture of the box makes it flat.)
    bool keeps3d() const
    {
        return preserve3d && opacity >= 1 && !hasFilterOrClip && !masked && overflowX == Overflow::Visible && overflowY == Overflow::Visible;
    }
#else
    bool transformed() const { return transform || translate || rotate || scale; }
#endif
    /// translate, rotate, scale and transform in this order as one matrix (a, b, c, d, e, f), for a box of this size
    /// about its transform-origin.
    void transformMatrix(float width, float height, float out[6]) const
    {
        const float ox = transformOriginX.resolve(width, 0), oy = transformOriginY.resolve(height, 0);
        out[0] = 1, out[1] = 0, out[2] = 0, out[3] = 1, out[4] = 0, out[5] = 0;
        for (const Transform* t : {translate, rotate, scale, transform}) {
            if (!t)
                continue;
            float m[6];
            t->matrix(width, height, ox, oy, m);
            const float a = out[0] * m[0] + out[2] * m[1], b = out[1] * m[0] + out[3] * m[1];
            const float c = out[0] * m[2] + out[2] * m[3], d = out[1] * m[2] + out[3] * m[3];
            const float e = out[0] * m[4] + out[2] * m[5] + out[4], f = out[1] * m[4] + out[3] * m[5] + out[5];
            out[0] = a, out[1] = b, out[2] = c, out[3] = d, out[4] = e, out[5] = f;
        }
    }
    /// The same in space, about the corner of the box.
    Matrix4 transformMatrix4(float width, float height) const
    {
#if WEBKIT_WITH_TRANSFORMS_3D
        const float ox = transformOriginX.resolve(width, 0), oy = transformOriginY.resolve(height, 0);
        Matrix4 r = Matrix4::translation(ox, oy, transformOriginZ);
        for (const Transform* t : {translate, rotate, scale, transform})
            if (t)
                r = r * t->matrix4(width, height);
        return r * Matrix4::translation(-ox, -oy, -transformOriginZ);
#else
        float m[6];
        transformMatrix(width, height, m);
        return Matrix4::flat(m);
#endif
    }
    bool scrolls() const { return overflowX != Overflow::Visible || overflowY != Overflow::Visible; }
    float usedBorder(int side) const
    {
        return borderStyle[side] == BorderStyle::None || borderStyle[side] == BorderStyle::Hidden ? 0 : borderWidth[side];
    }
    bool preservesSpaces() const
    {
        return whiteSpace == WhiteSpace::Pre || whiteSpace == WhiteSpace::PreWrap || whiteSpace == WhiteSpace::BreakSpaces;
    }
    bool preservesNewlines() const { return preservesSpaces() || whiteSpace == WhiteSpace::PreLine; }
    bool wraps() const { return whiteSpace != WhiteSpace::Nowrap && whiteSpace != WhiteSpace::Pre; }
    bool isBlockLevelDisplay() const
    {
        return display == Display::Block || display == Display::ListItem || display == Display::Flex ||
               display == Display::Grid || display == Display::Table || display == Display::FlowRoot;
    }
    /// The used line height for a font of this ascent + descent.
    float usedLineHeight(float fontLineSpacing) const
    {
        if (lineHeightFactor > 0)
            return lineHeightFactor * fontSize;
        return lineHeight >= 0 ? lineHeight : fontLineSpacing;
    }
};

enum Side
{
    Top = 0,
    Right = 1,
    Bottom = 2,
    Left = 3,
};

}  // namespace webkit
