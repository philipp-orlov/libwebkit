// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/animations.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "css/properties.hpp"

namespace webkit {

using css::PropertyId;

namespace {

// ------------------------------------------------------------------------------------------- CSS lists ---

/// The items of a comma list (commas in parentheses do not split), without the spaces around them.
std::vector<std::string_view> splitList(const char* text, std::string_view initial)
{
    std::vector<std::string_view> out;
    std::string_view v = text ? std::string_view(text) : initial;
    std::size_t start = 0;
    int depth = 0;
    auto push = [&](std::size_t end) {
        std::string_view item = v.substr(start, end - start);
        while (!item.empty() && item.front() == ' ')
            item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ')
            item.remove_suffix(1);
        out.push_back(item);
    };
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '(')
            ++depth;
        else if (v[i] == ')')
            --depth;
        else if (v[i] == ',' && depth == 0) {
            push(i);
            start = i + 1;
        }
    }
    push(v.size());
    return out;
}

/// The value of a calc() of times and numbers, in ms: sums, products and parentheses.
struct TimeExpression
{
    const char* p;

    void space()
    {
        while (*p == ' ')
            ++p;
    }
    double primary()
    {
        space();
        if (*p == '(' || !std::strncmp(p, "calc(", 5)) {
            p = std::strchr(p, '(') + 1;
            const double v = sum();
            space();
            if (*p == ')')
                ++p;
            return v;
        }
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end == p) {
            if (*p)
                ++p;  // (not a value: go on)
            return 0;
        }
        p = end;
        if (!std::strncmp(p, "ms", 2))
            p += 2;
        else if (*p == 's')
            ++p, v *= 1000;
        return v;
    }
    double product()
    {
        double v = primary();
        for (space(); *p == '*' || *p == '/'; space()) {
            const char op = *p++;
            const double w = primary();
            v = op == '*' ? v * w : (w != 0 ? v / w : 0);
        }
        return v;
    }
    double sum()
    {
        double v = product();
        // (A sign has spaces around it; a number can start with one.)
        for (space(); (*p == '+' || *p == '-') && p[1] == ' '; space()) {
            const char op = *p++;
            const double w = product();
            v = op == '+' ? v + w : v - w;
        }
        return v;
    }
};

/// A time in ms ("0.3s", "300ms", "calc(2 * 150ms)").
double parseTime(std::string_view text)
{
    const std::string s(text);
    TimeExpression e{s.c_str()};
    return e.sum();
}

struct Timing
{
    enum Kind : std::uint8_t { Linear, Bezier, Steps };
    Kind kind = Bezier;
    double x1 = 0.25, y1 = 0.1, x2 = 0.25, y2 = 1;  // ease
    int steps = 1;
    bool jumpStart = false;

    double at(double t) const
    {
        if (t <= 0)
            return kind == Steps && jumpStart && t == 0 ? 1.0 / steps : 0;
        if (t >= 1)
            return 1;
        if (kind == Linear)
            return t;
        if (kind == Steps) {
            const double k = std::floor(t * steps) + (jumpStart ? 1 : 0);
            return std::min(1.0, k / steps);
        }
        // The curve parameter u of x(u) = t, by bisection; then y(u).
        auto curve = [](double u, double p1, double p2) {
            const double v = 1 - u;
            return 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u;
        };
        double lo = 0, hi = 1, u = t;
        for (int i = 0; i < 24; ++i) {
            const double x = curve(u, x1, x2);
            if (std::fabs(x - t) < 1e-5)
                break;
            (x < t ? lo : hi) = u;
            u = (lo + hi) / 2;
        }
        return curve(u, y1, y2);
    }
};

Timing parseTiming(std::string_view text)
{
    Timing t;
    auto numbers = [&](double* out, int max) {
        int n = 0;
        const std::size_t open = text.find('(');
        if (open == std::string_view::npos)
            return 0;
        const std::string args(text.substr(open + 1));
        const char* p = args.c_str();
        while (*p && n < max) {
            char* end = nullptr;
            const double v = std::strtod(p, &end);
            if (end == p) {
                ++p;
                continue;
            }
            out[n++] = v;
            p = end;
        }
        return n;
    };
    if (text == "linear" || text.substr(0, 7) == "linear(") {
        t.kind = Timing::Linear;
    } else if (text == "ease-in") {
        t.x1 = 0.42, t.y1 = 0, t.x2 = 1, t.y2 = 1;
    } else if (text == "ease-out") {
        t.x1 = 0, t.y1 = 0, t.x2 = 0.58, t.y2 = 1;
    } else if (text == "ease-in-out") {
        t.x1 = 0.42, t.y1 = 0, t.x2 = 0.58, t.y2 = 1;
    } else if (text == "step-start" || text == "step-end") {
        t.kind = Timing::Steps;
        t.jumpStart = text == "step-start";
    } else if (text.substr(0, 13) == "cubic-bezier(") {
        double v[4];
        if (numbers(v, 4) == 4)
            t.x1 = std::clamp(v[0], 0.0, 1.0), t.y1 = v[1], t.x2 = std::clamp(v[2], 0.0, 1.0), t.y2 = v[3];
    } else if (text.substr(0, 6) == "steps(") {
        double v[1];
        t.kind = Timing::Steps;
        if (numbers(v, 1) == 1 && v[0] >= 1)
            t.steps = int(v[0]);
        t.jumpStart = text.find("start") != std::string_view::npos && text.find("jump-none") == std::string_view::npos;
    }
    return t;
}

