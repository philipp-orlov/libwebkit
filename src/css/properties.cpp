// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/properties.hpp"

#include <functional>
#include <unordered_map>

#include "base/string.hpp"
#include "css/values.hpp"

namespace webkit::css {

namespace {

struct Info
{
    const char* name;
    bool inherited;
};

const Info kLonghands[] = {
#define WEBKIT_PROPERTY_INFO(id, name, inherited) {name, inherited},
    WEBKIT_LONGHANDS(WEBKIT_PROPERTY_INFO)
#undef WEBKIT_PROPERTY_INFO
};

const char* const kShorthands[] = {
#define WEBKIT_SHORTHAND_INFO(id, name) name,
    WEBKIT_SHORTHANDS(WEBKIT_SHORTHAND_INFO)
#undef WEBKIT_SHORTHAND_INFO
};

const std::unordered_map<std::string_view, PropertyId>& nameMap()
{
    static const auto* map = [] {
        auto* m = new std::unordered_map<std::string_view, PropertyId>();
        for (std::size_t k = 0; k < kLonghandCount; ++k)
            (*m)[kLonghands[k].name] = PropertyId(k);
        for (std::size_t k = 0; k < sizeof(kShorthands) / sizeof(*kShorthands); ++k)
            (*m)[kShorthands[k]] = PropertyId(kLonghandCount + 1 + k);
        // Logical names in a horizontal, left-to-right writing mode; prefixed names of standard properties.
        const std::pair<const char*, PropertyId> aliases[] = {
            {"margin-inline-start", PropertyId::MarginLeft}, {"margin-inline-end", PropertyId::MarginRight},
            {"margin-block-start", PropertyId::MarginTop}, {"margin-block-end", PropertyId::MarginBottom},
            {"padding-inline-start", PropertyId::PaddingLeft}, {"padding-inline-end", PropertyId::PaddingRight},
            {"padding-block-start", PropertyId::PaddingTop}, {"padding-block-end", PropertyId::PaddingBottom},
            {"inset-inline-start", PropertyId::Left}, {"inset-inline-end", PropertyId::Right},
            {"inset-block-start", PropertyId::Top}, {"inset-block-end", PropertyId::Bottom},
            {"inline-size", PropertyId::Width}, {"block-size", PropertyId::Height},
            {"min-inline-size", PropertyId::MinWidth}, {"max-inline-size", PropertyId::MaxWidth},
            {"min-block-size", PropertyId::MinHeight}, {"max-block-size", PropertyId::MaxHeight},
            {"border-inline-start-width", PropertyId::BorderLeftWidth}, {"border-inline-end-width", PropertyId::BorderRightWidth},
            {"border-block-start-width", PropertyId::BorderTopWidth}, {"border-block-end-width", PropertyId::BorderBottomWidth},
            {"border-inline-start-color", PropertyId::BorderLeftColor}, {"border-inline-end-color", PropertyId::BorderRightColor},
            {"border-block-start-color", PropertyId::BorderTopColor}, {"border-block-end-color", PropertyId::BorderBottomColor},
            {"border-inline-start-style", PropertyId::BorderLeftStyle}, {"border-inline-end-style", PropertyId::BorderRightStyle},
            {"border-block-start-style", PropertyId::BorderTopStyle}, {"border-block-end-style", PropertyId::BorderBottomStyle},
            {"border-start-start-radius", PropertyId::BorderTopLeftRadius}, {"border-start-end-radius", PropertyId::BorderTopRightRadius},
            {"border-end-start-radius", PropertyId::BorderBottomLeftRadius}, {"border-end-end-radius", PropertyId::BorderBottomRightRadius},
            {"border-inline-start", PropertyId::BorderLeft}, {"border-inline-end", PropertyId::BorderRight},
            {"border-block-start", PropertyId::BorderTop}, {"border-block-end", PropertyId::BorderBottom},
            {"-webkit-box-shadow", PropertyId::BoxShadow}, {"-webkit-transform", PropertyId::Transform},
            {"-webkit-transform-origin", PropertyId::TransformOrigin},
#if WEBKIT_WITH_TRANSFORMS_3D
            {"-webkit-perspective", PropertyId::Perspective}, {"-webkit-perspective-origin", PropertyId::PerspectiveOrigin},
            {"-webkit-transform-style", PropertyId::TransformStyle}, {"-webkit-backface-visibility", PropertyId::BackfaceVisibility},
#endif
            {"-webkit-appearance", PropertyId::Appearance}, {"-moz-appearance", PropertyId::Appearance},
            {"-webkit-flex", PropertyId::Flex}, {"-webkit-flex-direction", PropertyId::FlexDirection},
            {"-webkit-flex-wrap", PropertyId::FlexWrap}, {"-webkit-flex-grow", PropertyId::FlexGrow},
            {"-webkit-flex-shrink", PropertyId::FlexShrink}, {"-webkit-flex-basis", PropertyId::FlexBasis},
            {"-webkit-justify-content", PropertyId::JustifyContent}, {"-webkit-align-items", PropertyId::AlignItems},
            {"-webkit-align-self", PropertyId::AlignSelf}, {"-webkit-user-select", PropertyId::UserSelect},
            {"-webkit-text-decoration", PropertyId::TextDecoration}, {"-webkit-border-radius", PropertyId::BorderRadius},
            {"-webkit-box-sizing", PropertyId::BoxSizing}, {"-moz-box-sizing", PropertyId::BoxSizing},
            {"-webkit-order", PropertyId::Order}, {"-webkit-filter", PropertyId::Filter},
#if WEBKIT_WITH_FILTERS && !defined(__APPLE__)
            {"-webkit-backdrop-filter", PropertyId::BackdropFilter},
#endif
            {"-webkit-clip-path", PropertyId::ClipPath}, {"-webkit-hyphens", PropertyId::Hyphens},
            {"-webkit-mask-image", PropertyId::MaskImage}, {"-webkit-mask", PropertyId::Mask},
            {"-webkit-mask-repeat", PropertyId::MaskRepeat}, {"-webkit-mask-size", PropertyId::MaskSize},
            {"-webkit-mask-position", PropertyId::MaskPosition}, {"-webkit-mask-position-x", PropertyId::MaskPositionX},
            {"-webkit-mask-position-y", PropertyId::MaskPositionY}, {"-webkit-background-clip", PropertyId::BackgroundClip},
            {"-webkit-mask-clip", PropertyId::MaskClip}, {"-webkit-mask-origin", PropertyId::MaskOrigin},
            {"-webkit-mask-composite", PropertyId::MaskComposite},
            {"text-decoration-thickness", PropertyId::Unknown}, {"text-wrap", PropertyId::Unknown},
        };
        for (const auto& a : aliases)
            (*m)[a.first] = a.second;
        return m;
    }();
    return *map;
}

using Emit = std::function<void(PropertyId, std::uint32_t, std::uint32_t)>;

// The values of a range at the top level: [begin, end) pairs, white space skipped. A "/" or "," is its own value.
std::vector<std::pair<std::uint32_t, std::uint32_t>> values(const std::vector<Token>& t, std::uint32_t begin, std::uint32_t count)
{
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    std::uint32_t end = begin + count;
    std::uint32_t k = begin;
    while (k < end) {
        if (t[k].type == TokenType::Whitespace) {
            ++k;
            continue;
        }
        std::uint32_t e = std::uint32_t(valueEnd(t.data(), k, end));
        out.emplace_back(k, e);
        k = e;
    }
    return out;
}

std::uint32_t initialToken(std::vector<Token>& t)
{
    Token tok;
    tok.type = TokenType::Ident;
    tok.text = "initial";
    t.push_back(tok);
    return std::uint32_t(t.size() - 1);
}

std::uint32_t identToken(std::vector<Token>& t, const char* text)
{
    Token tok;
    tok.type = TokenType::Ident;
    tok.text = text;
    t.push_back(tok);
    return std::uint32_t(t.size() - 1);
}

std::uint32_t numberToken(std::vector<Token>& t, double v)
{
    Token tok;
    tok.type = TokenType::Number;
    tok.number = v;
    tok.isInteger = v == double(long(v));
    t.push_back(tok);
    return std::uint32_t(t.size() - 1);
}

bool isKeyword(const Token& t, std::initializer_list<const char*> words)
{
    if (t.type != TokenType::Ident)
        return false;
    for (const char* w : words)
        if (equalsIgnoringCase(t.text, w))
            return true;
    return false;
}

bool isCssWideKeyword(const std::vector<Token>& t, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& v)
{
    return v.size() == 1 && isKeyword(t[v[0].first], {"inherit", "initial", "unset", "revert", "revert-layer"});
}

bool isLineStyle(const Token& t)
{
    // "auto" is for outline-style only; the style validator drops it from borders.
    return isKeyword(t, {"none", "hidden", "dotted", "dashed", "solid", "double", "groove", "ridge", "inset", "outset", "auto"});
}

bool isLengthish(const Token& t)
{
    return t.type == TokenType::Dimension || t.type == TokenType::Percentage ||
           (t.type == TokenType::Number && t.number == 0) ||
           (t.type == TokenType::Function && (equalsIgnoringCase(t.text, "calc") || equalsIgnoringCase(t.text, "min") ||
                                               equalsIgnoringCase(t.text, "max") || equalsIgnoringCase(t.text, "clamp") ||
                                               equalsIgnoringCase(t.text, "var") || equalsIgnoringCase(t.text, "env")));
}

// 1 to 4 values to top, right, bottom, left.
bool boxSides(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const PropertyId (&ids)[4], const Emit& emit)
{
    auto v = values(t, begin, count);
    if (v.empty() || v.size() > 4)
        return false;
    for (const auto& x : v)
        if (t[x.first].type == TokenType::Comma || (t[x.first].type == TokenType::Delim && t[x.first].delim == '/'))
            return false;
    const std::size_t idx[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
    for (int s = 0; s < 4; ++s) {
        const auto& x = v[idx[v.size() - 1][s]];
        emit(ids[s], x.first, x.second - x.first);
    }
    return true;
}

// Two values to a pair (the second repeats the first).
bool pair(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, PropertyId a, PropertyId b, const Emit& emit)
{
    auto v = values(t, begin, count);
    if (v.empty() || v.size() > 2)
        return false;
    emit(a, v[0].first, v[0].second - v[0].first);
    const auto& second = v.size() == 2 ? v[1] : v[0];
    emit(b, second.first, second.second - second.first);
    return true;
}

// Width, style and color in any order (border, outline).
bool widthStyleColor(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, std::initializer_list<PropertyId> widths,
                     std::initializer_list<PropertyId> styles, std::initializer_list<PropertyId> colors, const Emit& emit)
{
    auto v = values(t, begin, count);
    if (isCssWideKeyword(t, v)) {
        for (PropertyId p : widths)
            emit(p, v[0].first, 1);
        for (PropertyId p : styles)
            emit(p, v[0].first, 1);
        for (PropertyId p : colors)
            emit(p, v[0].first, 1);
        return true;
    }
    std::pair<std::uint32_t, std::uint32_t> w{0, 0}, s{0, 0}, c{0, 0};
    bool hasW = false, hasS = false, hasC = false;
    for (const auto& x : v) {
        const Token& tok = t[x.first];
        if (!hasS && isLineStyle(tok)) {
            s = x;
            hasS = true;
        } else if (!hasW && (isLengthish(tok) || isKeyword(tok, {"thin", "medium", "thick"}))) {
            w = x;
            hasW = true;
        } else if (!hasC && (isColorValue(t.data() + x.first, x.second - x.first) ||
                             (tok.type == TokenType::Function && equalsIgnoringCase(tok.text, "var")))) {
            c = x;
            hasC = true;
        } else {
            return false;
        }
    }
    const std::uint32_t init = initialToken(t);
    for (PropertyId p : widths)
        hasW ? emit(p, w.first, w.second - w.first) : emit(p, init, 1);
    for (PropertyId p : styles)
        hasS ? emit(p, s.first, s.second - s.first) : emit(p, init, 1);
    for (PropertyId p : colors)
        hasC ? emit(p, c.first, c.second - c.first) : emit(p, init, 1);
    return true;
}

/// The font shorthand also sets these properties to their initial values (they have no place in its value).
void fontReset(std::uint32_t init, const Emit& emit)
{
    for (PropertyId p : {PropertyId::FontFeatureSettings, PropertyId::FontVariantNumeric, PropertyId::FontVariantAlternates,
                         PropertyId::FontKerning, PropertyId::FontVariationSettings, PropertyId::FontSizeAdjust,
                         PropertyId::FontOpticalSizing})
        emit(p, init, 1);
}

bool font(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const Emit& emit)
{
    auto v = values(t, begin, count);
    if (v.empty())
        return false;
    if (isCssWideKeyword(t, v)) {
        for (PropertyId p : {PropertyId::FontStyle, PropertyId::FontVariant, PropertyId::FontWeight, PropertyId::FontSize,
                             PropertyId::LineHeight, PropertyId::FontFamily, PropertyId::FontFeatureSettings,
                             PropertyId::FontVariantNumeric, PropertyId::FontVariantAlternates, PropertyId::FontKerning,
                             PropertyId::FontVariationSettings, PropertyId::FontSizeAdjust, PropertyId::FontOpticalSizing})
            emit(p, v[0].first, 1);
        return true;
    }
    // A system font: the system's family at 13px.
    if (v.size() == 1 && t[v[0].first].type == TokenType::Ident) {
        const std::uint32_t family = identToken(t, "system-ui");
        Token size;
        size.type = TokenType::Dimension;
        size.unit = Unit::Px;
        size.number = 13;
        size.text = "px";
        t.push_back(size);
        const std::uint32_t sizeAt = std::uint32_t(t.size() - 1);
        const std::uint32_t init = initialToken(t);
        emit(PropertyId::FontFamily, family, 1);
        emit(PropertyId::FontSize, sizeAt, 1);
        emit(PropertyId::FontStyle, init, 1);
        emit(PropertyId::FontVariant, init, 1);
        emit(PropertyId::FontWeight, init, 1);
        emit(PropertyId::LineHeight, init, 1);
        fontReset(init, emit);
        return true;
    }
    std::size_t k = 0;
    std::pair<std::uint32_t, std::uint32_t> style{0, 0}, weight{0, 0}, variant{0, 0}, size{0, 0}, lineHeight{0, 0};
    bool hasStyle = false, hasWeight = false, hasVariant = false, hasSize = false, hasLine = false;
    for (; k < v.size(); ++k) {
        const Token& tok = t[v[k].first];
        if (isKeyword(tok, {"normal"}))
            continue;
        if (!hasStyle && isKeyword(tok, {"italic", "oblique"})) {
            style = v[k];
            hasStyle = true;
        } else if (!hasVariant && isKeyword(tok, {"small-caps"})) {
            variant = v[k];
            hasVariant = true;
        } else if (!hasWeight && (isKeyword(tok, {"bold", "bolder", "lighter"}) ||
                                  (tok.type == TokenType::Number && tok.number >= 1 && tok.number <= 1000))) {
            weight = v[k];
            hasWeight = true;
        } else if (isKeyword(tok, {"ultra-condensed", "extra-condensed", "condensed", "semi-condensed", "semi-expanded",
                                   "expanded", "extra-expanded", "ultra-expanded"})) {
            continue;
        } else {
            break;
        }
    }
    if (k >= v.size())
        return false;
    size = v[k++];
    hasSize = true;
    if (k < v.size() && t[v[k].first].type == TokenType::Delim && t[v[k].first].delim == '/') {
        if (k + 1 >= v.size())
            return false;
        lineHeight = v[k + 1];
        hasLine = true;
        k += 2;
    }
    if (k >= v.size())
        return false;
    const std::uint32_t familyBegin = v[k].first;
    const std::uint32_t familyEnd = begin + count;
    const std::uint32_t init = initialToken(t);
    emit(PropertyId::FontStyle, hasStyle ? style.first : init, hasStyle ? style.second - style.first : 1);
    emit(PropertyId::FontVariant, hasVariant ? variant.first : init, hasVariant ? variant.second - variant.first : 1);
    emit(PropertyId::FontWeight, hasWeight ? weight.first : init, hasWeight ? weight.second - weight.first : 1);
    emit(PropertyId::FontSize, size.first, size.second - size.first);
    (void)hasSize;
    emit(PropertyId::LineHeight, hasLine ? lineHeight.first : init, hasLine ? lineHeight.second - lineHeight.first : 1);
    emit(PropertyId::FontFamily, familyBegin, familyEnd - familyBegin);
    fontReset(init, emit);
    return true;
}

/// The longhands of background, or of mask (which has no color, and has the boxes and composite of each layer).
struct LayerProperties
{
    PropertyId color, image, repeat, positionX, positionY, size;
    PropertyId clip = PropertyId::Unknown, origin = PropertyId::Unknown, composite = PropertyId::Unknown;
};
const LayerProperties kBackground{PropertyId::BackgroundColor, PropertyId::BackgroundImage, PropertyId::BackgroundRepeat,
                                  PropertyId::BackgroundPositionX, PropertyId::BackgroundPositionY, PropertyId::BackgroundSize};
const LayerProperties kMask{PropertyId::Unknown,      PropertyId::MaskImage,  PropertyId::MaskRepeat,
                            PropertyId::MaskPositionX, PropertyId::MaskPositionY, PropertyId::MaskSize,
                            PropertyId::MaskClip,     PropertyId::MaskOrigin, PropertyId::MaskComposite};

bool background(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const Emit& emit,
                const LayerProperties& props = kBackground)
{
    const bool mask = props.color == PropertyId::Unknown;
    auto all = values(t, begin, count);
    if (isCssWideKeyword(t, all)) {
        for (PropertyId p : {props.color, props.image, props.repeat, props.positionX, props.positionY, props.size, props.clip,
                             props.origin, props.composite})
            if (p != PropertyId::Unknown)
                emit(p, all[0].first, 1);
        return true;
    }
    // Layers: the image of the first, the color of the last.
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> layers(1);
    for (const auto& x : all) {
        if (t[x.first].type == TokenType::Comma)
            layers.emplace_back();
        else
            layers.back().push_back(x);
    }
    using Range = std::pair<std::uint32_t, std::uint32_t>;
    Range color{0, 0};
    bool hasColor = false;
    // (What each layer gives.)
    struct Found
    {
        Range image{0, 0}, repeat{0, 0}, sizeRange{0, 0};
        std::vector<Range> position;
        bool hasImage = false, hasRepeat = false, hasSize = false;
        // A mask: the boxes (the first is the origin, and the clip when there is no second one), no-clip, the composite.
        std::vector<Range> boxes;
        Range noClip{0, 0}, composite{0, 0};
    };
    std::vector<Found> found(layers.size());
    for (std::size_t li = 0; li < layers.size(); ++li) {
        const auto& v = layers[li];
        Range& image = found[li].image;
        Range& repeat = found[li].repeat;
        Range& sizeRange = found[li].sizeRange;
        std::vector<Range>& position = found[li].position;
        bool& hasImage = found[li].hasImage;
        bool& hasRepeat = found[li].hasRepeat;
        bool& hasSize = found[li].hasSize;
        bool afterSlash = false;
        for (std::size_t k = 0; k < v.size(); ++k) {
            const auto& x = v[k];
            const Token& tok = t[x.first];
            if (tok.type == TokenType::Delim && tok.delim == '/') {
                afterSlash = true;
                continue;
            }
            if (afterSlash) {
                // One or two size values.
                if (!hasSize) {
                    sizeRange.first = x.first;
                    sizeRange.second = x.second;
                    if (k + 1 < v.size() && (isLengthish(t[v[k + 1].first]) || isKeyword(t[v[k + 1].first], {"auto"}))) {
                        sizeRange.second = v[k + 1].second;
                        ++k;
                    }
                    hasSize = true;
                }
                afterSlash = false;
                continue;
            }
            if (tok.type == TokenType::Url || isKeyword(tok, {"none"}) ||
                (tok.type == TokenType::Function && (asciiLower(tok.text).find("gradient") != std::string::npos ||
                                                     equalsIgnoringCase(tok.text, "url") ||
                                                     equalsIgnoringCase(tok.text, "image-set") ||
                                                     equalsIgnoringCase(tok.text, "-webkit-image-set")))) {
                if (!hasImage) {
                    image = x;
                    hasImage = true;
                }
            } else if (isKeyword(tok, {"repeat", "repeat-x", "repeat-y", "no-repeat", "space", "round"})) {
                if (!hasRepeat) {
                    repeat = x;
                    hasRepeat = true;
                }
            } else if (isKeyword(tok, {"left", "right", "top", "bottom", "center"}) || isLengthish(tok)) {
                position.push_back(x);
            } else if (mask && isKeyword(tok, {"border-box", "padding-box", "content-box", "fill-box", "stroke-box", "view-box"})) {
                found[li].boxes.push_back(x);
            } else if (mask && isKeyword(tok, {"no-clip"})) {
                found[li].noClip = x;
            } else if (mask && isKeyword(tok, {"add", "subtract", "intersect", "exclude"})) {
                found[li].composite = x;
            } else if (isKeyword(tok, {"fixed", "scroll", "local", "border-box", "padding-box", "content-box", "text"})) {
                continue;
            } else if (mask && isKeyword(tok, {"alpha", "luminance", "match-source"})) {
                continue;
            } else if (mask) {
                return false;
            } else if (li + 1 == layers.size() && isColorValue(t.data() + x.first, x.second - x.first)) {
                color = x;
                hasColor = true;
            } else if (tok.type == TokenType::Function && equalsIgnoringCase(tok.text, "var")) {
                // A var() in a background that was not expanded at cascade time: take it as the color.
                color = x;
                hasColor = true;
            } else {
                return false;
            }
        }
    }
    const std::uint32_t init = initialToken(t);
    if (!mask)
        emit(props.color, hasColor ? color.first : init, hasColor ? color.second - color.first : 1);
    // Positions: "x y", or keywords in either order. `none` is the token for a layer that gives no position.
    const auto positionOf = [&](std::vector<Range> position, std::uint32_t none, std::uint32_t& px, std::uint32_t& pxn,
                                std::uint32_t& py, std::uint32_t& pyn) {
        px = py = none;
        pxn = pyn = 1;
        if (position.empty())
            return;
        if (position.size() >= 3) {
            // "right 10px bottom 4px", "right 10px top": an edge keyword takes the length after it as its offset.
            std::vector<Range> groups;
            for (std::size_t k = 0; k < position.size(); ++k) {
                const bool edge = isKeyword(t[position[k].first], {"left", "right", "top", "bottom"});
                if (edge && k + 1 < position.size() && !isKeyword(t[position[k + 1].first], {"left", "right", "top", "bottom", "center"})) {
                    groups.push_back({position[k].first, position[k + 1].second});
                    ++k;
                } else {
                    groups.push_back(position[k]);
                }
            }
            position = std::move(groups);
        }
        auto setX = [&](const std::pair<std::uint32_t, std::uint32_t>& p) { px = p.first, pxn = p.second - p.first; };
        auto setY = [&](const std::pair<std::uint32_t, std::uint32_t>& p) { py = p.first, pyn = p.second - p.first; };
        if (position.size() == 1) {
            const Token& a = t[position[0].first];
            if (isKeyword(a, {"top", "bottom"})) {
                setY(position[0]);
                px = identToken(t, "center");
            } else {
                setX(position[0]);
                py = identToken(t, "center");
            }
        } else {
            const Token& a = t[position[0].first];
            const Token& b = t[position[1].first];
            if (isKeyword(a, {"top", "bottom"}) || isKeyword(b, {"left", "right"})) {
                setY(position[0]);
                setX(position[1]);
            } else {
                setX(position[0]);
                setY(position[1]);
            }
        }
    };
    std::uint32_t px, pxn, py, pyn;
    if (found.size() == 1) {
        const Found& f = found[0];
        emit(props.image, f.hasImage ? f.image.first : init, f.hasImage ? f.image.second - f.image.first : 1);
        emit(props.repeat, f.hasRepeat ? f.repeat.first : init, f.hasRepeat ? f.repeat.second - f.repeat.first : 1);
        emit(props.size, f.hasSize ? f.sizeRange.first : init, f.hasSize ? f.sizeRange.second - f.sizeRange.first : 1);
        positionOf(f.position, init, px, pxn, py, pyn);
        emit(props.positionX, px, pxn);
        emit(props.positionY, py, pyn);
        if (mask) {
            const Range origin = f.boxes.empty() ? Range{init, init + 1} : f.boxes[0];
            const Range clip = f.noClip.second ? f.noClip : f.boxes.size() > 1 ? f.boxes[1] : origin;
            const Range composite = f.composite.second ? f.composite : Range{init, init + 1};
            emit(props.origin, origin.first, origin.second - origin.first);
            emit(props.clip, clip.first, clip.second - clip.first);
            emit(props.composite, composite.first, composite.second - composite.first);
        }
        return true;
    }
    // Several layers: each longhand gets the list of its values, with the initial value where a layer gives none.
    Token comma, zero;
    comma.type = TokenType::Comma;
    zero.type = TokenType::Percentage;
    zero.number = 0;
    const auto list = [&](PropertyId id, const std::function<Range(const Found&)>& value) {
        std::vector<Token> tokens;
        for (const Found& f : found) {
            if (&f != &found[0])
                tokens.push_back(comma);
            const Range r = value(f);
            for (std::uint32_t k = r.first; k < r.second; ++k)
                tokens.push_back(t[k]);
        }
        const std::uint32_t start = std::uint32_t(t.size());
        t.insert(t.end(), tokens.begin(), tokens.end());
        emit(id, start, std::uint32_t(tokens.size()));
    };
    const std::uint32_t noImage = identToken(t, "none"), repeats = identToken(t, "repeat"), automatic = identToken(t, "auto");
    t.push_back(zero);
    const std::uint32_t origin = std::uint32_t(t.size() - 1);
    list(props.image, [&](const Found& f) { return f.hasImage ? f.image : Range{noImage, noImage + 1}; });
    list(props.repeat, [&](const Found& f) { return f.hasRepeat ? f.repeat : Range{repeats, repeats + 1}; });
    list(props.size, [&](const Found& f) { return f.hasSize ? f.sizeRange : Range{automatic, automatic + 1}; });
    list(props.positionX, [&](const Found& f) {
        positionOf(f.position, origin, px, pxn, py, pyn);
        return Range{px, px + pxn};
    });
    list(props.positionY, [&](const Found& f) {
        positionOf(f.position, origin, px, pxn, py, pyn);
        return Range{py, py + pyn};
    });
    if (mask) {
        const std::uint32_t borderBox = identToken(t, "border-box"), add = identToken(t, "add");
        const auto originOf = [&](const Found& f) { return f.boxes.empty() ? Range{borderBox, borderBox + 1} : f.boxes[0]; };
        list(props.origin, originOf);
        list(props.clip, [&](const Found& f) { return f.noClip.second ? f.noClip : f.boxes.size() > 1 ? f.boxes[1] : originOf(f); });
        list(props.composite, [&](const Found& f) { return f.composite.second ? f.composite : Range{add, add + 1}; });
    }
    return true;
}

bool flex(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const Emit& emit)
{
    auto v = values(t, begin, count);
    if (v.empty() || v.size() > 3)
        return false;
    if (isCssWideKeyword(t, v)) {
        emit(PropertyId::FlexGrow, v[0].first, 1);
        emit(PropertyId::FlexShrink, v[0].first, 1);
        emit(PropertyId::FlexBasis, v[0].first, 1);
        return true;
    }
    if (v.size() == 1 && isKeyword(t[v[0].first], {"none", "auto"})) {
        const bool none = isKeyword(t[v[0].first], {"none"});
        emit(PropertyId::FlexGrow, numberToken(t, none ? 0 : 1), 1);
        emit(PropertyId::FlexShrink, numberToken(t, none ? 0 : 1), 1);
        emit(PropertyId::FlexBasis, identToken(t, "auto"), 1);
        return true;
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> numbers;
    std::pair<std::uint32_t, std::uint32_t> basis{0, 0};
    bool hasBasis = false;
    for (const auto& x : v) {
        const Token& tok = t[x.first];
        if (tok.type == TokenType::Number && !(hasBasis == false && numbers.size() == 2 && tok.number == 0)) {
            if (numbers.size() >= 2)
                return false;
            numbers.push_back(x);
        } else if (!hasBasis && (isLengthish(tok) || isKeyword(tok, {"auto", "content", "max-content", "min-content", "fit-content"}))) {
            basis = x;
            hasBasis = true;
        } else {
            return false;
        }
    }
    emit(PropertyId::FlexGrow, numbers.empty() ? numberToken(t, 1) : numbers[0].first, 1);
    emit(PropertyId::FlexShrink, numbers.size() > 1 ? numbers[1].first : numberToken(t, 1), 1);
    if (hasBasis) {
        emit(PropertyId::FlexBasis, basis.first, basis.second - basis.first);
    } else {
        Token zero;
        zero.type = TokenType::Percentage;
        zero.number = 0;
        t.push_back(zero);
        emit(PropertyId::FlexBasis, std::uint32_t(t.size() - 1), 1);
    }
    return true;
}

// text-box: normal, or a trim and an edge in any order. An edge with no trim trims both sides.
bool textBox(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const Emit& emit)
{
    auto v = values(t, begin, count);
    if (v.empty() || v.size() > 3)
        return false;
    if (isCssWideKeyword(t, v)) {
        emit(PropertyId::TextBoxTrim, v[0].first, 1);
        emit(PropertyId::TextBoxEdge, v[0].first, 1);
        return true;
    }
    std::uint32_t trim = 0, edgeBegin = 0, edgeEnd = 0;
    bool hasTrim = false;
    if (!(v.size() == 1 && isKeyword(t[v[0].first], {"normal"}))) {
        for (const auto& x : v) {
            if (!hasTrim && isKeyword(t[x.first], {"none", "trim-start", "trim-end", "trim-both"})) {
                hasTrim = true;
                trim = x.first;
            } else if (isKeyword(t[x.first], {"auto", "text", "cap", "ex", "alphabetic", "ideographic", "ideographic-ink"})) {
                if (edgeEnd == 0)
                    edgeBegin = x.first;
                edgeEnd = x.second;
            } else {
                return false;
            }
        }
        if (!hasTrim)
            trim = identToken(t, "trim-both");
    } else {
        trim = identToken(t, "none");
    }
    emit(PropertyId::TextBoxTrim, trim, 1);
    if (edgeEnd)
        emit(PropertyId::TextBoxEdge, edgeBegin, edgeEnd - edgeBegin);
    else
        emit(PropertyId::TextBoxEdge, identToken(t, "auto"), 1);
    return true;
}

bool anyOrder(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count,
              std::initializer_list<std::pair<PropertyId, bool (*)(const std::vector<Token>&, std::uint32_t, std::uint32_t)>> parts,
              const Emit& emit)
{
    auto v = values(t, begin, count);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> found(parts.size(), {0, 0});
    std::vector<bool> has(parts.size(), false);
    if (isCssWideKeyword(t, v)) {
        for (const auto& p : parts)
            emit(p.first, v[0].first, 1);
        return true;
    }
    for (const auto& x : v) {
        bool taken = false;
        std::size_t i = 0;
        for (const auto& p : parts) {
            if (!has[i] && p.second(t, x.first, x.second)) {
                has[i] = true;
                found[i] = x;
                taken = true;
                break;
            }
            ++i;
        }
        if (!taken) {
            // text-decoration-line takes several keywords: "underline overline".
            if (has[0] && parts.begin()->first == PropertyId::TextDecorationLine && isKeyword(t[x.first], {"underline", "overline", "line-through", "blink"})) {
                found[0].second = x.second;
                continue;
            }
            return false;
        }
    }
    const std::uint32_t init = initialToken(t);
    std::size_t i = 0;
    for (const auto& p : parts) {
        has[i] ? emit(p.first, found[i].first, found[i].second - found[i].first) : emit(p.first, init, 1);
        ++i;
    }
    return true;
}

bool isDecorationLine(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isKeyword(t[b], {"none", "underline", "overline", "line-through", "blink"});
}
bool isDecorationStyle(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isKeyword(t[b], {"solid", "double", "dotted", "dashed", "wavy"});
}
bool isColorRange(const std::vector<Token>& t, std::uint32_t b, std::uint32_t e)
{
    return isColorValue(t.data() + b, e - b) || (t[b].type == TokenType::Function && equalsIgnoringCase(t[b].text, "var"));
}
bool isListType(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return (t[b].type == TokenType::Ident && !isKeyword(t[b], {"inside", "outside"})) || t[b].type == TokenType::String;
}
bool isListPosition(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isKeyword(t[b], {"inside", "outside"});
}
bool isImage(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return t[b].type == TokenType::Url || (t[b].type == TokenType::Function && equalsIgnoringCase(t[b].text, "url")) ||
           isKeyword(t[b], {"none"});
}
bool isFlexDirection(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isKeyword(t[b], {"row", "row-reverse", "column", "column-reverse"});
}
bool isFlexWrap(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isKeyword(t[b], {"nowrap", "wrap", "wrap-reverse"});
}
bool isThickness(const std::vector<Token>& t, std::uint32_t b, std::uint32_t)
{
    return isLengthish(t[b]) || isKeyword(t[b], {"auto", "from-font"});
}

// "a / b": start and end.
bool slashPair(std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, PropertyId a, PropertyId b, const Emit& emit)
{
    std::uint32_t end = begin + count, slash = end;
    for (std::uint32_t k = begin; k < end; ++k)
        if (t[k].type == TokenType::Delim && t[k].delim == '/')
            slash = k;
    emit(a, begin, slash - begin);
    if (slash < end) {
        emit(b, slash + 1, end - slash - 1);
    } else {
        // A custom ident repeats; anything else ends at auto.
        auto v = values(t, begin, count);
        if (v.size() == 1 && t[v[0].first].type == TokenType::Ident)
            emit(b, v[0].first, 1);
        else
            emit(b, identToken(t, "auto"), 1);
    }
    return true;
}

}  // namespace

PropertyId propertyByName(std::string_view name)
{
    if (name.size() > 2 && name[0] == '-' && name[1] == '-')
        return PropertyId::Custom;
    const auto& map = nameMap();
    auto it = map.find(name);
    if (it != map.end())
        return it->second;
    std::string lower = asciiLower(name);
    it = map.find(lower);
    return it != map.end() ? it->second : PropertyId::Unknown;
}

std::string_view propertyName(PropertyId id)
{
    if (isLonghand(id))
        return kLonghands[std::size_t(id)].name;
    if (isShorthand(id))
        return kShorthands[std::size_t(id) - kLonghandCount - 1];
    return {};
}

bool isInherited(PropertyId id) { return isLonghand(id) && kLonghands[std::size_t(id)].inherited; }

bool expandShorthand(PropertyId sh, std::vector<Token>& t, std::uint32_t begin, std::uint32_t count, const Emit& emit)
{
    using P = PropertyId;
    switch (sh) {
    case P::Margin: {
        static const P ids[4] = {P::MarginTop, P::MarginRight, P::MarginBottom, P::MarginLeft};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::Padding: {
        static const P ids[4] = {P::PaddingTop, P::PaddingRight, P::PaddingBottom, P::PaddingLeft};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::Inset: {
        static const P ids[4] = {P::Top, P::Right, P::Bottom, P::Left};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::BorderWidth: {
        static const P ids[4] = {P::BorderTopWidth, P::BorderRightWidth, P::BorderBottomWidth, P::BorderLeftWidth};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::BorderStyle: {
        static const P ids[4] = {P::BorderTopStyle, P::BorderRightStyle, P::BorderBottomStyle, P::BorderLeftStyle};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::BorderColor: {
        static const P ids[4] = {P::BorderTopColor, P::BorderRightColor, P::BorderBottomColor, P::BorderLeftColor};
        return boxSides(t, begin, count, ids, emit);
    }
    case P::BorderRadius: {
        // The vertical radii after "/" are not kept: corners are circular.
        std::uint32_t end = begin + count;
        for (std::uint32_t k = begin; k < end; ++k)
            if (t[k].type == TokenType::Delim && t[k].delim == '/')
                end = k;
        static const P ids[4] = {P::BorderTopLeftRadius, P::BorderTopRightRadius, P::BorderBottomRightRadius,
                                 P::BorderBottomLeftRadius};
        return boxSides(t, begin, end - begin, ids, emit);
    }
    case P::Border:
        return widthStyleColor(t, begin, count,
                               {P::BorderTopWidth, P::BorderRightWidth, P::BorderBottomWidth, P::BorderLeftWidth},
                               {P::BorderTopStyle, P::BorderRightStyle, P::BorderBottomStyle, P::BorderLeftStyle},
                               {P::BorderTopColor, P::BorderRightColor, P::BorderBottomColor, P::BorderLeftColor}, emit);
    case P::BorderTop:
        return widthStyleColor(t, begin, count, {P::BorderTopWidth}, {P::BorderTopStyle}, {P::BorderTopColor}, emit);
    case P::BorderRight:
        return widthStyleColor(t, begin, count, {P::BorderRightWidth}, {P::BorderRightStyle}, {P::BorderRightColor}, emit);
    case P::BorderBottom:
        return widthStyleColor(t, begin, count, {P::BorderBottomWidth}, {P::BorderBottomStyle}, {P::BorderBottomColor}, emit);
    case P::BorderLeft:
        return widthStyleColor(t, begin, count, {P::BorderLeftWidth}, {P::BorderLeftStyle}, {P::BorderLeftColor}, emit);
    case P::BorderInline:
        return widthStyleColor(t, begin, count, {P::BorderLeftWidth, P::BorderRightWidth},
                               {P::BorderLeftStyle, P::BorderRightStyle}, {P::BorderLeftColor, P::BorderRightColor}, emit);
    case P::BorderBlock:
        return widthStyleColor(t, begin, count, {P::BorderTopWidth, P::BorderBottomWidth},
                               {P::BorderTopStyle, P::BorderBottomStyle}, {P::BorderTopColor, P::BorderBottomColor}, emit);
    case P::Outline:
        return widthStyleColor(t, begin, count, {P::OutlineWidth}, {P::OutlineStyle}, {P::OutlineColor}, emit);
    case P::Background:
        return background(t, begin, count, emit);
    case P::Mask:
        return background(t, begin, count, emit, kMask);
    case P::BackgroundPosition:
    case P::MaskPosition: {
        const PropertyId xId = sh == P::MaskPosition ? P::MaskPositionX : P::BackgroundPositionX;
        const PropertyId yId = sh == P::MaskPosition ? P::MaskPositionY : P::BackgroundPositionY;
        using Range = std::pair<std::uint32_t, std::uint32_t>;
        // The x and the y of one layer ("x y", or keywords in either order). False when the value is bad.
        const auto layer = [&](std::vector<Range> first, Range& x, Range& y) {
            if (first.empty())
                return false;
            if (first.size() == 1) {
                const std::uint32_t center = identToken(t, "center");
                if (isKeyword(t[first[0].first], {"top", "bottom"}))
                    x = Range{center, center + 1}, y = first[0];
                else
                    x = first[0], y = Range{center, center + 1};
                return true;
            }
            if (first.size() >= 3) {
                // "right 10px bottom 4px", "right 10px top": an edge keyword takes the length after it as its offset.
                std::vector<Range> groups;
                for (std::size_t k = 0; k < first.size(); ++k) {
                    const bool edge = isKeyword(t[first[k].first], {"left", "right", "top", "bottom"});
                    if (edge && k + 1 < first.size() && !isKeyword(t[first[k + 1].first], {"left", "right", "top", "bottom", "center"})) {
                        groups.push_back({first[k].first, first[k + 1].second});
                        ++k;
                    } else {
                        groups.push_back(first[k]);
                    }
                }
                if (groups.size() != 2)
                    return false;
                first = std::move(groups);
            }
            const bool swap = isKeyword(t[first[0].first], {"top", "bottom"}) || isKeyword(t[first[1].first], {"left", "right"});
            x = swap ? first[1] : first[0];
            y = swap ? first[0] : first[1];
            return true;
        };
        // (A list has a position for each image layer: the x and the y longhands get the lists of their parts.)
        std::vector<std::vector<Range>> layers(1);
        for (const auto& value : values(t, begin, count)) {
            if (t[value.first].type == TokenType::Comma)
                layers.emplace_back();
            else
                layers.back().push_back(value);
        }
        std::vector<Token> xs, ys;
        Token comma;
        comma.type = TokenType::Comma;
        for (const auto& l : layers) {
            Range x, y;
            if (!layer(l, x, y))
                return false;
            if (layers.size() == 1) {
                emit(xId, x.first, x.second - x.first);
                emit(yId, y.first, y.second - y.first);
                return true;
            }
            if (!xs.empty()) {
                xs.push_back(comma);
                ys.push_back(comma);
            }
            xs.insert(xs.end(), t.begin() + x.first, t.begin() + x.second);
            ys.insert(ys.end(), t.begin() + y.first, t.begin() + y.second);
        }
        const std::uint32_t xStart = std::uint32_t(t.size());
        t.insert(t.end(), xs.begin(), xs.end());
        const std::uint32_t yStart = std::uint32_t(t.size());
        t.insert(t.end(), ys.begin(), ys.end());
        emit(xId, xStart, std::uint32_t(xs.size()));
        emit(yId, yStart, std::uint32_t(ys.size()));
        return true;
    }
    case P::Font:
        return font(t, begin, count, emit);
    case P::Flex:
        return flex(t, begin, count, emit);
    case P::FlexFlow:
        return anyOrder(t, begin, count, {{P::FlexDirection, isFlexDirection}, {P::FlexWrap, isFlexWrap}}, emit);
    case P::Gap:
    case P::GridGap:
        return pair(t, begin, count, P::RowGap, P::ColumnGap, emit);
    case P::ListStyle:
        return anyOrder(t, begin, count,
                        // The type first: a lone "none" is the type's (and the image's initial value is none too).
                        {{P::ListStylePosition, isListPosition}, {P::ListStyleType, isListType}, {P::ListStyleImage, isImage}},
                        emit);
    case P::Overflow:
        return pair(t, begin, count, P::OverflowX, P::OverflowY, emit);
    case P::TextDecoration:
        return anyOrder(t, begin, count,
                        {{P::TextDecorationLine, isDecorationLine}, {P::TextDecorationStyle, isDecorationStyle},
                         {P::TextDecorationColor, isColorRange}, {P::Unknown, isThickness}},
                        [&](PropertyId p, std::uint32_t b, std::uint32_t c) {
                            if (p != P::Unknown)
                                emit(p, b, c);
                        });
    case P::PlaceItems:
        return pair(t, begin, count, P::AlignItems, P::JustifyItems, emit);
    case P::PlaceContent:
        return pair(t, begin, count, P::AlignContent, P::JustifyContent, emit);
    case P::PlaceSelf:
        return pair(t, begin, count, P::AlignSelf, P::JustifySelf, emit);
    case P::TextBox:
        return textBox(t, begin, count, emit);
    case P::Animation: {
        // Each animation of the list. The longhands get new comma lists at the end of `t`.
        struct One
        {
            Token name, fill, count, direction, play;
            std::pair<std::uint32_t, std::uint32_t> time[2] = {}, timing = {};  // ranges of `t`; empty: the initial value
        };
        std::vector<One> list;
        // The values of each animation, split at the commas of the top level.
        std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> groups(1);
        for (const auto& v : values(t, begin, count)) {
            if (t[v.first].type == TokenType::Comma)
                groups.emplace_back();
            else
                groups.back().push_back(v);
        }
        for (const auto& group : groups) {
            One one;
            one.name.type = one.fill.type = one.direction.type = one.play.type = TokenType::Ident;
            one.name.text = one.fill.text = "none";
            one.direction.text = "normal";
            one.play.text = "running";
            one.count.type = TokenType::Number;
            one.count.number = 1;
            one.count.isInteger = true;
            bool haveName = false, haveFill = false, haveCount = false, haveTiming = false, haveDirection = false,
                 havePlay = false;
            int times = 0;
            for (const auto& v : group) {
                const Token& x = t[v.first];
                if (v.second - v.first != 1 && x.type != TokenType::Function)
                    return false;
                if (((x.type == TokenType::Dimension && (x.unit == Unit::S || x.unit == Unit::Ms)) ||
                     (x.type == TokenType::Function && equalsIgnoringCase(x.text, "calc"))) && times < 2) {
                    one.time[times++] = v;
                } else if (!haveTiming && (x.type == TokenType::Function ||
                                           isKeyword(x, {"ease", "ease-in", "ease-out", "ease-in-out", "linear",
                                                         "step-start", "step-end"}))) {
                    if (x.type == TokenType::Function && !equalsIgnoringCase(x.text, "cubic-bezier") &&
                        !equalsIgnoringCase(x.text, "steps") && !equalsIgnoringCase(x.text, "linear"))
                        return false;
                    one.timing = v;
                    haveTiming = true;
                } else if (!haveCount && ((x.type == TokenType::Number && x.number >= 0) || isKeyword(x, {"infinite"}))) {
                    one.count = x;
                    haveCount = true;
                } else if (!haveDirection && isKeyword(x, {"normal", "reverse", "alternate", "alternate-reverse"})) {
                    one.direction = x;
                    haveDirection = true;
                } else if (!haveFill && isKeyword(x, {"none", "forwards", "backwards", "both"})) {
                    one.fill = x;
                    haveFill = true;
                } else if (!havePlay && isKeyword(x, {"running", "paused"})) {
                    one.play = x;
                    havePlay = true;
                } else if (!haveName && (x.type == TokenType::Ident || x.type == TokenType::String) &&
                           !isKeyword(x, {"initial", "inherit", "unset", "revert", "revert-layer", "default"})) {
                    one.name = x;
                    haveName = true;
                } else {
                    return false;
                }
            }
            list.push_back(one);
        }
        Token comma;
        comma.type = TokenType::Comma;
        auto emitList = [&](PropertyId p, Token One::*field) {
            const std::uint32_t first = std::uint32_t(t.size());
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (i)
                    t.push_back(comma);
                t.push_back(list[i].*field);
            }
            emit(p, first, std::uint32_t(t.size()) - first);
        };
        // A list of ranges; `initial` stands for an empty one.
        auto emitRanges = [&](PropertyId p, const std::function<std::pair<std::uint32_t, std::uint32_t>(const One&)>& range,
                              const Token& initial) {
            const std::uint32_t first = std::uint32_t(t.size());
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (i)
                    t.push_back(comma);
                const auto r = range(list[i]);
                if (r.first == r.second)
                    t.push_back(initial);
                for (std::uint32_t k = r.first; k < r.second; ++k) {
                    const Token copy = t[k];
                    t.push_back(copy);
                }
            }
            emit(p, first, std::uint32_t(t.size()) - first);
        };
        Token zero, ease;
        zero.type = TokenType::Dimension;
        zero.unit = Unit::S;
        zero.text = "s";
        ease.type = TokenType::Ident;
        ease.text = "ease";
        emitList(P::AnimationName, &One::name);
        emitList(P::AnimationFillMode, &One::fill);
        emitList(P::AnimationIterationCount, &One::count);
        emitList(P::AnimationDirection, &One::direction);
        emitList(P::AnimationPlayState, &One::play);
        emitRanges(P::AnimationDuration, [](const One& o) { return o.time[0]; }, zero);
        emitRanges(P::AnimationDelay, [](const One& o) { return o.time[1]; }, zero);
        emitRanges(P::AnimationTimingFunction, [](const One& o) { return o.timing; }, ease);
        return true;
    }
    case P::Transition: {
        // Each transition of the list: a property (or all, none), a duration, a timing function and a delay.
        struct One
        {
            std::pair<std::uint32_t, std::uint32_t> property = {}, time[2] = {}, timing = {};
        };
        std::vector<One> list;
        std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> groups(1);
        for (const auto& v : values(t, begin, count)) {
            if (t[v.first].type == TokenType::Comma)
                groups.emplace_back();
            else
                groups.back().push_back(v);
        }
        for (const auto& group : groups) {
            One one;
            int times = 0;
            if (group.empty())
                return false;
            for (const auto& v : group) {
                const Token& x = t[v.first];
                if (v.second - v.first != 1 && x.type != TokenType::Function)
                    return false;
                if (((x.type == TokenType::Dimension && (x.unit == Unit::S || x.unit == Unit::Ms)) ||
                     (x.type == TokenType::Function && equalsIgnoringCase(x.text, "calc"))) && times < 2) {
                    one.time[times++] = v;
                } else if (one.timing.first == one.timing.second &&
                           (x.type == TokenType::Function || isKeyword(x, {"ease", "ease-in", "ease-out", "ease-in-out", "linear",
                                                                           "step-start", "step-end"}))) {
                    if (x.type == TokenType::Function && !equalsIgnoringCase(x.text, "cubic-bezier") &&
                        !equalsIgnoringCase(x.text, "steps") && !equalsIgnoringCase(x.text, "linear"))
                        return false;
                    one.timing = v;
                } else if (one.property.first == one.property.second && x.type == TokenType::Ident &&
                           !isKeyword(x, {"initial", "inherit", "unset", "revert", "revert-layer", "default", "normal", "allow-discrete"})) {
                    one.property = v;
                } else if (!isKeyword(x, {"normal", "allow-discrete"})) {
                    return false;
                }
            }
            list.push_back(one);
        }
        Token comma, zero, ease, all;
        comma.type = TokenType::Comma;
        zero.type = TokenType::Dimension;
        zero.unit = Unit::S;
        zero.text = "s";
        ease.type = all.type = TokenType::Ident;
        ease.text = "ease";
        all.text = "all";
        auto emitRanges = [&](PropertyId p, const std::function<std::pair<std::uint32_t, std::uint32_t>(const One&)>& range,
                              const Token& initial) {
            const std::uint32_t first = std::uint32_t(t.size());
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (i)
                    t.push_back(comma);
                const auto r = range(list[i]);
                if (r.first == r.second)
                    t.push_back(initial);
                for (std::uint32_t k = r.first; k < r.second; ++k) {
                    const Token copy = t[k];
                    t.push_back(copy);
                }
            }
            emit(p, first, std::uint32_t(t.size()) - first);
        };
        emitRanges(P::TransitionProperty, [](const One& o) { return o.property; }, all);
        emitRanges(P::TransitionDuration, [](const One& o) { return o.time[0]; }, zero);
        emitRanges(P::TransitionDelay, [](const One& o) { return o.time[1]; }, zero);
        emitRanges(P::TransitionTimingFunction, [](const One& o) { return o.timing; }, ease);
        return true;
    }
    case P::Container: {
        // <name> [ / <type> ]: the type is normal when it is not given.
        auto v = values(t, begin, count);
        std::size_t slash = v.size();
        for (std::size_t k = 0; k < v.size(); ++k)
            if (t[v[k].first].type == TokenType::Delim && t[v[k].first].delim == '/')
                slash = k;
        if (slash == 0 || slash + 1 == v.size() || (slash < v.size() && slash + 2 != v.size()))
            return false;
        emit(P::ContainerName, v[0].first, v[slash - 1].second - v[0].first);
        if (slash < v.size())
            emit(P::ContainerType, v[slash + 1].first, v[slash + 1].second - v[slash + 1].first);
        else
            emit(P::ContainerType, identToken(t, "normal"), 1);
        return true;
    }
    case P::GridColumn:
        return slashPair(t, begin, count, P::GridColumnStart, P::GridColumnEnd, emit);
    case P::GridRow:
        return slashPair(t, begin, count, P::GridRowStart, P::GridRowEnd, emit);
    case P::GridArea: {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> parts;
        std::uint32_t start = begin, end = begin + count;
        for (std::uint32_t k = begin; k <= end; ++k) {
            if (k == end || (t[k].type == TokenType::Delim && t[k].delim == '/')) {
                parts.emplace_back(start, k);
                start = k + 1;
            }
        }
        const P ids[4] = {P::GridRowStart, P::GridColumnStart, P::GridRowEnd, P::GridColumnEnd};
        // A missing value repeats the one it pairs with when that is a name (row-start for column-start, the start
        // for the end); else it is auto.
        auto isName = [&](std::size_t k) {
            auto v = values(t, parts[k].first, parts[k].second - parts[k].first);
            return v.size() == 1 && t[v[0].first].type == TokenType::Ident && !isKeyword(t[v[0].first], {"auto", "span"});
        };
        for (int k = 0; k < 4; ++k) {
            if (k < int(parts.size())) {
                emit(ids[k], parts[std::size_t(k)].first, parts[std::size_t(k)].second - parts[std::size_t(k)].first);
                continue;
            }
            const std::size_t from = k == 1 || (k == 3 && parts.size() < 2) ? 0 : std::size_t(k - 2);
            if (from < parts.size() && isName(from))
                emit(ids[k], parts[from].first, parts[from].second - parts[from].first);
            else
                emit(ids[k], identToken(t, "auto"), 1);
        }
        return true;
    }
    case P::GridTemplate:
    case P::Grid: {
        std::uint32_t end = begin + count, slash = end;
        for (std::uint32_t k = begin; k < end; ++k)
            if (t[k].type == TokenType::Delim && t[k].delim == '/') {
                slash = k;
                break;
            }
        // "rows / columns", or areas: [ <line-names>? <string> <track-size>? <line-names>? ]+ [ / <track-list> ]?.
        // (No auto-flow forms.)
        bool areas = false;
        for (std::uint32_t k = begin; k < end; ++k) {
            if (isKeyword(t[k], {"auto-flow"}))
                return false;
            areas = areas || t[k].type == TokenType::String;
        }
        if (areas) {
            // The strings, and the rows (auto for a string without a size), each as tokens of their own at the end.
            const std::uint32_t names = std::uint32_t(t.size());
            for (std::uint32_t k = begin; k < slash; ++k)
                if (t[k].type == TokenType::String) {
                    const Token copy = t[k];
                    t.push_back(copy);
                }
            const std::uint32_t rows = std::uint32_t(t.size());
            Token space;
            space.type = TokenType::Whitespace;
            bool sizeDue = false;  // a string came, and no size after it yet
            for (std::uint32_t k = begin; k < slash; ++k) {
                if (t[k].type == TokenType::Whitespace)
                    continue;
                if (sizeDue && (t[k].type == TokenType::String || t[k].type == TokenType::LeftBracket)) {
                    identToken(t, "auto");
                    t.push_back(space);
                }
                sizeDue = t[k].type == TokenType::String;
                if (sizeDue)
                    continue;
                const Token copy = t[k];
                t.push_back(copy);
                t.push_back(space);
            }
            if (sizeDue)
                identToken(t, "auto");
            emit(P::GridTemplateAreas, names, rows - names);
            emit(P::GridTemplateRows, rows, std::uint32_t(t.size()) - rows);
            if (slash < end)
                emit(P::GridTemplateColumns, slash + 1, end - slash - 1);
            else
                emit(P::GridTemplateColumns, identToken(t, "none"), 1);
            return true;
        }
        emit(P::GridTemplateAreas, identToken(t, "none"), 1);
        emit(P::GridTemplateRows, begin, slash - begin);
        if (slash < end)
            emit(P::GridTemplateColumns, slash + 1, end - slash - 1);
        else
            emit(P::GridTemplateColumns, identToken(t, "none"), 1);
        return true;
    }
    case P::MarginInline:
        return pair(t, begin, count, P::MarginLeft, P::MarginRight, emit);
    case P::MarginBlock:
        return pair(t, begin, count, P::MarginTop, P::MarginBottom, emit);
    case P::PaddingInline:
        return pair(t, begin, count, P::PaddingLeft, P::PaddingRight, emit);
    case P::PaddingBlock:
        return pair(t, begin, count, P::PaddingTop, P::PaddingBottom, emit);
    case P::InsetInline:
        return pair(t, begin, count, P::Left, P::Right, emit);
    case P::InsetBlock:
        return pair(t, begin, count, P::Top, P::Bottom, emit);
    case P::WordWrap:
        emit(P::OverflowWrap, begin, count);
        return true;
    default:
        return false;
    }
}

}  // namespace webkit::css
