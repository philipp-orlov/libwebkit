// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "svg/svg.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <vector>

#include "base/string.hpp"
#include "base/url.hpp"
#include "css/parser.hpp"
#include "css/tokenizer.hpp"
#include "css/values.hpp"
#include "dom/document.hpp"
#include "html/parser.hpp"
#include "style/resolver.hpp"

namespace webkit::svg {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kMaxDepth = 64;
constexpr int kMaxUses = 2000;  // <use> copies in one paint: a guard against references that grow without end

// -------------------------------------------------------------------------------------------- attributes ---

std::string_view attr(const Element& e, std::string_view name)
{
    for (const Attribute& a : e.attributes())
        if (a.name.view() == name)
            return a.value.view();
    return std::string_view();
}

bool isSvg(const Element& e, std::string_view tag) { return e.ns() == Namespace::Svg && e.localName().view() == tag; }

/// A number scanner for path data, points and lists: commas and spaces separate.
struct Scanner
{
    const char* p;
    const char* end;

    explicit Scanner(std::string_view s) : p(s.data()), end(s.data() + s.size()) {}

    void skip()
    {
        while (p < end && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f'))
            ++p;
    }
    bool atEnd()
    {
        skip();
        return p >= end;
    }
    bool number(float& out)
    {
        skip();
        const char* q = p;
        bool negative = false;
        if (q < end && (*q == '+' || *q == '-'))
            negative = *q++ == '-';
        double mantissa = 0;
        int digits = 0, scale = 0;
        while (q < end && *q >= '0' && *q <= '9') {
            mantissa = mantissa * 10 + (*q++ - '0');
            ++digits;
        }
        if (q < end && *q == '.') {
            ++q;
            while (q < end && *q >= '0' && *q <= '9') {
                mantissa = mantissa * 10 + (*q++ - '0');
                ++digits;
                --scale;
            }
        }
        if (digits == 0)
            return false;
        if (q < end && (*q == 'e' || *q == 'E') && q + 1 < end &&
            ((q[1] >= '0' && q[1] <= '9') || ((q[1] == '-' || q[1] == '+') && q + 2 < end && q[2] >= '0' && q[2] <= '9'))) {
            ++q;
            bool en = false;
            if (*q == '+' || *q == '-')
                en = *q++ == '-';
            int e = 0;
            while (q < end && *q >= '0' && *q <= '9')
                e = std::min(e * 10 + (*q++ - '0'), 400);
            scale += en ? -e : e;
        }
        const double v = mantissa * std::pow(10.0, scale);
        out = float(negative ? -v : v);
        p = q;
        return std::isfinite(out);
    }
    bool flag(bool& out)
    {
        skip();
        if (p < end && (*p == '0' || *p == '1')) {
            out = *p++ == '1';
            return true;
        }
        return false;
    }
};

/// A length attribute in user units: a number, px, or a percentage of `reference`.
float length(std::string_view text, float reference, float fallback)
{
    text = trimSpace(text);
    Scanner s(text);
    float v;
    if (!s.number(v))
        return fallback;
    std::string_view unit(s.p, std::size_t(s.end - s.p));
    if (unit == "%")
        return v * reference / 100;
    if (unit == "em")
        return v * 16;
    if (unit == "pt")
        return v * 4 / 3;
    return v;
}

// ---------------------------------------------------------------------------------------------- geometry ---

/// An affine matrix: x' = a x + c y + e, y' = b x + d y + f.
struct Matrix
{
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    /// This matrix after `m` (m applies first).
    Matrix operator*(const Matrix& m) const
    {
        return Matrix{a * m.a + c * m.b, b * m.a + d * m.b, a * m.c + c * m.d, b * m.c + d * m.d,
                      a * m.e + c * m.f + e, b * m.e + d * m.f + f};
    }
    float scale() const { return std::sqrt(std::abs(a * d - b * c)); }
};

Matrix translate(float x, float y) { return Matrix{1, 0, 0, 1, x, y}; }
Matrix scaling(float x, float y) { return Matrix{x, 0, 0, y, 0, 0}; }

/// The transform attribute: matrix, translate, scale, rotate, skewX, skewY, in order.
Matrix parseTransform(std::string_view text)
{
    Matrix m;
    std::size_t k = 0;
    while (k < text.size()) {
        while (k < text.size() && (text[k] == ' ' || text[k] == ',' || text[k] == '\n' || text[k] == '\t'))
            ++k;
        const std::size_t open = text.find('(', k), close = text.find(')', k);
        if (open == std::string_view::npos || close == std::string_view::npos || close < open)
            break;
        const std::string_view name = trimSpace(text.substr(k, open - k));
        Scanner s(text.substr(open + 1, close - open - 1));
        float v[6];
        int n = 0;
        while (n < 6 && s.number(v[n]))
            ++n;
        Matrix t;
        if (name == "matrix" && n == 6)
            t = Matrix{v[0], v[1], v[2], v[3], v[4], v[5]};
        else if (name == "translate" && n >= 1)
            t = translate(v[0], n > 1 ? v[1] : 0);
        else if (name == "scale" && n >= 1)
            t = scaling(v[0], n > 1 ? v[1] : v[0]);
        else if (name == "rotate" && n >= 1) {
            const float r = v[0] * kPi / 180, cs = std::cos(r), sn = std::sin(r);
            t = Matrix{cs, sn, -sn, cs, 0, 0};
            if (n >= 3)
                t = translate(v[1], v[2]) * t * translate(-v[1], -v[2]);
        } else if (name == "skewX" && n >= 1)
            t = Matrix{1, 0, std::tan(v[0] * kPi / 180), 1, 0, 0};
        else if (name == "skewY" && n >= 1)
            t = Matrix{1, std::tan(v[0] * kPi / 180), 0, 1, 0, 0};
        else
            return Matrix();  // an error makes the whole attribute invalid
        m = m * t;
        k = close + 1;
    }
    return m;
}

/// viewBox: min-x, min-y, width, height. False when absent or invalid.
bool viewBox(const Element& e, float out[4])
{
    Scanner s(attr(e, "viewBox"));
    for (int i = 0; i < 4; ++i)
        if (!s.number(out[i]))
            return false;
    return out[2] > 0 && out[3] > 0;
}

/// The matrix that fits the viewBox `vb` into the viewport x, y, w, h (preserveAspectRatio).
Matrix fitViewBox(const float vb[4], std::string_view aspect, float x, float y, float w, float h)
{
    float sx = w / vb[2], sy = h / vb[3];
    aspect = trimSpace(aspect);
    if (aspect.substr(0, 5) == "defer")
        aspect = trimSpace(aspect.substr(5));
    if (aspect.substr(0, 4) == "none")
        return translate(x, y) * scaling(sx, sy) * translate(-vb[0], -vb[1]);
    const bool slice = aspect.find("slice") != std::string_view::npos;
    const float s = slice ? std::max(sx, sy) : std::min(sx, sy);
    std::string_view align = aspect.empty() ? std::string_view("xMidYMid") : aspect.substr(0, 8);
    float ax = 0.5f, ay = 0.5f;
    if (align.size() == 8) {
        ax = align.substr(0, 4) == "xMin" ? 0 : align.substr(0, 4) == "xMax" ? 1 : 0.5f;
        ay = align.substr(4, 4) == "YMin" ? 0 : align.substr(4, 4) == "YMax" ? 1 : 0.5f;
    }
    const float tx = x + (w - vb[2] * s) * ax, ty = y + (h - vb[3] * s) * ay;
    return translate(tx, ty) * scaling(s, s) * translate(-vb[0], -vb[1]);
}

// ------------------------------------------------------------------------------------------------- paths ---

/// Builds one DisplayPath: the points go through the matrix into CSS px.
class PathBuilder
{
public:
    PathBuilder(DisplayList& out, const Matrix& m) : out_(out), m_(m)
    {
        path_.verbBegin = std::uint32_t(out.pathVerbs.size());
        path_.pointBegin = std::uint32_t(out.pathPoints.size());
    }