// ------------------------------------------------------------------------------------------- the values ---

bool same(float a, float b) { return a == b; }
bool same(Color a, Color b) { return a == b; }
bool same(const Length& a, const Length& b) { return a.kind == b.kind && a.px == b.px && a.percent == b.percent && a.expr == b.expr; }
bool same(const SvgPaint& a, const SvgPaint& b)
{
    return a.kind == b.kind && a.color == b.color && (a.url == b.url || (a.url && b.url && !std::strcmp(a.url, b.url)));
}
bool same(const Transform* a, const Transform* b)
{
    if (!a || !b)
        return a == b;
    if (a->a != b->a || a->b != b->b || a->c != b->c || a->d != b->d || a->e != b->e || a->f != b->f || a->ew != b->ew ||
        a->eh != b->eh || a->fw != b->fw || a->fh != b->fh || a->opCount != b->opCount)
        return false;
#if WEBKIT_WITH_TRANSFORMS_3D
    if (std::memcmp(&a->full, &b->full, sizeof a->full) || std::memcmp(a->widths, b->widths, sizeof a->widths) ||
        std::memcmp(a->heights, b->heights, sizeof a->heights))
        return false;
#endif
    if (a->opCount != Transform::kNoOps)
        for (int i = 0; i < a->opCount; ++i)
            if (a->ops[i].kind != b->ops[i].kind || std::memcmp(a->ops[i].v, b->ops[i].v, sizeof a->ops[i].v))
                return false;
    return true;
}
bool same(const Shadow* a, const Shadow* b)
{
    for (; a && b; a = a->next, b = b->next)
        if (a->x != b->x || a->y != b->y || a->blur != b->blur || a->spread != b->spread || a->color != b->color || a->inset != b->inset)
            return false;
    return a == b;
}
#if WEBKIT_WITH_FILTERS
bool same(const FilterStyle* a, const FilterStyle* b)
{
    if (!a || !b)
        return a == b;
    if (a->count != b->count)
        return false;
    for (int i = 0; i < a->count; ++i) {
        const FilterFunction &x = a->functions[i], &y = b->functions[i];
        if (x.type != y.type || x.value != y.value || x.x != y.x || x.y != y.y || x.color != y.color)
            return false;
    }
    return true;
}
#endif
bool plainTracks(const GridTrackList* l)
{
    if (!l || l->autoRepeatAt != 0xFFFF)
        return false;
    for (int i = 0; i < l->count; ++i)
        if (l->tracks[i].hasMin || (l->tracks[i].kind != GridTrack::Fixed && l->tracks[i].kind != GridTrack::Percent && l->tracks[i].kind != GridTrack::Fr))
            return false;
    return true;
}
bool same(const GridTrackList* a, const GridTrackList* b)
{
    if (!a || !b)
        return a == b;
    if (a->count != b->count || a->autoRepeatAt != b->autoRepeatAt || a->autoRepeatCount != b->autoRepeatCount)
        return false;
    for (int i = 0; i < a->count; ++i) {
        const GridTrack &x = a->tracks[i], &y = b->tracks[i];
        if (x.kind != y.kind || x.value != y.value || x.minKind != y.minKind || x.minValue != y.minValue || x.hasMin != y.hasMin ||
            x.length != y.length)
            return false;
    }
    return true;
}
template <class T>
bool same(const T& a, const T& b)
{
    return a == b;
}

float mix(float a, float b, float t, mem::Arena&) { return a + (b - a) * t; }
Color mix(Color a, Color b, float t, mem::Arena&)
{
    // With the alpha in the channels, so a transparent end adds no color.
    const float aa = a.a / 255.f, ba = b.a / 255.f, alpha = aa + (ba - aa) * t;
    if (alpha <= 0)
        return Color{0, 0, 0, 0};
    auto channel = [&](std::uint8_t x, std::uint8_t y) {
        const float v = (x * aa + (y * ba - x * aa) * t) / alpha;
        return std::uint8_t(std::clamp(std::lround(v), 0L, 255L));
    };
    return Color{channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), std::uint8_t(std::clamp(std::lround(alpha * 255), 0L, 255L))};
}
Length mix(const Length& a, const Length& b, float t, mem::Arena&)
{
    auto plain = [](const Length& l) { return l.kind == Length::Fixed || l.kind == Length::Percent || l.kind == Length::Calc; };
    if (!plain(a) || !plain(b))
        return t < 0.5f && !a.expr ? a : b;  // (an expression of an earlier pass is not kept)
    Length out;
    out.px = a.px + (b.px - a.px) * t;
    out.percent = a.percent + (b.percent - a.percent) * t;
    const bool percent = a.kind != Length::Fixed || b.kind != Length::Fixed;
    out.kind = !percent ? Length::Fixed : (a.kind == Length::Percent && b.kind == Length::Percent ? Length::Percent : Length::Calc);
    return out;
}
SvgPaint mix(const SvgPaint& a, const SvgPaint& b, float t, mem::Arena& arena)
{
    if (a.kind != SvgPaint::Solid || b.kind != SvgPaint::Solid)
        return t < 0.5f ? a : b;
    return SvgPaint{SvgPaint::Solid, mix(a.color, b.color, t, arena), nullptr};
}
Visibility mix(Visibility a, Visibility b, float t, mem::Arena&)
{
    // Visible while the change runs, when one end is visible.
    if (t <= 0)
        return a;
    if (t >= 1)
        return b;
    return a == Visibility::Visible || b == Visibility::Visible ? Visibility::Visible : (t < 0.5f ? a : b);
}
/// The same function without an effect.
TransformOp neutral(const TransformOp& of)
{
    TransformOp op;
    op.kind = of.kind;
    if (op.kind == TransformOp::Scale)
        op.v[0] = op.v[1] = op.v[2] = 1;
    else if (op.kind == TransformOp::Matrix)
        op.v[0] = op.v[3] = 1;
#if WEBKIT_WITH_TRANSFORMS_3D
    else if (op.kind == TransformOp::Rotate)
        std::copy(of.v + 1, of.v + 4, op.v + 1);  // (its axis)
    else if (op.kind == TransformOp::Matrix3D)
        op.v[0] = op.v[5] = op.v[10] = op.v[15] = 1;
#endif
    return op;
}
const Transform* mix(const Transform* a, const Transform* b, float t, mem::Arena& arena)
{
    if (!a && !b)
        return nullptr;
    if (t <= 0)
        return a;
    if (t >= 1)
        return b;
    static const Transform identity;
    // Function by function, when the lists agree (a missing list is the other one with neutral values).
    const Transform* shape = a ? a : b;
    bool lists = shape->opCount != Transform::kNoOps && (!a || !b || a->opCount == b->opCount);
    if (lists && a && b)
        for (int i = 0; i < a->opCount; ++i)
#if WEBKIT_WITH_TRANSFORMS_3D
            // (Two turns go function by function only about one axis.)
            lists = lists && a->ops[i].kind == b->ops[i].kind &&
                    (a->ops[i].kind != TransformOp::Rotate || std::memcmp(a->ops[i].v + 1, b->ops[i].v + 1, 3 * sizeof(float)) == 0);
#else
            lists = lists && a->ops[i].kind == b->ops[i].kind;
#endif
    Transform out;
    if (lists) {
        for (int i = 0; i < shape->opCount; ++i) {
            const TransformOp x = a ? a->ops[i] : neutral(shape->ops[i]), y = b ? b->ops[i] : neutral(shape->ops[i]);
            TransformOp op;
            op.kind = x.kind;
            for (int k = 0; k < TransformOp::kValues; ++k)
                op.v[k] = x.v[k] + (y.v[k] - x.v[k]) * t;
            out.append(op);
        }
    } else {
        const Transform &x = a ? *a : identity, &y = b ? *b : identity;
        float Transform::* parts[] = {&Transform::a, &Transform::b, &Transform::c, &Transform::d, &Transform::e,
                                       &Transform::f, &Transform::ew, &Transform::eh, &Transform::fw, &Transform::fh};
        for (auto p : parts)
            out.*p = x.*p + (y.*p - x.*p) * t;
#if WEBKIT_WITH_TRANSFORMS_3D
        for (int i = 0; i < 16; ++i)
            out.full.m[i] = x.full.m[i] + (y.full.m[i] - x.full.m[i]) * t;
        for (int i = 0; i < 4; ++i) {
            out.widths[i] = x.widths[i] + (y.widths[i] - x.widths[i]) * t;
            out.heights[i] = x.heights[i] + (y.heights[i] - x.heights[i]) * t;
        }
#endif
        out.opCount = Transform::kNoOps;
    }
    return arena.create<Transform>(out);
}
const Shadow* mix(const Shadow* a, const Shadow* b, float t, mem::Arena& arena)
{
    if (t <= 0)
        return a;
    if (t >= 1)
        return b;
    Shadow* first = nullptr;
    Shadow* last = nullptr;
    for (; a || b; a = a ? a->next : nullptr, b = b ? b->next : nullptr) {
        if (a && b && a->inset != b->inset)
            return t < 0.5f ? a : b;  // (lists that do not agree)
        Shadow zero;
        zero.inset = (a ? a : b)->inset;
        zero.color = Color{0, 0, 0, 0};
        const Shadow &x = a ? *a : zero, &y = b ? *b : zero;
        Shadow* s = arena.create<Shadow>();
        s->x = x.x + (y.x - x.x) * t, s->y = x.y + (y.y - x.y) * t;
        s->blur = x.blur + (y.blur - x.blur) * t, s->spread = x.spread + (y.spread - x.spread) * t;
        s->color = mix(x.color, y.color, t, arena);
        s->inset = zero.inset;
        if (last)
            last->next = s;
        else
            first = s;
        last = s;
    }
    return first;
}
#if WEBKIT_WITH_CLIP_PATH
const ClipShape* mix(const ClipShape* a, const ClipShape* b, float t, mem::Arena& arena)
{
    // (Two path() values change in one step.)
    if (t == 0 || t == 1 || !a || !b || a->type != b->type || a->area != b->area || a->evenOdd != b->evenOdd || a->count != b->count || !a->count)
        return t < 0.5f ? a : b;
    auto* lengths = static_cast<Length*>(arena.allocate(sizeof(Length) * std::size_t(a->count), alignof(Length)));
    for (int i = 0; i < a->count; ++i)
        lengths[i] = mix(a->lengths[i], b->lengths[i], t, arena);
    auto* out = arena.create<ClipShape>(*a);
    out->lengths = lengths;
    return out;
}
#endif
#if WEBKIT_WITH_FILTERS
const FilterStyle* mix(const FilterStyle* a, const FilterStyle* b, float t, mem::Arena& arena)
{
    if (t <= 0)
        return a;
    if (t >= 1)
        return b;
    const int na = a ? a->count : 0, nb = b ? b->count : 0, n = std::max(na, nb);
    for (int i = 0; i < std::min(na, nb); ++i)
        if (a->functions[i].type != b->functions[i].type)
            return t < 0.5f ? a : b;  // (lists that do not agree)
    auto* functions = static_cast<FilterFunction*>(arena.allocate(sizeof(FilterFunction) * std::size_t(n), alignof(FilterFunction)));
    for (int i = 0; i < n; ++i) {
        // (The shorter list goes on with functions that do nothing.)
        FilterFunction none;
        none.type = (i < na ? a : b)->functions[i].type;
        none.color = Color{0, 0, 0, 0};
        using F = FilterFunction;
        none.value = none.type == F::Brightness || none.type == F::Contrast || none.type == F::Saturate || none.type == F::Opacity ? 1.f : 0.f;
        const FilterFunction &x = i < na ? a->functions[i] : none, &y = i < nb ? b->functions[i] : none;
        FilterFunction f = none;
        f.value = x.value + (y.value - x.value) * t;
        f.x = x.x + (y.x - x.x) * t, f.y = x.y + (y.y - x.y) * t;
        f.color = mix(x.color, y.color, t, arena);
        functions[i] = f;
    }
    auto* out = arena.create<FilterStyle>();
    out->functions = functions;
    out->count = n;
    return out;
}
#endif
const GridTrackList* mix(const GridTrackList* a, const GridTrackList* b, float t, mem::Arena& arena)
{
    bool ok = plainTracks(a) && plainTracks(b) && a->count == b->count;
    for (int i = 0; ok && i < a->count; ++i)
        ok = a->tracks[i].kind == b->tracks[i].kind;
    if (!ok)
        return t < 0.5f && (!a || plainTracks(a)) ? a : b;
    const std::size_t bytes = sizeof(GridTrackList) + (a->count > 1 ? (a->count - 1) * sizeof(GridTrack) : 0);
    auto* out = static_cast<GridTrackList*>(arena.allocate(bytes, alignof(GridTrackList)));
    std::memcpy(static_cast<void*>(out), a, bytes);
    for (int i = 0; i < a->count; ++i)
        out->tracks[i].value = a->tracks[i].value + (b->tracks[i].value - a->tracks[i].value) * t;
    return out;
}
template <class T>
T mix(const T& a, const T& b, float t, mem::Arena&)
{
    return t < 0.5f ? a : b;
}