    void move(float x, float y)
    {
        verb(DisplayPath::Move);
        point(x, y);
        cx_ = sx_ = x;
        cy_ = sy_ = y;
    }
    void line(float x, float y)
    {
        if (!started())
            move(cx_, cy_);
        verb(DisplayPath::Line);
        point(x, y);
        cx_ = x;
        cy_ = y;
    }
    void cubic(float x1, float y1, float x2, float y2, float x, float y)
    {
        if (!started())
            move(cx_, cy_);
        verb(DisplayPath::Cubic);
        point(x1, y1);
        point(x2, y2);
        point(x, y);
        cx_ = x;
        cy_ = y;
    }
    void quad(float x1, float y1, float x, float y)
    {
        cubic(cx_ + 2.f / 3 * (x1 - cx_), cy_ + 2.f / 3 * (y1 - cy_), x + 2.f / 3 * (x1 - x), y + 2.f / 3 * (y1 - y), x, y);
    }
    void close()
    {
        if (!started())
            return;
        verb(DisplayPath::Close);
        cx_ = sx_;
        cy_ = sy_;
    }
    /// An elliptical arc from the current point (the SVG endpoint form), as cubic curves.
    void arc(float rx, float ry, float rotation, bool large, bool sweep, float x, float y)
    {
        const float x0 = cx_, y0 = cy_;
        if (x0 == x && y0 == y)
            return;
        rx = std::abs(rx);
        ry = std::abs(ry);
        if (rx == 0 || ry == 0) {
            line(x, y);
            return;
        }
        const float phi = rotation * kPi / 180, cs = std::cos(phi), sn = std::sin(phi);
        const float dx = (x0 - x) / 2, dy = (y0 - y) / 2;
        const float x1 = cs * dx + sn * dy, y1 = -sn * dx + cs * dy;
        const float lambda = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
        if (lambda > 1) {
            rx *= std::sqrt(lambda);
            ry *= std::sqrt(lambda);
        }
        const float num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
        const float den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
        float coef = den > 0 ? std::sqrt(std::max(0.f, num / den)) : 0;
        if (large == sweep)
            coef = -coef;
        const float cxp = coef * rx * y1 / ry, cyp = -coef * ry * x1 / rx;
        const float cx = cs * cxp - sn * cyp + (x0 + x) / 2, cy = sn * cxp + cs * cyp + (y0 + y) / 2;
        auto angle = [](float ux, float uy, float vx, float vy) {
            return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
        };
        const float t1 = angle(1, 0, (x1 - cxp) / rx, (y1 - cyp) / ry);
        float dt = angle((x1 - cxp) / rx, (y1 - cyp) / ry, (-x1 - cxp) / rx, (-y1 - cyp) / ry);
        if (!sweep && dt > 0)
            dt -= 2 * kPi;
        else if (sweep && dt < 0)
            dt += 2 * kPi;
        const int segments = std::max(1, int(std::ceil(std::abs(dt) / (kPi / 2) - 0.001f)));
        const float step = dt / float(segments);
        const float k = 4.f / 3 * std::tan(step / 4);
        float t = t1;
        auto at = [&](float u, float v) {
            // A point of the unit circle scaled to the ellipse, rotated, moved to the center.
            return std::pair<float, float>{cx + cs * rx * u - sn * ry * v, cy + sn * rx * u + cs * ry * v};
        };
        for (int i = 0; i < segments; ++i) {
            const float c1 = std::cos(t), s1 = std::sin(t), c2 = std::cos(t + step), s2 = std::sin(t + step);
            auto [ax, ay] = at(c1 - k * s1, s1 + k * c1);
            auto [bx, by] = at(c2 + k * s2, s2 - k * c2);
            auto [ex, ey] = i + 1 == segments ? std::pair<float, float>{x, y} : at(c2, s2);
            cubic(ax, ay, bx, by, ex, ey);
            t += step;
        }
    }
    void ellipse(float cx, float cy, float rx, float ry)
    {
        const float k = 0.5522847f, kx = rx * k, ky = ry * k;
        move(cx + rx, cy);
        cubic(cx + rx, cy + ky, cx + kx, cy + ry, cx, cy + ry);
        cubic(cx - kx, cy + ry, cx - rx, cy + ky, cx - rx, cy);
        cubic(cx - rx, cy - ky, cx - kx, cy - ry, cx, cy - ry);
        cubic(cx + kx, cy - ry, cx + rx, cy - ky, cx + rx, cy);
        close();
    }