/// The properties that change over time.
const PropertyId kAnimatable[] = {
    PropertyId::Opacity, PropertyId::Color, PropertyId::BackgroundColor, PropertyId::BorderTopColor, PropertyId::BorderRightColor,
    PropertyId::BorderBottomColor, PropertyId::BorderLeftColor, PropertyId::OutlineColor, PropertyId::OutlineWidth,
    PropertyId::OutlineOffset, PropertyId::Top, PropertyId::Right, PropertyId::Bottom, PropertyId::Left, PropertyId::Width,
    PropertyId::Height, PropertyId::MinWidth, PropertyId::MinHeight, PropertyId::MaxWidth, PropertyId::MaxHeight,
    PropertyId::MarginTop, PropertyId::MarginRight, PropertyId::MarginBottom, PropertyId::MarginLeft, PropertyId::PaddingTop,
    PropertyId::PaddingRight, PropertyId::PaddingBottom, PropertyId::PaddingLeft, PropertyId::BorderTopWidth,
    PropertyId::BorderRightWidth, PropertyId::BorderBottomWidth, PropertyId::BorderLeftWidth, PropertyId::BorderTopLeftRadius,
    PropertyId::BorderTopRightRadius, PropertyId::BorderBottomRightRadius, PropertyId::BorderBottomLeftRadius,
    PropertyId::Visibility, PropertyId::ZIndex, PropertyId::Transform, PropertyId::Translate, PropertyId::Rotate, PropertyId::Scale,
    PropertyId::TransformOrigin,
#if WEBKIT_WITH_TRANSFORMS_3D
    PropertyId::PerspectiveOrigin,
#endif
    PropertyId::BoxShadow, PropertyId::LetterSpacing, PropertyId::WordSpacing, PropertyId::TextIndent,
    PropertyId::FlexGrow, PropertyId::FlexShrink, PropertyId::FlexBasis, PropertyId::RowGap, PropertyId::ColumnGap,
    PropertyId::GridTemplateRows, PropertyId::GridTemplateColumns, PropertyId::BackgroundPositionX, PropertyId::BackgroundPositionY,
    PropertyId::TextDecorationColor, PropertyId::StrokeDashoffset, PropertyId::StrokeDasharray, PropertyId::StrokeWidth,
    PropertyId::FillOpacity, PropertyId::StrokeOpacity, PropertyId::Fill, PropertyId::Stroke,
#if WEBKIT_WITH_CLIP_PATH
    PropertyId::ClipPath,
#endif
#if WEBKIT_WITH_FILTERS
    PropertyId::Filter,
#if !defined(__APPLE__)
    PropertyId::BackdropFilter,
#endif
#endif
};

bool isSvgProperty(PropertyId id)
{
    return id == PropertyId::StrokeDashoffset || id == PropertyId::StrokeDasharray || id == PropertyId::StrokeWidth ||
           id == PropertyId::FillOpacity || id == PropertyId::StrokeOpacity || id == PropertyId::Fill || id == PropertyId::Stroke;
}

/// Calls f with an accessor of each value of the property in a style.
template <class F>
void fields(PropertyId id, F&& f)
{
    using P = PropertyId;
#define FIELD(expr) f([](auto& s) -> auto& { return s.expr; })
#define SVG(expr) f([](auto& s) -> auto& { return const_cast<SvgStyle*>(s.svg)->expr; })
    switch (id) {
    case P::Opacity: FIELD(opacity); break;
#if WEBKIT_WITH_CLIP_PATH
    case P::ClipPath: FIELD(clipPath); break;
#endif
#if WEBKIT_WITH_FILTERS
    case P::Filter: FIELD(filter); break;
#if !defined(__APPLE__)
    case P::BackdropFilter: FIELD(backdropFilter); break;
#endif
#endif
    case P::Color: FIELD(color); break;
    case P::BackgroundColor: FIELD(backgroundColor); break;
    case P::BorderTopColor: FIELD(borderColor[0]); break;
    case P::BorderRightColor: FIELD(borderColor[1]); break;
    case P::BorderBottomColor: FIELD(borderColor[2]); break;
    case P::BorderLeftColor: FIELD(borderColor[3]); break;
    case P::OutlineColor: FIELD(outlineColor); break;
    case P::OutlineWidth: FIELD(outlineWidth); break;
    case P::OutlineOffset: FIELD(outlineOffset); break;
    case P::Top: FIELD(top); break;
    case P::Right: FIELD(right); break;
    case P::Bottom: FIELD(bottom); break;
    case P::Left: FIELD(left); break;
    case P::Width: FIELD(width); break;
    case P::Height: FIELD(height); break;
    case P::MinWidth: FIELD(minWidth); break;
    case P::MinHeight: FIELD(minHeight); break;
    case P::MaxWidth: FIELD(maxWidth); break;
    case P::MaxHeight: FIELD(maxHeight); break;
    case P::MarginTop: FIELD(margin[0]); break;
    case P::MarginRight: FIELD(margin[1]); break;
    case P::MarginBottom: FIELD(margin[2]); break;
    case P::MarginLeft: FIELD(margin[3]); break;
    case P::PaddingTop: FIELD(padding[0]); break;
    case P::PaddingRight: FIELD(padding[1]); break;
    case P::PaddingBottom: FIELD(padding[2]); break;
    case P::PaddingLeft: FIELD(padding[3]); break;
    case P::BorderTopWidth: FIELD(borderWidth[0]); break;
    case P::BorderRightWidth: FIELD(borderWidth[1]); break;
    case P::BorderBottomWidth: FIELD(borderWidth[2]); break;
    case P::BorderLeftWidth: FIELD(borderWidth[3]); break;
    case P::BorderTopLeftRadius: FIELD(radius[0]); break;
    case P::BorderTopRightRadius: FIELD(radius[1]); break;
    case P::BorderBottomRightRadius: FIELD(radius[2]); break;
    case P::BorderBottomLeftRadius: FIELD(radius[3]); break;
    case P::Visibility: FIELD(visibility); break;
    case P::ZIndex: FIELD(zIndexAuto); FIELD(zIndex); break;
    case P::Transform: FIELD(transform); break;
    case P::Translate: FIELD(translate); break;
    case P::Rotate: FIELD(rotate); break;
    case P::Scale: FIELD(scale); break;
#if WEBKIT_WITH_TRANSFORMS_3D
    case P::TransformOrigin: FIELD(transformOriginX); FIELD(transformOriginY); FIELD(transformOriginZ); break;
    case P::PerspectiveOrigin: FIELD(perspectiveOriginX); FIELD(perspectiveOriginY); break;
#else
    case P::TransformOrigin: FIELD(transformOriginX); FIELD(transformOriginY); break;
#endif
    case P::BoxShadow: FIELD(boxShadow); break;
    case P::LetterSpacing: FIELD(letterSpacing); break;
    case P::WordSpacing: FIELD(wordSpacing); break;
    case P::TextIndent: FIELD(textIndent); break;
    case P::FlexGrow: FIELD(flexGrow); break;
    case P::FlexShrink: FIELD(flexShrink); break;
    case P::FlexBasis: FIELD(flexBasis); break;
    case P::RowGap: FIELD(rowGap); break;
    case P::ColumnGap: FIELD(columnGap); break;
    case P::GridTemplateRows: FIELD(gridRows); break;
    case P::GridTemplateColumns: FIELD(gridColumns); break;
    case P::BackgroundPositionX: FIELD(backgroundPositionX); break;
    case P::BackgroundPositionY: FIELD(backgroundPositionY); break;
    case P::TextDecorationColor: FIELD(textDecorationColor); break;
    case P::StrokeDashoffset: SVG(dashOffset); break;
    case P::StrokeDasharray:
        SVG(dashCount);
        SVG(dashes[0]); SVG(dashes[1]); SVG(dashes[2]); SVG(dashes[3]); SVG(dashes[4]); SVG(dashes[5]);
        break;
    case P::StrokeWidth: SVG(strokeWidthPercent); SVG(strokeWidth); break;
    case P::FillOpacity: SVG(fillOpacity); break;
    case P::StrokeOpacity: SVG(strokeOpacity); break;
    case P::Fill: SVG(fill); break;
    case P::Stroke: SVG(stroke); break;
    default: break;
    }
#undef FIELD
#undef SVG
}

bool sameProperty(PropertyId id, const ComputedStyle& a, const ComputedStyle& b)
{
    bool equal = true;
    fields(id, [&](auto access) { equal = equal && same(access(a), access(b)); });
    return equal;
}