    float x() const { return cx_; }
    float y() const { return cy_; }
    bool empty() const { return path_.verbCount == 0; }
    /// The bounds of the points in CSS px.
    void bounds(float& x, float& y, float& w, float& h) const
    {
        x = minX_;
        y = minY_;
        w = std::max(0.f, maxX_ - minX_);
        h = std::max(0.f, maxY_ - minY_);
    }
    /// Add the path with its paint to the list (or take its points back when nothing paints).
    void finish(DisplayPath path)
    {
        if (empty() || (path.fill.a == 0 && path.fillGradient < 0 && (path.stroke.a == 0 || path.strokeWidth <= 0))) {
            out_.pathVerbs.resize(path_.verbBegin);
            out_.pathPoints.resize(path_.pointBegin);
            return;
        }
        path.verbBegin = path_.verbBegin;
        path.verbCount = path_.verbCount;
        path.pointBegin = path_.pointBegin;
        out_.paths.push_back(path);
        DisplayItem item;
        item.kind = DisplayItem::Kind::Path;
        item.index = std::uint32_t(out_.paths.size() - 1);
        bounds(item.x, item.y, item.w, item.h);
        out_.items.push_back(item);
    }

private:
    bool started() const { return path_.verbCount != 0; }
    void verb(DisplayPath::Verb v)
    {
        out_.pathVerbs.push_back(v);
        ++path_.verbCount;
    }
    void point(float x, float y)
    {
        const float px = m_.a * x + m_.c * y + m_.e, py = m_.b * x + m_.d * y + m_.f;
        out_.pathPoints.push_back(px);
        out_.pathPoints.push_back(py);
        minX_ = std::min(minX_, px);
        minY_ = std::min(minY_, py);
        maxX_ = std::max(maxX_, px);
        maxY_ = std::max(maxY_, py);
    }