/// Set the property of \`out\` to the value between that of \`a\` (t = 0) and that of \`b\` (t = 1).
void mixProperty(PropertyId id, ComputedStyle& out, const ComputedStyle& a, const ComputedStyle& b, float t, mem::Arena& arena)
{
    if (isSvgProperty(id))
        out.svg = arena.create<SvgStyle>(*out.svg);  // (the style shares it with others)
    fields(id, [&](auto access) { access(out) = mix(access(a), access(b), t, arena); });
#if WEBKIT_WITH_CLIP_PATH
    out.hasFilterOrClip = out.hasFilterOrClip || out.clipPath;
#endif
#if WEBKIT_WITH_FILTERS
    out.hasFilterOrClip = out.hasFilterOrClip || out.filter || out.backdropFilter;
#endif
}

/// The values of a style, with what its pointers give, kept after the arena of the style.
struct Snapshot
{
    ComputedStyle s;
    std::vector<Transform> transforms;
    SvgStyle svg;
    std::vector<Shadow> shadows;
    std::vector<char> tracks[2];

    std::string urls[2];
#if WEBKIT_WITH_CLIP_PATH
    std::vector<Length> clipLengths;
    std::string clipText;
    ClipShape clip;
#endif
#if WEBKIT_WITH_FILTERS
    std::vector<FilterFunction> functions[2];
    FilterStyle filters[2];
#endif

    explicit Snapshot(const ComputedStyle& style) : s(style), svg(*style.svg)
    {
        s.svg = &svg;
        int u = 0;
        for (SvgPaint* paint : {&svg.fill, &svg.stroke}) {
            if (paint->url) {
                urls[u] = paint->url;
                paint->url = urls[u].c_str();
            }
            ++u;
        }
        svg.stopColor.url = nullptr;
        s.font = nullptr;
        transforms.reserve(4);
        for (const Transform* ComputedStyle::* part : {&ComputedStyle::transform, &ComputedStyle::translate, &ComputedStyle::rotate, &ComputedStyle::scale})
            if (s.*part) {
                transforms.push_back(*(s.*part));
                s.*part = &transforms.back();
            }
        std::size_t count = 0;
        for (const Shadow* x = style.boxShadow; x; x = x->next)
            ++count;
        shadows.reserve(count);
        for (const Shadow* x = style.boxShadow; x; x = x->next)
            shadows.push_back(*x);
        for (std::size_t i = 0; i < count; ++i)
            shadows[i].next = i + 1 < count ? &shadows[i + 1] : nullptr;
        s.boxShadow = count ? shadows.data() : nullptr;
#if WEBKIT_WITH_CLIP_PATH
        if (s.clipPath) {
            clip = *s.clipPath;
            clipLengths.assign(clip.lengths, clip.lengths + clip.count);
            clip.lengths = clipLengths.data();
            if (clip.text) {
                clipText = clip.text;
                clip.text = clipText.c_str();
            }
            s.clipPath = &clip;
        }
#endif
#if WEBKIT_WITH_FILTERS
        int f = 0;
        for (const FilterStyle* ComputedStyle::* part : {&ComputedStyle::filter, &ComputedStyle::backdropFilter}) {
            if (const FilterStyle* l = s.*part) {
                functions[f].assign(l->functions, l->functions + l->count);
                filters[f].functions = functions[f].data();
                filters[f].count = l->count;
                s.*part = &filters[f];
            }
            ++f;
        }
#endif
        int k = 0;
        for (const GridTrackList* ComputedStyle::* part : {&ComputedStyle::gridRows, &ComputedStyle::gridColumns}) {
            if (const GridTrackList* l = s.*part) {
                const std::size_t bytes = sizeof(GridTrackList) + (l->count > 1 ? (l->count - 1) * sizeof(GridTrack) : 0);
                // (aligned storage: a vector of char from the allocator is aligned for any type)
                tracks[k].resize(bytes);
                std::memcpy(tracks[k].data(), l, bytes);
                auto* copy = reinterpret_cast<GridTrackList*>(tracks[k].data());
                copy->names = nullptr;
                copy->nameCount = 0;
                s.*part = copy;
            }
            ++k;
        }
    }
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;
};

/// Does an item of transition-property name the property?
bool covers(std::string_view item, PropertyId id)
{
    const std::string_view name = css::propertyName(id);
    if (item == "all" || item == name)
        return true;
    if (name.size() > item.size() && name.substr(0, item.size()) == item && name[item.size()] == '-')
        return true;  // margin: margin-top; border: border-top-color; background: background-color
    if (item == "inset")
        return id == PropertyId::Top || id == PropertyId::Right || id == PropertyId::Bottom || id == PropertyId::Left;
    if (item == "gap")
        return id == PropertyId::RowGap || id == PropertyId::ColumnGap;
    if (item.substr(0, 7) == "border-" && name.substr(0, 7) == "border-") {
        const std::string_view tail = item.substr(6);  // "-color", "-width", "-radius"
        return name.size() > tail.size() && name.substr(name.size() - tail.size()) == tail;
    }
    return false;
}

struct Running
{
    std::string name;
    double start = 0, duration = 0, delay = 0;
    double iterations = 1;  ///< HUGE_VAL: infinite
    std::uint8_t direction = 0;  ///< normal, reverse, alternate, alternate-reverse
    bool forwards = false, backwards = false;
    Timing timing;
    bool paused = false;
    double pausedAt = 0;
    bool started = false, ended = false, listed = false;
    double iteration = 0;
};