    DisplayList& out_;
    Matrix m_;
    DisplayPath path_;
    float cx_ = 0, cy_ = 0, sx_ = 0, sy_ = 0;
    float minX_ = 1e30f, minY_ = 1e30f, maxX_ = -1e30f, maxY_ = -1e30f;
};

/// Path data (the d attribute). It stops at the first error and keeps what came before, as SVG says.
void parsePathData(std::string_view d, PathBuilder& p)
{
    Scanner s(d);
    char command = 0;
    float lastCx = 0, lastCy = 0;  // the last control point, for S and T
    char last = 0;
    while (!s.atEnd()) {
        const char ch = *s.p;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
            command = ch;
            ++s.p;
        } else if (command == 0 || command == 'z' || command == 'Z') {
            return;
        }
        const bool rel = command >= 'a';
        const float ox = rel ? p.x() : 0, oy = rel ? p.y() : 0;
        float v[7];
        auto numbers = [&](int n) {
            for (int i = 0; i < n; ++i)
                if (!s.number(v[i]))
                    return false;
            return true;
        };
        const char upper = char(command & ~0x20);
        switch (upper) {
        case 'M':
            if (!numbers(2))
                return;
            p.move(ox + v[0], oy + v[1]);
            command = rel ? 'l' : 'L';  // more pairs are lines
            break;
        case 'L':
            if (!numbers(2))
                return;
            p.line(ox + v[0], oy + v[1]);
            break;
        case 'H':
            if (!numbers(1))
                return;
            p.line(ox + v[0], p.y());
            break;
        case 'V':
            if (!numbers(1))
                return;
            p.line(p.x(), oy + v[0]);
            break;
        case 'C':
            if (!numbers(6))
                return;
            p.cubic(ox + v[0], oy + v[1], ox + v[2], oy + v[3], ox + v[4], oy + v[5]);
            lastCx = ox + v[2];
            lastCy = oy + v[3];
            break;
        case 'S': {
            if (!numbers(4))
                return;
            const bool after = last == 'C' || last == 'S';
            const float x1 = after ? 2 * p.x() - lastCx : p.x(), y1 = after ? 2 * p.y() - lastCy : p.y();
            p.cubic(x1, y1, ox + v[0], oy + v[1], ox + v[2], oy + v[3]);
            lastCx = ox + v[0];
            lastCy = oy + v[1];
            break;
        }
        case 'Q':
            if (!numbers(4))
                return;
            p.quad(ox + v[0], oy + v[1], ox + v[2], oy + v[3]);
            lastCx = ox + v[0];
            lastCy = oy + v[1];
            break;
        case 'T': {
            if (!numbers(2))
                return;
            const bool after = last == 'Q' || last == 'T';
            const float x1 = after ? 2 * p.x() - lastCx : p.x(), y1 = after ? 2 * p.y() - lastCy : p.y();
            p.quad(x1, y1, ox + v[0], oy + v[1]);
            lastCx = x1;
            lastCy = y1;
            break;
        }
        case 'A': {
            bool large, sweep;
            if (!s.number(v[0]) || !s.number(v[1]) || !s.number(v[2]) || !s.flag(large) || !s.flag(sweep) ||
                !s.number(v[3]) || !s.number(v[4]))
                return;
            p.arc(v[0], v[1], v[2], large, sweep, ox + v[3], oy + v[4]);
            break;
        }
        case 'Z':
            p.close();
            break;
        default:
            return;
        }
        last = upper;
    }
}

// ------------------------------------------------------------------------------------------------- paint ---

/// The paint state of an element: its SVG properties and its color.
struct State
{
    SvgStyle svg;
    css::Color color = css::Color::rgb(0, 0, 0);
};

class Painter
{
public:
    Painter(const Element& root, DisplayList& out, const RGBA* color) : root_(root), out_(out), color_(color) {}

    void paintRoot(float x, float y, float w, float h)
    {
        if (w <= 0 || h <= 0 || !root_.style)
            return;
        State state;
        state.svg = *root_.style->svg;
        state.color = root_.style->color;
        float vb[4];
        const bool box = viewBox(root_, vb);
        const Matrix m = box ? fitViewBox(vb, attr(root_, "preserveAspectRatio"), x, y, w, h) : translate(x, y);
        viewportW_ = box ? vb[2] : w;
        viewportH_ = box ? vb[3] : h;
        // The viewport clips (overflow: hidden is the default of <svg>).
        DisplayItem clip;
        clip.kind = DisplayItem::Kind::Clip;
        clip.x = x;
        clip.y = y;
        clip.w = w;
        clip.h = h;
        out_.items.push_back(clip);
        children(root_, m, state, false, 0);
        DisplayItem restore;
        restore.kind = DisplayItem::Kind::Restore;
        out_.items.push_back(restore);
    }

private:
    void children(const Element& parent, const Matrix& m, const State& state, bool instance, int depth)
    {
        for (Node* n = parent.firstChild(); n; n = n->nextSibling())
            if (const Element* e = toElement(n))
                element(*e, m, state, instance, depth + 1);
    }

    /// The state of `e`: its computed style, or, in a <use> copy and where the style pass did not reach (a hidden
    /// sprite sheet), the parent's state with the element's presentation attributes.
    bool stateOf(const Element& e, const State& parent, bool instance, State& out, float& opacity)
    {
        opacity = 1;
        if (e.style && !instance) {
            if (e.style->display == Display::None)
                return false;
            out.svg = *e.style->svg;
            out.color = e.style->color;
            opacity = e.style->opacity;
            return true;
        }
        if (trimSpace(attr(e, "display")) == "none")
            return false;
        out = parent;
        if (e.style) {
            // A copy keeps the declarations of the element itself (its SVG properties differ from its parent's).
            const Element* p = toElement(e.parent());
            if (p && p->style && p->style->svg != e.style->svg)
                out.svg = *e.style->svg;
            opacity = e.style->opacity;
        }
        std::vector<css::Token> tokens;
        std::deque<std::string> storage;
        auto parse = [&](std::string_view name) -> bool {
            const std::string_view v = attr(e, name);
            if (v.empty())
                return false;
            tokens.clear();
            storage.clear();
            css::tokenize(v, tokens, storage);
            while (!tokens.empty() && tokens.back().type == css::TokenType::Whitespace)
                tokens.pop_back();
            while (!tokens.empty() && tokens.front().type == css::TokenType::Whitespace)
                tokens.erase(tokens.begin());
            return !tokens.empty();
        };
        auto paint = [&](std::string_view name, SvgPaint& target) {
            if (!parse(name))
                return;
            const std::string_view v = trimSpace(attr(e, name));
            if (v == "none") {
                target = SvgPaint();
            } else if (v.substr(0, 5) == "url(#") {
                const std::size_t close = v.find(')');
                if (close != std::string_view::npos) {
                    urls_.emplace_back(v.substr(5, close - 5));
                    target = SvgPaint{SvgPaint::Url, css::Color(), urls_.back().c_str()};
                }
            } else {
                bool current = false;
                css::Color c;
                if (css::parseColor(tokens.data(), tokens.size(), c, &current))
                    target = current ? SvgPaint{SvgPaint::CurrentColor, css::Color(), nullptr} : SvgPaint{SvgPaint::Solid, c, nullptr};
            }
        };
        auto number = [&](std::string_view name, float& target, bool unit) {
            const std::string_view v = attr(e, name);
            if (v.empty())
                return;
            Scanner s(v);
            float f;
            if (s.number(f))
                target = unit ? std::clamp(f, 0.f, 1.f) : std::max(f, 0.f);
        };
        if (parse("color")) {
            bool current = false;
            css::Color c;
            if (css::parseColor(tokens.data(), tokens.size(), c, &current) && !current)
                out.color = c;
        }
        paint("fill", out.svg.fill);
        paint("stroke", out.svg.stroke);
        number("stroke-width", out.svg.strokeWidth, false);
        number("fill-opacity", out.svg.fillOpacity, true);
        number("stroke-opacity", out.svg.strokeOpacity, true);
        if (!attr(e, "opacity").empty())
            number("opacity", opacity, true);
        if (const std::string_view r = trimSpace(attr(e, "fill-rule")); !r.empty())
            out.svg.fillEvenOdd = r == "evenodd";
        return true;
    }

    void element(const Element& e, const Matrix& parentMatrix, const State& parentState, bool instance, int depth)
    {
        if (depth > kMaxDepth || e.ns() != Namespace::Svg)
            return;
        const std::string_view tag = e.localName().view();
        // Elements that are not drawn where they stand.
        if (tag == "defs" || tag == "symbol" || tag == "linearGradient" || tag == "radialGradient" || tag == "clipPath" ||
            tag == "mask" || tag == "pattern" || tag == "marker" || tag == "filter" || tag == "style" || tag == "script" ||
            tag == "title" || tag == "desc" || tag == "metadata" || tag == "text" || tag == "foreignObject" ||
            tag == "image")
            return;
        State state;
        float opacity;
        if (!stateOf(e, parentState, instance, state, opacity))
            return;
        if (opacity <= 0)
            return;
        Matrix m = parentMatrix;
        if (const std::string_view t = attr(e, "transform"); !t.empty())
            m = m * parseTransform(t);
        const bool layer = opacity < 1;
        if (layer) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Opacity;
            item.alpha = opacity;
            out_.items.push_back(item);
        }
        if (tag == "g" || tag == "a" || tag == "switch") {
            children(e, m, state, instance, depth);
        } else if (tag == "svg") {
            nested(e, e, m, state, instance, depth, attr(e, "width"), attr(e, "height"));
        } else if (tag == "use") {
            use(e, m, state, depth);
        } else {
            shape(e, tag, m, state);
        }
        if (layer) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
    }