struct Transition
{
    PropertyId property;
    double start = 0, duration = 0, delay = 0;
    Timing timing;
    std::shared_ptr<Snapshot> from, to;
    bool started = false;
};

}  // namespace

struct Animations::State
{
    Ref<Element> element;
    std::vector<Running> animations;
    std::vector<Transition> transitions;
    std::shared_ptr<Snapshot> last;   ///< the style of the last pass without the effects, when it names transitions
    std::shared_ptr<Snapshot> shown;  ///< the style of the last pass with the effects
};

Animations::Animations() = default;
Animations::~Animations() = default;

void Animations::clear()
{
    states_.clear();
    pending_.clear();
    active_ = false;
}

void Animations::animate(Element& element, ComputedStyle& style, mem::Arena& arena, const KeyframeSource& keyframes)
{
    auto found = states_.find(&element);
    State* st = found == states_.end() ? nullptr : found->second.get();
    const bool hasAnimations = style.animationName && std::string_view(style.animationName) != "none";
    bool hasTransitions = false;
    std::vector<std::string_view> properties, durations, delays, timings;
    if (style.transitionDuration || style.transitionDelay) {
        properties = splitList(style.transitionProperty, "all");
        durations = splitList(style.transitionDuration, "0s");
        delays = splitList(style.transitionDelay, "0s");
        timings = splitList(style.transitionTiming, "ease");
        for (std::size_t i = 0; i < properties.size() && !hasTransitions; ++i)
            hasTransitions = properties[i] != "none" && parseTime(durations[i % durations.size()]) + parseTime(delays[i % delays.size()]) > 0;
    }
    if (style.display == Display::None || (!hasAnimations && !hasTransitions && !st)) {
        if (st)
            states_.erase(found);
        return;
    }
    if (!st) {
        st = (states_[&element] = std::make_unique<State>()).get();
        st->element = &element;
    }

    // Transitions: a property whose value differs from that of the last pass starts one, from the value shown.
    std::shared_ptr<Snapshot> target;
    if (hasTransitions || !st->transitions.empty())
        target = std::make_shared<Snapshot>(style);
    if (target && (st->last || !st->transitions.empty())) {
        for (PropertyId id : kAnimatable) {
            double duration = 0, delay = 0;
            std::string_view timing = "ease";
            bool listed = false;
            for (std::size_t i = 0; hasTransitions && i < properties.size(); ++i)
                if (covers(properties[i], id)) {
                    listed = true;
                    duration = std::max(0.0, parseTime(durations[i % durations.size()]));
                    delay = parseTime(delays[i % delays.size()]);
                    timing = timings[i % timings.size()];
                }
            listed = listed && duration + delay > 0;
            auto running = std::find_if(st->transitions.begin(), st->transitions.end(), [&](const Transition& t) { return t.property == id; });
            const Snapshot* before = nullptr;
            if (running != st->transitions.end()) {
                if (sameProperty(id, running->to->s, target->s))
                    continue;
                pending_.push_back({st->element, "transitioncancel", true, std::string(css::propertyName(id)), 0});
                st->transitions.erase(running);
                before = st->shown ? st->shown.get() : nullptr;
            } else if (st->last && !sameProperty(id, st->last->s, target->s)) {
                before = st->shown ? st->shown.get() : st->last.get();
            }
            if (!before || !listed || sameProperty(id, before->s, target->s))
                continue;
            Transition t;
            t.property = id;
            t.start = now_;
            t.duration = duration;
            t.delay = delay;
            t.timing = parseTiming(timing);
            t.from = st->shown && before == st->shown.get() ? st->shown : st->last;
            t.to = target;
            st->transitions.push_back(std::move(t));
            pending_.push_back({st->element, "transitionrun", true, std::string(css::propertyName(id)), 0});
            active_ = true;
        }
    }
    st->last = hasTransitions ? target : nullptr;
    for (const Transition& t : st->transitions) {
        const double x = t.duration > 0 ? (now_ - t.start - t.delay) / t.duration : (now_ - t.start >= t.delay ? 1 : 0);
        mixProperty(t.property, style, t.from->s, t.to->s, float(t.timing.at(std::clamp(x, 0.0, 1.0))), arena);
    }

    // Animations: the names of the list that are new start; those that left the list stop.
    for (Running& r : st->animations)
        r.listed = false;
    if (hasAnimations) {
        const auto list = splitList(style.animationName, "none");
        const auto fills = splitList(style.animationFillMode, "none");
        const auto counts = splitList(style.animationIterationCount, "1");
        const auto times = splitList(style.animationDuration, "0s");
        const auto waits = splitList(style.animationDelay, "0s");
        const auto curves = splitList(style.animationTiming, "ease");
        const auto directions = splitList(style.animationDirection, "normal");
        const auto states = splitList(style.animationPlayState, "running");
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i] == "none")
                continue;
            auto r = std::find_if(st->animations.begin(), st->animations.end(), [&](const Running& x) { return !x.listed && x.name == list[i]; });
            if (r == st->animations.end()) {
                Keyframes probe;
                if (!keyframes(list[i], probe))
                    continue;
                Running created;
                created.name = std::string(list[i]);
                created.start = now_;
                st->animations.push_back(std::move(created));
                r = st->animations.end() - 1;
                active_ = true;
            }
            r->listed = true;
            const std::string_view fill = fills[i % fills.size()], count = counts[i % counts.size()], dir = directions[i % directions.size()];
            r->duration = std::max(0.0, parseTime(times[i % times.size()]));
            r->delay = parseTime(waits[i % waits.size()]);
            r->iterations = count == "infinite" ? HUGE_VAL : std::strtod(std::string(count).c_str(), nullptr);
            r->direction = dir == "reverse" ? 1 : dir == "alternate" ? 2 : dir == "alternate-reverse" ? 3 : 0;
            r->forwards = fill == "forwards" || fill == "both";
            r->backwards = fill == "backwards" || fill == "both";
            r->timing = parseTiming(curves[i % curves.size()]);
            const bool paused = states[i % states.size()] == "paused";
            if (paused && !r->paused)
                r->pausedAt = now_;
            else if (!paused && r->paused) {
                r->start += now_ - r->pausedAt;
                active_ = true;
            }
            r->paused = paused;
        }
    }
    st->animations.erase(std::remove_if(st->animations.begin(), st->animations.end(), [](const Running& r) { return !r.listed; }),
                         st->animations.end());

    if (!st->animations.empty()) {
        const ComputedStyle base = style;
        for (const Running& r : st->animations) {
            const double local = (r.paused ? r.pausedAt : now_) - r.start - r.delay;
            const double total = r.duration * r.iterations;
            double iteration = 0, progress = 0;
            if (local < 0) {
                if (!r.backwards)
                    continue;
            } else if (r.duration <= 0 || local >= total) {
                if (!r.forwards)
                    continue;
                // The end of the last iteration.
                iteration = std::isinf(r.iterations) ? 0 : std::max(0.0, std::ceil(r.iterations) - 1);
                progress = std::isinf(r.iterations) ? 1 : r.iterations - iteration;
                if (r.iterations == 0)
                    progress = 0;
            } else {
                iteration = std::floor(local / r.duration);
                progress = local / r.duration - iteration;
            }
            const bool odd = std::fmod(iteration, 2) == 1;
            if (r.direction == 1 || (r.direction == 2 && odd) || (r.direction == 3 && !odd))
                progress = 1 - progress;
            Keyframes frames;
            if (!keyframes(r.name, frames))
                continue;
            // The keyframes around the progress; the style without the animation stands for a missing first or last one.
            std::vector<std::pair<float, int>> stops;
            if (frames.offsets.empty() || frames.offsets.front() > 0)
                stops.push_back({0.f, -1});
            for (std::size_t i = 0; i < frames.offsets.size(); ++i)
                stops.push_back({frames.offsets[i], int(i)});
            if (stops.back().first < 1)
                stops.push_back({1.f, -1});
            std::size_t at = 0;
            while (at + 2 < stops.size() && progress >= stops[at + 1].first)
                ++at;
            const float span = stops[at + 1].first - stops[at].first;
            const double x = span > 0 ? (progress - stops[at].first) / span : 1;
            const float t = float(r.timing.at(std::clamp(x, 0.0, 1.0)));
            const ComputedStyle* a = stops[at].second < 0 ? &base : frames.style(std::size_t(stops[at].second));
            const ComputedStyle* b = stops[at + 1].second < 0 ? &base : frames.style(std::size_t(stops[at + 1].second));
            for (PropertyId id : kAnimatable)
                if (!sameProperty(id, *a, base) || !sameProperty(id, *b, base))
                    mixProperty(id, style, *a, *b, t, arena);
        }
    }

    if (!st->transitions.empty() || !st->animations.empty())
        st->shown = std::make_shared<Snapshot>(style);
    else
        st->shown = st->last;
    if (st->animations.empty() && st->transitions.empty() && !st->last)
        states_.erase(&element);
}