    /// A nested <svg> or a <symbol> that a <use> shows: a new viewport.
    void nested(const Element& e, const Element& placement, const Matrix& m, const State& state, bool instance, int depth,
                std::string_view width, std::string_view height)
    {
        const float x = length(attr(placement, "x"), viewportW_, 0), y = length(attr(placement, "y"), viewportH_, 0);
        const float w = length(width, viewportW_, viewportW_), h = length(height, viewportH_, viewportH_);
        if (w <= 0 || h <= 0)
            return;
        float vb[4];
        const float savedW = viewportW_, savedH = viewportH_;
        Matrix inner = m * translate(x, y);
        if (viewBox(e, vb)) {
            inner = m * fitViewBox(vb, attr(e, "preserveAspectRatio"), x, y, w, h);
            viewportW_ = vb[2];
            viewportH_ = vb[3];
        } else {
            viewportW_ = w;
            viewportH_ = h;
        }
        // The viewport clips (overflow: hidden is the default of an inner <svg> and of a symbol), when it stays a
        // rectangle on the page.
        const bool clip = m.b == 0 && m.c == 0 && trimSpace(attr(e, "overflow")) != "visible";
        if (clip) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Clip;
            item.x = std::min(m.a * x, m.a * (x + w)) + m.e;
            item.y = std::min(m.d * y, m.d * (y + h)) + m.f;
            item.w = std::abs(m.a * w);
            item.h = std::abs(m.d * h);
            out_.items.push_back(item);
        }
        children(e, inner, state, instance, depth);
        if (clip) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
        viewportW_ = savedW;
        viewportH_ = savedH;
    }

    void use(const Element& e, const Matrix& m, const State& state, int depth)
    {
        std::string_view href = attr(e, "href");
        if (href.empty())
            href = attr(e, "xlink:href");
        href = trimSpace(href);
        if (href.size() < 2 || href[0] != '#' || ++uses_ > kMaxUses)
            return;
        const Element* target = byId(href.substr(1));
        if (!target || target == &e)
            return;
        if (isSvg(*target, "symbol")) {
            std::string_view w = attr(e, "width"), h = attr(e, "height");
            nested(*target, e, m, state, true, depth, w.empty() ? attr(*target, "width") : w,
                   h.empty() ? attr(*target, "height") : h);
            return;
        }
        const Matrix moved =
            m * translate(length(attr(e, "x"), viewportW_, 0), length(attr(e, "y"), viewportH_, 0));
        element(*target, moved, state, true, depth);
    }

    /// An element of the svg's tree (or of the document) by id.
    const Element* byId(std::string_view id)
    {
        const Node* top = &root_;
        while (top->parent())
            top = top->parent();
        for (const Node* n = top; n; n = n->traverseNext(top))
            if (const Element* e = toElement(n); e && e->id().view() == id)
                return e;
        return nullptr;
    }

    void shape(const Element& e, std::string_view tag, const Matrix& m, const State& state)
    {
        if (e.style && e.style->visibility != Visibility::Visible)
            return;
        PathBuilder p(out_, m);
        auto len = [&](const char* name, float reference) { return length(attr(e, name), reference, 0); };
        const float diagonal = std::sqrt((viewportW_ * viewportW_ + viewportH_ * viewportH_) / 2);
        if (tag == "path") {
            parsePathData(attr(e, "d"), p);
        } else if (tag == "rect") {
            const float x = len("x", viewportW_), y = len("y", viewportH_);
            const float w = len("width", viewportW_), h = len("height", viewportH_);
            if (w <= 0 || h <= 0)
                return;
            float rx = len("rx", viewportW_), ry = len("ry", viewportH_);
            if (attr(e, "rx").empty())
                rx = ry;
            if (attr(e, "ry").empty())
                ry = rx;
            rx = std::min(rx, w / 2);
            ry = std::min(ry, h / 2);
            if (rx > 0 && ry > 0) {
                const float k = 0.5522847f;
                p.move(x + rx, y);
                p.line(x + w - rx, y);
                p.cubic(x + w - rx + rx * k, y, x + w, y + ry - ry * k, x + w, y + ry);
                p.line(x + w, y + h - ry);
                p.cubic(x + w, y + h - ry + ry * k, x + w - rx + rx * k, y + h, x + w - rx, y + h);
                p.line(x + rx, y + h);
                p.cubic(x + rx - rx * k, y + h, x, y + h - ry + ry * k, x, y + h - ry);
                p.line(x, y + ry);
                p.cubic(x, y + ry - ry * k, x + rx - rx * k, y, x + rx, y);
                p.close();
            } else {
                p.move(x, y);
                p.line(x + w, y);
                p.line(x + w, y + h);
                p.line(x, y + h);
                p.close();
            }
        } else if (tag == "circle") {
            const float r = len("r", diagonal);
            if (r <= 0)
                return;
            p.ellipse(len("cx", viewportW_), len("cy", viewportH_), r, r);
        } else if (tag == "ellipse") {
            float rx = len("rx", viewportW_), ry = len("ry", viewportH_);
            if (attr(e, "rx").empty())
                rx = ry;
            if (attr(e, "ry").empty())
                ry = rx;
            if (rx <= 0 || ry <= 0)
                return;
            p.ellipse(len("cx", viewportW_), len("cy", viewportH_), rx, ry);
        } else if (tag == "line") {
            p.move(len("x1", viewportW_), len("y1", viewportH_));
            p.line(len("x2", viewportW_), len("y2", viewportH_));
        } else if (tag == "polyline" || tag == "polygon") {
            Scanner s(attr(e, "points"));
            float x, y;
            bool first = true;
            while (s.number(x) && s.number(y)) {
                if (first)
                    p.move(x, y);
                else
                    p.line(x, y);
                first = false;
            }
            if (tag == "polygon")
                p.close();
        } else {
            return;
        }
        DisplayPath path;
        float bx, by, bw, bh;
        p.bounds(bx, by, bw, bh);
        path.fill = paintColor(state.svg.fill, state, state.svg.fillOpacity);
        if (state.svg.fill.kind == SvgPaint::Url)
            path.fillGradient = gradient(state.svg.fill, m, bx, by, bw, bh, state, path.fill);
        path.stroke = paintColor(state.svg.stroke, state, state.svg.strokeOpacity);
        if (state.svg.stroke.kind == SvgPaint::Url) {
            // Gradient strokes take the first stop's color.
            RGBA first;
            if (stops(state.svg.stroke.url, state, first, nullptr))
                path.stroke = alpha(first, state.svg.strokeOpacity);
        }
        if (color_) {
            // A mask: the shapes' coverage in the one color.
            auto coverage = [&](const SvgPaint& paint, RGBA painted, float opacity) {
                return paint.kind == SvgPaint::None ? RGBA() : alpha(*color_, paint.kind == SvgPaint::Url ? opacity : painted.a / 255.f);
            };
            path.fill = coverage(state.svg.fill, path.fill, state.svg.fillOpacity);
            path.fillGradient = -1;
            path.stroke = coverage(state.svg.stroke, path.stroke, state.svg.strokeOpacity);
        }
        path.strokeWidth = state.svg.strokeWidth * m.scale();
        path.evenOdd = state.svg.fillEvenOdd;
        path.lineCap = state.svg.lineCap;
        path.lineJoin = state.svg.lineJoin;
        p.finish(path);
    }

    static RGBA alpha(RGBA c, float a)
    {
        c.a = std::uint8_t(std::lround(c.a * std::clamp(a, 0.f, 1.f)));
        return c;
    }

    static RGBA paintColor(const SvgPaint& paint, const State& state, float opacity)
    {
        css::Color c;
        if (paint.kind == SvgPaint::Solid)
            c = paint.color;
        else if (paint.kind == SvgPaint::CurrentColor)
            c = state.color;
        else
            return RGBA();
        return alpha(RGBA{c.r, c.g, c.b, c.a}, opacity);
    }

    /// The stops of a gradient (following href when it has none of its own). Fills `first` with the first color.
    bool stops(const char* id, const State& state, RGBA& first, DisplayGradient* out, const Element** element = nullptr)
    {
        if (!id)
            return false;
        const Element* g = byId(id);
        for (int hops = 0; g && hops < 4; ++hops) {
            if (!isSvg(*g, "linearGradient") && !isSvg(*g, "radialGradient"))
                return false;
            if (element && !*element)
                *element = g;
            std::vector<std::pair<float, RGBA>> list;
            float previous = 0;
            for (Node* n = g->firstChild(); n; n = n->nextSibling()) {
                const Element* s = toElement(n);
                if (!s || !isSvg(*s, "stop"))
                    continue;
                Scanner sc(attr(*s, "offset"));
                float offset = 0;
                if (sc.number(offset) && sc.p < sc.end && *sc.p == '%')
                    offset /= 100;
                offset = std::max(previous, std::clamp(offset, 0.f, 1.f));
                previous = offset;
                State stopState;
                float unused;
                if (!stateOf(*s, state, !s->style, stopState, unused))
                    continue;
                RGBA color;
                float stopOpacity = 1;
                if (s->style) {
                    const SvgPaint& sc2 = s->style->svg->stopColor;
                    const css::Color c = sc2.kind == SvgPaint::CurrentColor ? s->style->color : sc2.color;
                    color = RGBA{c.r, c.g, c.b, c.a};
                    stopOpacity = s->style->svg->stopOpacity;
                } else {
                    std::vector<css::Token> tokens;
                    std::deque<std::string> storage;
                    css::tokenize(trimSpace(attr(*s, "stop-color")), tokens, storage);
                    css::Color c = css::Color::rgb(0, 0, 0);
                    bool current = false;
                    if (!tokens.empty() && css::parseColor(tokens.data(), tokens.size(), c, &current) && current)
                        c = state.color;
                    color = RGBA{c.r, c.g, c.b, c.a};
                    Scanner so(attr(*s, "stop-opacity"));
                    float o;
                    if (so.number(o))
                        stopOpacity = std::clamp(o, 0.f, 1.f);
                }
                list.emplace_back(offset, alpha(color, stopOpacity));
            }
            if (!list.empty()) {
                first = list.front().second;
                if (out) {
                    // At most 10 stops: keep the first, the last and stops between at even steps.
                    const std::size_t n = std::min<std::size_t>(list.size(), 10);
                    out->count = std::uint8_t(n);
                    for (std::size_t i = 0; i < n; ++i) {
                        const std::size_t k = n == 1 ? 0 : i * (list.size() - 1) / (n - 1);
                        out->colors[i] = list[k].second;
                        out->stops[i] = list[k].first;
                    }
                }
                return true;
            }
            std::string_view href = attr(*g, "href");
            if (href.empty())
                href = attr(*g, "xlink:href");
            href = trimSpace(href);
            g = href.size() > 1 && href[0] == '#' ? byId(href.substr(1)) : nullptr;
        }
        return false;
    }

    /// A gradient fill as a DisplayGradient over the path's bounds. -1 when there is none (`fallback` then has the
    /// solid color to use, or nothing).
    std::int32_t gradient(const SvgPaint& paint, const Matrix& m, float bx, float by, float bw, float bh,
                          const State& state, RGBA& fallback)
    {
        DisplayGradient g;
        RGBA first;
        const Element* element = nullptr;
        if (!stops(paint.url, state, first, &g, &element) || !element || bw <= 0 || bh <= 0) {
            fallback = RGBA();
            return -1;
        }
        const float opacity = state.svg.fillOpacity;
        for (int i = 0; i < g.count; ++i)
            g.colors[i] = alpha(g.colors[i], opacity);
        if (g.count == 1) {
            fallback = g.colors[0];
            return -1;
        }
        const bool user = trimSpace(attr(*element, "gradientUnits")) == "userSpaceOnUse";
        // A point of the gradient in CSS px: user space through the matrix, or a fraction of the bounds.
        auto point = [&](std::string_view vx, std::string_view vy, float dx, float dy) {
            if (user) {
                const float ux = length(vx, viewportW_, dx * viewportW_), uy = length(vy, viewportH_, dy * viewportH_);
                return std::pair<float, float>{m.a * ux + m.c * uy + m.e, m.b * ux + m.d * uy + m.f};
            }
            const float fx = length(vx, 1, dx), fy = length(vy, 1, dy);
            return std::pair<float, float>{bx + fx * bw, by + fy * bh};
        };
        if (isSvg(*element, "radialGradient")) {
            g.radial = true;
            // The display list's radial gradient reaches the farthest corner of the bounds; scale the stops to r.
            const float r = user ? length(attr(*element, "r"), viewportW_, viewportW_ / 2) * m.scale()
                                 : length(attr(*element, "r"), 1, 0.5f) * bw;
            const float reach = bw / 2 * std::sqrt(2.f);
            const float factor = reach > 0 ? std::clamp(r / reach, 0.f, 1.f) : 1;
            for (int i = 0; i < g.count; ++i)
                g.stops[i] *= factor;
        } else {
            auto [x1, y1] = point(attr(*element, "x1"), attr(*element, "y1"), 0, 0);
            auto [x2, y2] = point(attr(*element, "x2"), attr(*element, "y2"), 1, 0);
            const float dx = x2 - x1, dy = y2 - y1;
            if (dx == 0 && dy == 0) {
                fallback = g.colors[g.count - 1];
                return -1;
            }
            // The CSS angle of the line, and where its two ends fall on the CSS gradient line of the bounds.
            const float a = std::atan2(dx, -dy);
            g.angle = a * 180 / kPi;
            const float ux = std::sin(a), uy = -std::cos(a);
            const float half = (std::abs(bw * ux) + std::abs(bh * uy)) / 2;
            const float sx = bx + bw / 2 - ux * half, sy = by + bh / 2 - uy * half;
            auto along = [&](float px, float py) { return half > 0 ? ((px - sx) * ux + (py - sy) * uy) / (2 * half) : 0; };
            const float t1 = along(x1, y1), t2 = along(x2, y2);
            for (int i = 0; i < g.count; ++i)
                g.stops[i] = std::clamp(t1 + g.stops[i] * (t2 - t1), 0.f, 1.f);
            for (int i = 1; i < g.count; ++i)
                g.stops[i] = std::max(g.stops[i], g.stops[i - 1]);
        }
        out_.gradients.push_back(g);
        return std::int32_t(out_.gradients.size() - 1);
    }

    const Element& root_;
    DisplayList& out_;
    const RGBA* color_;  // the one color of a mask
    float viewportW_ = 300, viewportH_ = 150;
    int uses_ = 0;
    std::deque<std::string> urls_;  // url(#id) of presentation attributes
};

// ------------------------------------------------------------------------------------------------- image ---

/// An SVG file: its own document, styled once.
class SvgImage final : public platform::Image
{
public:
    Ref<Document> doc;
    mem::Arena arena;
    std::vector<std::shared_ptr<css::StyleSheet>> sheets;
    const Element* root = nullptr;
};

}  // namespace

void paint(const Element& root, float x, float y, float w, float h, DisplayList& out, const RGBA* color)
{
    Painter(root, out, color).paintRoot(x, y, w, h);
}

std::shared_ptr<platform::Image> decodeImage(const std::string& data, const Url& base)
{
    // The file is SVG when its first element is <svg> (after an XML declaration, comments and a doctype).
    std::size_t k = 0;
    for (int guard = 0; guard < 64; ++guard) {
        k = data.find('<', k);
        if (k == std::string::npos || k + 1 >= data.size())
            return nullptr;
        if (data[k + 1] != '?' && data[k + 1] != '!')
            break;
        ++k;
    }
    if (data.compare(k, 4, "<svg") != 0)
        return nullptr;
    auto image = std::make_shared<SvgImage>();
    image->doc = Ref<Document>(new Document());
    Document& doc = *image->doc;
    doc.url = base;
    HtmlParser parser(doc, false);
    parser.append(std::string_view(data).substr(k));
    parser.finish();
    while (!parser.done())
        parser.run();
    for (Node* n = doc.firstChild(); n; n = n->traverseNext()) {
        const Element* e = toElement(n);
        if (!e)
            continue;
        if (!image->root && isSvg(*e, "svg"))
            image->root = e;
        else if (isSvg(*e, "style"))
            image->sheets.push_back(css::parseStyleSheet(e->textContent(), base, doc.atoms()));
    }
    if (!image->root)
        return nullptr;
    StyleEnvironment env;
    StyleResolver(doc, env, image->arena, image->sheets).resolveDocument();
    // The size: width and height, else the viewBox, else 300 x 150.
    const Element& root = *image->root;
    float vb[4];
    const bool hasBox = viewBox(root, vb);
    float w = length(attr(root, "width"), 0, 0), h = length(attr(root, "height"), 0, 0);
    if (attr(root, "width").find('%') != std::string_view::npos)
        w = 0;
    if (attr(root, "height").find('%') != std::string_view::npos)
        h = 0;
    if (w <= 0 && h <= 0) {
        w = hasBox ? vb[2] : 300;
        h = hasBox ? vb[3] : 150;
    } else if (w <= 0) {
        w = hasBox ? h * vb[2] / vb[3] : 300;
    } else if (h <= 0) {
        h = hasBox ? w * vb[3] / vb[2] : 150;
    }
    image->width = std::max(1, int(std::lround(w)));
    image->height = std::max(1, int(std::lround(h)));
    return image;
}

const Element* imageRoot(const platform::Image& image)
{
    const auto* svg = dynamic_cast<const SvgImage*>(&image);
    return svg ? svg->root : nullptr;
}

void pathData(std::string_view d, std::vector<std::uint8_t>& verbs, std::vector<float>& points)
{
    DisplayList list;
    PathBuilder builder(list, Matrix());
    parsePathData(d, builder);
    static const std::uint8_t kVerbs[] = {platform::CanvasPath::Move, platform::CanvasPath::Line, platform::CanvasPath::Cubic,
                                          platform::CanvasPath::Close};
    for (std::uint8_t v : list.pathVerbs)
        verbs.push_back(kVerbs[v]);
    points.insert(points.end(), list.pathPoints.begin(), list.pathPoints.end());
}

}  // namespace webkit::svg