void Animations::tick(double now, std::vector<Ref<Element>>& restyle, std::vector<Event>& events)
{
    now_ = now;
    active_ = false;
    events = std::move(pending_);
    pending_.clear();
    for (auto it = states_.begin(); it != states_.end();) {
        State& st = *it->second;
        if (!st.element->isConnected()) {
            it = states_.erase(it);
            continue;
        }
        bool dirty = false;
        for (auto t = st.transitions.begin(); t != st.transitions.end();) {
            const std::string name(css::propertyName(t->property));
            if (!t->started && now >= t->start + t->delay) {
                t->started = true;
                events.push_back({st.element, "transitionstart", true, name, 0});
            }
            dirty = true;
            if (now >= t->start + t->delay + t->duration) {
                events.push_back({st.element, "transitionend", true, name, t->duration / 1000});
                t = st.transitions.erase(t);
            } else {
                active_ = true;
                ++t;
            }
        }
        for (Running& r : st.animations) {
            if (r.paused || r.ended)
                continue;
            const double local = now - r.start - r.delay;
            if (local < 0) {
                active_ = true;  // (waits for its delay)
                continue;
            }
            if (!r.started) {
                r.started = true;
                events.push_back({st.element, "animationstart", false, r.name, 0});
            }
            dirty = true;
            const double total = r.duration * r.iterations;
            if (r.duration <= 0 || local >= total) {
                r.ended = true;
                events.push_back({st.element, "animationend", false, r.name, std::isinf(total) ? 0 : total / 1000});
                continue;
            }
            const double iteration = std::floor(local / r.duration);
            if (iteration != r.iteration) {
                r.iteration = iteration;
                events.push_back({st.element, "animationiteration", false, r.name, iteration * r.duration / 1000});
            }
            active_ = true;
        }
        if (dirty)
            restyle.push_back(st.element);
        ++it;
    }
}

}  // namespace webkit
