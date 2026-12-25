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
#include "layout/layout.hpp"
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
/// A vertex of a path in its user space, with the directions of the path into it and out of it (for markers).
struct Vertex
{
    float x, y;
    float inX = 0, inY = 0, outX = 0, outY = 0;
};

class PathBuilder
{
public:
    std::vector<Vertex>* vertices = nullptr;  ///< takes the vertices when it is set

    /// A path that is in `out`, to ask about it.
    PathBuilder(DisplayList& out, const DisplayPath& path) : out_(out), path_(path) {}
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
        if (vertices) {
            start_ = vertices->size();
            vertices->push_back(Vertex{x, y});
        }
    }
    void line(float x, float y)
    {
        if (!started())
            move(cx_, cy_);
        verb(DisplayPath::Line);
        point(x, y);
        vertex(x - cx_, y - cy_, x - cx_, y - cy_, x, y);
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
        // (A control point on its end point gives no direction: the next point does.)
        const bool out1 = x1 != cx_ || y1 != cy_, out2 = x2 != cx_ || y2 != cy_;
        const bool in2 = x2 != x || y2 != y, in1 = x1 != x || y1 != y;
        vertex(out1 ? x1 - cx_ : out2 ? x2 - cx_ : x - cx_, out1 ? y1 - cy_ : out2 ? y2 - cy_ : y - cy_,
               in2 ? x - x2 : in1 ? x - x1 : x - cx_, in2 ? y - y2 : in1 ? y - y1 : y - cy_, x, y);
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
        if (vertices && start_ < vertices->size()) {
            // The closing line; the last vertex is the first one again, and both take the two directions.
            const float dx = sx_ - cx_, dy = sy_ - cy_;
            if (dx != 0 || dy != 0)
                vertex(dx, dy, dx, dy, sx_, sy_);
            Vertex& first = (*vertices)[start_];
            Vertex& last = vertices->back();
            first.inX = last.inX, first.inY = last.inY;
            last.outX = first.outX, last.outY = first.outY;
        }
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
        if (!std::isfinite(dt) || !std::isfinite(t1) || !std::isfinite(cx) || !std::isfinite(cy)) {
            line(x, y);  // (numbers out of the range of float: no arc to draw)
            return;
        }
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
        }    }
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
    /// The path as straight lines: fn(x0, y0, x1, y1).
    template <class F>
    void flatten(F&& fn) const
    {
        lines(false, fn);
    }
    /// Take the path's points back.
    void discard()
    {
        out_.pathVerbs.resize(path_.verbBegin);
        out_.pathPoints.resize(path_.pointBegin);
    }
    /// True when the point (CSS px) is in the fill of the path.
    bool contains(float px, float py, bool evenOdd) const
    {
        int winding = 0, crossings = 0;
        lines(true, [&](float x0, float y0, float x1, float y1) {
            if ((y0 <= py) == (y1 <= py))
                return;
            if (x0 + (py - y0) / (y1 - y0) * (x1 - x0) > px) {
                winding += y1 > y0 ? 1 : -1;
                ++crossings;
            }
        });
        return evenOdd ? (crossings & 1) != 0 : winding != 0;
    }
    /// True when the point is at most `half` away from the line of the path.
    bool onStroke(float px, float py, float half) const
    {
        bool on = false;
        lines(false, [&](float x0, float y0, float x1, float y1) {
            const float dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy;
            const float t = len > 0 ? std::clamp(((px - x0) * dx + (py - y0) * dy) / len, 0.f, 1.f) : 0;
            const float ex = px - (x0 + t * dx), ey = py - (y0 + t * dy);
            on = on || ex * ex + ey * ey <= half * half;
        });
        return on;
    }
    /// Add the path with its paint to the list (or take its points back when nothing paints).
    void finish(DisplayPath path)
    {
        if (empty() || (path.fill.a == 0 && path.fillGradient < 0 && (path.stroke.a == 0 || path.strokeWidth <= 0))) {
            discard();
            return;
        }
        item(path, DisplayItem::Kind::Path);
    }
    /// Add an item of `kind` (Path or ClipPath) for the path as it is: its points stay in the list.
    void item(DisplayPath path, DisplayItem::Kind kind)
    {
        path.verbBegin = path_.verbBegin;
        path.verbCount = path_.verbCount;
        path.pointBegin = path_.pointBegin;
        out_.paths.push_back(path);
        DisplayItem item;
        item.kind = kind;
        item.index = std::uint32_t(out_.paths.size() - 1);
        bounds(item.x, item.y, item.w, item.h);
        out_.items.push_back(item);
    }

private:
    /// The path as straight lines: fn(x0, y0, x1, y1). With `closeOpen`, an open subpath gets its closing line.
    template <class F>
    void lines(bool closeOpen, F&& fn) const
    {
        const float* pt = out_.pathPoints.data() + path_.pointBegin;
        float sx = 0, sy = 0, x = 0, y = 0;
        bool open = false;
        for (std::uint32_t i = 0; i < path_.verbCount; ++i) {
            switch (out_.pathVerbs[path_.verbBegin + i]) {
            case DisplayPath::Move:
                if (open && closeOpen)
                    fn(x, y, sx, sy);
                sx = x = pt[0];
                sy = y = pt[1];
                pt += 2;
                open = true;
                break;
            case DisplayPath::Line:
                fn(x, y, pt[0], pt[1]);
                x = pt[0];
                y = pt[1];
                pt += 2;
                break;
            case DisplayPath::Cubic: {
                const float x0 = x, y0 = y;
                for (int k = 1; k <= 16; ++k) {
                    const float t = float(k) / 16, u = 1 - t;
                    const float nx = u * u * u * x0 + 3 * u * u * t * pt[0] + 3 * u * t * t * pt[2] + t * t * t * pt[4];
                    const float ny = u * u * u * y0 + 3 * u * u * t * pt[1] + 3 * u * t * t * pt[3] + t * t * t * pt[5];
                    fn(x, y, nx, ny);
                    x = nx;
                    y = ny;
                }
                pt += 6;
                break;
            }
            case DisplayPath::Close:
                fn(x, y, sx, sy);
                x = sx;
                y = sy;
                open = false;
                break;
            }
        }
        if (open && closeOpen)
            fn(x, y, sx, sy);
    }
    bool started() const { return path_.verbCount != 0; }
    /// A segment to x, y that leaves the last vertex in the direction (ox, oy) and comes in with (ix, iy).
    void vertex(float ox, float oy, float ix, float iy, float x, float y)
    {
        if (!vertices || vertices->empty())
            return;
        Vertex& last = vertices->back();
        last.outX = ox, last.outY = oy;
        Vertex v{x, y};
        v.inX = ix, v.inY = iy;
        vertices->push_back(v);
    }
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
    std::size_t start_ = 0;  // the vertex at the start of the subpath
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
    Painter(const Element& root, DisplayList& out, const RGBA* color, platform::Platform* platform)
        : root_(root), out_(out), color_(color), platform_(platform)
    {
    }

    /// The shape or text at the point (CSS px), the last painted first; null for none. `out` takes no items to keep.
    const Element* hitRoot(float x, float y, float w, float h, float px, float py)
    {
        point_[0] = px;
        point_[1] = py;
        hitTesting_ = true;
        paintRoot(x, y, w, h);
        return hit_;
    }

    /// The bounds of the fills of the shapes and of the text of `element` and of the elements in it: `out` is x, y,
    /// width, height, in CSS px, or with `local` in the user space of the element. False when it has none.
    bool measureRoot(float x, float y, float w, float h, const Element& element, bool local, float out[4])
    {
        measure_ = &element;
        measureLocal_ = local;
        inside_ = &element == &root_ ? 1 : 0;
        point_[0] = point_[1] = -1e9f;
        hitTesting_ = true;
        paintRoot(x, y, w, h);
        if (!measured_)
            return false;
        out[0] = bounds_[0];
        out[1] = bounds_[1];
        out[2] = bounds_[2] - bounds_[0];
        out[3] = bounds_[3] - bounds_[1];
        return true;
    }

    const std::function<std::shared_ptr<platform::Image>(const char* url)>* images = nullptr;  ///< for <image>

#if WEBKIT_WITH_CLIP_PATH
    /// The shapes of the <clipPath> `c` for a box of HTML.
    void clipBox(const Element& c, const float box[4])
    {
        viewportW_ = box[2];
        viewportH_ = box[3];
        State state;
        state.svg = SvgStyle::initial();
        const bool unit = trimSpace(attr(c, "clipPathUnits")) == "objectBoundingBox";
        clipTo(c, nullptr, unit ? translate(box[0], box[1]) * scaling(box[2], box[3]) : translate(box[0], box[1]), state, 0);
    }
#endif

    void paintRoot(float x, float y, float w, float h)
    {
        if (w <= 0 || h <= 0 || !root_.style)
            return;
        State state;
        state.svg = *root_.style->svg;
        state.color = root_.style->color;
        float vb[4];
        const bool box = viewBox(root_, vb);
        Matrix m = box ? fitViewBox(vb, attr(root_, "preserveAspectRatio"), x, y, w, h) : translate(x, y);
        if (measureLocal_ && measure_ == &root_)
            m = Matrix{};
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
        if (const std::string_view w = trimSpace(attr(e, "stroke-width")); !w.empty())
            out.svg.strokeWidthPercent = w.back() == '%';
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
            tag == "title" || tag == "desc" || tag == "metadata" || tag == "foreignObject")
            return;
        State state;
        float opacity;
        if (!stateOf(e, parentState, instance, state, opacity))
            return;
        if (opacity <= 0 && !hitTesting_)
            return;
        Matrix m = parentMatrix;
        if (e.style && e.style->transformed()) {
            // The CSS transform (it wins over the attribute), about the origin of the user space.
            float t[6];
            e.style->transformMatrix(0, 0, t);
            m = m * Matrix{t[0], t[1], t[2], t[3], t[4], t[5]};
        } else if (const std::string_view t = attr(e, "transform"); !t.empty()) {
            m = m * parseTransform(t);
        }
        // (Measured in its own user space: its transform is not part of that.)
        const bool measured = &e == measure_ && !instance;
        if (measured && measureLocal_)
            m = Matrix{};
        inside_ += measured;
        const bool masked = !hitTesting_ && !clipping_ && !measure_ && !color_ && mask(e, m, depth);
        const bool clipped = !hitTesting_ && !clipping_ && clip(e, m, state, depth);
        const bool layer = opacity < 1 && !clipping_;
        if (layer) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Opacity;
            item.alpha = opacity;
            out_.items.push_back(item);
        }
        // (The filter is the first effect on the element: the clip, the mask and the opacity work on its result.)
        bool hidden = false;
        const bool filtered = !hitTesting_ && !clipping_ && !measure_ && !color_ && filter(e, m, state, hidden);
        if (hidden) {
            // (Nothing to draw.)
        } else if (tag == "g" || tag == "a" || tag == "switch") {
            children(e, m, state, instance, depth);
        } else if (clipping_ && (tag == "svg" || tag == "text")) {
            // (Not a part of a clip path here.)
        } else if (tag == "svg") {
            nested(e, e, m, state, instance, depth, attr(e, "width"), attr(e, "height"));
        } else if (tag == "use") {
            use(e, m, state, depth);
        } else if (tag == "text") {
            text(e, m, state);
        } else if (tag == "image") {
            image(e, m);
        } else {
            shape(e, tag, m, state);
        }
        inside_ -= measured;
        for (int i = 0; i < int(layer) + int(clipped) + int(masked) + int(filtered); ++i) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
    }

    /// An <image>: the picture of its href in its x, y, width, height, fitted as preserveAspectRatio says.
    void image(const Element& e, const Matrix& m)
    {
        if (clipping_ || (e.style && e.style->visibility != Visibility::Visible))
            return;
        const float x = length(attr(e, "x"), viewportW_, 0), y = length(attr(e, "y"), viewportH_, 0);
        float w = length(attr(e, "width"), viewportW_, 0), h = length(attr(e, "height"), viewportH_, 0);
        if (measure_) {
            if (inside_ && w > 0 && h > 0)
                addBounds(x, y, x + w, y + h, m);
            return;
        }
        if (hitTesting_) {
            // The point in the user space of the image.
            const float det = m.a * m.d - m.b * m.c;
            if (det == 0 || (e.style && e.style->pointerEventsNone))
                return;
            const float dx = point_[0] - m.e, dy = point_[1] - m.f;
            const float ux = (m.d * dx - m.c * dy) / det, uy = (m.a * dy - m.b * dx) / det;
            if (ux >= x && ux < x + w && uy >= y && uy < y + h)
                hit_ = owner_ ? owner_ : &e;
            return;
        }
        std::string_view href = trimSpace(attr(e, "href"));
        if (href.empty())
            href = trimSpace(attr(e, "xlink:href"));
        if (color_ || !images || !*images || href.empty())
            return;
        const std::string url = e.document().completeUrl(href).href();
        std::shared_ptr<platform::Image> picture = (*images)(url.c_str());
        if (!picture || picture->width <= 0 || picture->height <= 0)
            return;
        // (A size that is not given comes from the picture.)
        const float iw = float(picture->width), ih = float(picture->height);
        if (w <= 0 && h <= 0)
            w = iw, h = ih;
        else if (w <= 0)
            w = h * iw / ih;
        else if (h <= 0)
            h = w * ih / iw;
        const float box[4] = {0, 0, iw, ih};
        const Matrix fit = fitViewBox(box, attr(e, "preserveAspectRatio"), x, y, w, h);
        DisplayItem transform;
        transform.kind = DisplayItem::Kind::Transform;
        const float matrix[6] = {m.a, m.b, m.c, m.d, m.e, m.f};
        std::copy(matrix, matrix + 6, transform.m);
        out_.items.push_back(transform);
        DisplayItem clip;
        clip.kind = DisplayItem::Kind::Clip;
        clip.x = x;
        clip.y = y;
        clip.w = w;
        clip.h = h;
        out_.items.push_back(clip);
        out_.images.push_back(picture);  // (the list keeps the picture while it is drawn)
        if (const Element* root = imageRoot(*picture)) {
            paint(*root, fit.e, fit.f, iw * fit.a, ih * fit.d, out_, nullptr, platform_, images);
        } else {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Image;
            item.index = std::uint32_t(out_.images.size() - 1);
            item.x = fit.e;
            item.y = fit.f;
            item.w = iw * fit.a;
            item.h = ih * fit.d;
            out_.items.push_back(item);
        }
        for (int i = 0; i < 2; ++i) {
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
    }

    /// The element `tag` that the property `name` of `e` names as url(#id): the attribute, or the style attribute.
    const Element* referenced(const Element& e, std::string_view name, const char* tag)
    {
        std::string_view v = trimSpace(attr(e, std::string(name).c_str()));
        if (v.empty()) {
            const std::string_view style = attr(e, "style");
            for (std::size_t k = style.find(name); k != std::string_view::npos && v.empty(); k = style.find(name, k + 1)) {
                const std::string_view rest = trimSpace(style.substr(k + name.size()));
                if ((k == 0 || style[k - 1] == ';' || style[k - 1] == ' ') && !rest.empty() && rest[0] == ':')
                    v = trimSpace(rest.substr(1, rest.find(';') == std::string_view::npos ? rest.npos : rest.find(';') - 1));
            }
        }
        if (v.size() < 5 || v.substr(0, 4) != "url(" || v.back() != ')')
            return nullptr;
        v = trimSpace(v.substr(4, v.size() - 5));
        if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0])
            v = v.substr(1, v.size() - 2);
        if (v.size() < 2 || v[0] != '#')
            return nullptr;
        const Element* c = byId(v.substr(1));
        return c && isSvg(*c, tag) ? c : nullptr;
    }

    /// The value of a presentation attribute of `e`, or of that property in its style attribute.
    static std::string_view property(const Element& e, std::string_view name)
    {
        std::string_view v = trimSpace(attr(e, std::string(name).c_str()));
        const std::string_view style = attr(e, "style");
        for (std::size_t k = style.find(name); k != std::string_view::npos; k = style.find(name, k + 1)) {
            const std::string_view rest = trimSpace(style.substr(k + name.size()));
            if ((k == 0 || style[k - 1] == ';' || style[k - 1] == ' ') && !rest.empty() && rest[0] == ':')
                v = trimSpace(rest.substr(1, rest.find(';') == std::string_view::npos ? rest.npos : rest.find(';') - 1));
        }
        return v;
    }

    /// filter="url(#id)" on `e`: a Filter item with the primitives of that <filter>. False when `e` has none, or
    /// when the filter has a primitive or an input that this engine does not have (`e` is drawn without the filter).
    /// `hidden` is set when the url has no <filter>.
    /// The primitives: feGaussianBlur, feOffset, feFlood, feColorMatrix, feComposite, feMerge, feBlend, feDropShadow,
    /// feMorphology, feComponentTransfer. The inputs: SourceGraphic, SourceAlpha, the results of primitives.
    bool filter(const Element& e, const Matrix& m, const State& state, bool& hidden)
    {
        const Element* f = referenced(e, "filter", "filter");
        if (!f) {
            // (A filter that is not there: the element does not show.)
            hidden = property(e, "filter").substr(0, 4) == "url(";
            return false;
        }
        DisplayList scratch;
        float b[4] = {0, 0, 0, 0};
        const bool boxed = Painter(root_, scratch, nullptr, platform_).measureRoot(0, 0, 100, 100, e, true, b) && b[2] > 0 && b[3] > 0;
        const bool areaInBox = trimSpace(attr(*f, "filterUnits")) != "userSpaceOnUse";
        const bool lengthsInBox = trimSpace(attr(*f, "primitiveUnits")) == "objectBoundingBox";
        if (!boxed && (areaInBox || lengthsInBox))
            return false;
        // The area of the filter: -10%, -10%, 120%, 120% of the box when nothing else is given.
        auto side = [&](const char* name, float fraction, float box, float viewport) {
            return areaInBox ? length(attr(*f, name), 1, fraction) * box : length(attr(*f, name), viewport, fraction * viewport);
        };
        const float area[4] = {(areaInBox ? b[0] : 0) + side("x", -0.1f, b[2], viewportW_), (areaInBox ? b[1] : 0) + side("y", -0.1f, b[3], viewportH_),
                               side("width", 1.2f, b[2], viewportW_), side("height", 1.2f, b[3], viewportH_)};
        if (area[2] <= 0 || area[3] <= 0)
            return false;
        // A rectangle of the user space in the coordinates of the list (the box around it).
        auto place = [&](const float r[4], float& x, float& y, float& w, float& h) {
            float l = 1e30f, t = 1e30f, rr = -1e30f, bb = -1e30f;
            for (const float px : {r[0], r[0] + r[2]})
                for (const float py : {r[1], r[1] + r[3]}) {
                    const float qx = m.a * px + m.c * py + m.e, qy = m.b * px + m.d * py + m.f;
                    l = std::min(l, qx), t = std::min(t, qy), rr = std::max(rr, qx), bb = std::max(bb, qy);
                }
            x = l, y = t, w = rr - l, h = bb - t;
        };
        // The lengths of the primitives are in the user space; the list has the lengths after the matrix.
        const float unitX = lengthsInBox ? b[2] : 1, unitY = lengthsInBox ? b[3] : 1;
        const float scaleX = std::hypot(m.a, m.b) * unitX, scaleY = std::hypot(m.c, m.d) * unitY;
        DisplayFilter out;
        out.linear = property(*f, "color-interpolation-filters") != "sRGB";
        std::vector<std::string> names;
        bool known = true;
        float reach = 0;
        for (const Node* n = f->firstChild(); n && known; n = n->nextSibling()) {
            const Element* c = toElement(n);
            if (!c || c->ns() != Namespace::Svg)
                continue;
            const std::string_view tag = c->localName().view();
            if (tag == "title" || tag == "desc" || tag == "metadata" || tag == "animate" || tag == "set")
                continue;
            const std::size_t self = out.primitives.size();
            auto input = [&](std::string_view name) -> std::int32_t {
                name = trimSpace(name);
                if (name.empty())
                    return self == 0 ? DisplayFilter::kSource : std::int32_t(self - 1);
                if (name == "SourceGraphic")
                    return DisplayFilter::kSource;
                if (name == "SourceAlpha")
                    return DisplayFilter::kSourceAlpha;
                for (std::size_t i = self; i-- > 0;)
                    if (names[i] == name)
                        return std::int32_t(i);
                known = false;  // (BackgroundImage, FillPaint, StrokePaint, or no such result)
                return DisplayFilter::kSource;
            };
            // Up to `max` numbers of an attribute; the count.
            auto numbers = [&](const Element& from, const char* name, float* v, int max) {
                Scanner s(attr(from, name));
                int count = 0;
                while (count < max && s.number(v[count]))
                    ++count;
                return count;
            };
            auto color = [&](const char* colorName, const char* opacityName) {
                std::vector<css::Token> tokens;
                std::deque<std::string> storage;
                css::tokenize(property(*c, colorName), tokens, storage);
                css::Color col = css::Color::rgb(0, 0, 0);
                bool current = false;
                if (!tokens.empty() && css::parseColor(tokens.data(), tokens.size(), col, &current) && current)
                    col = state.color;
                float opacity = 1;
                Scanner so(property(*c, opacityName));
                if (so.number(opacity) && so.p < so.end && *so.p == '%')
                    opacity /= 100;
                return alpha(RGBA{col.r, col.g, col.b, col.a}, opacity);
            };
            DisplayFilter::Primitive p;
            p.in = input(attr(*c, "in"));
            if (tag == "feGaussianBlur" || tag == "feDropShadow") {
                p.type = tag == "feGaussianBlur" ? DisplayFilter::Type::Blur : DisplayFilter::Type::DropShadow;
                float d[2] = {tag == "feDropShadow" ? 2.f : 0.f, 0};
                if (numbers(*c, "stdDeviation", d, 2) < 2)
                    d[1] = d[0];
                p.v[0] = std::max(0.f, d[0]) * scaleX;
                p.v[1] = std::max(0.f, d[1]) * scaleY;
                reach += 3 * std::max(p.v[0], p.v[1]) + 1;
                if (tag == "feDropShadow") {
                    float dx = 2, dy = 2;
                    numbers(*c, "dx", &dx, 1);
                    numbers(*c, "dy", &dy, 1);
                    dx *= unitX, dy *= unitY;
                    p.v[2] = m.a * dx + m.c * dy;
                    p.v[3] = m.b * dx + m.d * dy;
                    p.color = color("flood-color", "flood-opacity");
                    reach += std::max(std::abs(p.v[2]), std::abs(p.v[3]));
                }
            } else if (tag == "feOffset") {
                p.type = DisplayFilter::Type::Offset;
                float dx = 0, dy = 0;
                numbers(*c, "dx", &dx, 1);
                numbers(*c, "dy", &dy, 1);
                dx *= unitX, dy *= unitY;
                p.v[0] = m.a * dx + m.c * dy;
                p.v[1] = m.b * dx + m.d * dy;
                reach += std::max(std::abs(p.v[0]), std::abs(p.v[1]));
            } else if (tag == "feFlood") {
                p.type = DisplayFilter::Type::Flood;
                p.color = color("flood-color", "flood-opacity");
            } else if (tag == "feColorMatrix") {
                p.type = DisplayFilter::Type::ColorMatrix;
                const std::string_view type = trimSpace(attr(*c, "type"));
                float v[20] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
                float one = type == "saturate" ? 1.f : 0.f;
                const bool given = !trimSpace(attr(*c, "values")).empty();
                if (type == "saturate" || type == "hueRotate") {
                    numbers(*c, "values", &one, 1);
                    // (The matrices of the specification.)
                    const float s = type == "saturate" ? one : 0, a = one * 3.14159265f / 180;
                    const float co = type == "saturate" ? 0 : std::cos(a), si = type == "saturate" ? 0 : std::sin(a);
                    const float sat[9] = {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f + 0.285f * s,
                                          0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s};
                    const float hue[9] = {0.213f + co * 0.787f - si * 0.213f, 0.715f - co * 0.715f - si * 0.715f, 0.072f - co * 0.072f + si * 0.928f,
                                          0.213f - co * 0.213f + si * 0.143f, 0.715f + co * 0.285f + si * 0.140f, 0.072f - co * 0.072f - si * 0.283f,
                                          0.213f - co * 0.213f - si * 0.787f, 0.715f - co * 0.715f + si * 0.715f, 0.072f + co * 0.928f + si * 0.072f};
                    const float* k = type == "saturate" ? sat : hue;
                    for (int r = 0; r < 3; ++r)
                        for (int col = 0; col < 3; ++col)
                            v[r * 5 + col] = k[r * 3 + col];
                } else if (type == "luminanceToAlpha") {
                    const float l[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.2125f, 0.7154f, 0.0721f, 0, 0};
                    std::copy(l, l + 20, v);
                } else if (given) {
                    float values[20];
                    if (numbers(*c, "values", values, 20) == 20)
                        std::copy(values, values + 20, v);
                }
                std::copy(v, v + 20, p.v);
            } else if (tag == "feComposite" || tag == "feBlend") {
                p.in2 = input(attr(*c, "in2"));
                if (tag == "feComposite") {
                    p.type = DisplayFilter::Type::Composite;
                    const std::string_view op = trimSpace(attr(*c, "operator"));
                    p.mode = op == "in" ? 1 : op == "out" ? 2 : op == "atop" ? 3 : op == "xor" ? 4 : op == "arithmetic" ? 5 : 0;
                    numbers(*c, "k1", &p.v[0], 1);
                    numbers(*c, "k2", &p.v[1], 1);
                    numbers(*c, "k3", &p.v[2], 1);
                    numbers(*c, "k4", &p.v[3], 1);
                } else {
                    p.type = DisplayFilter::Type::Blend;
                    const std::string_view mode = trimSpace(attr(*c, "mode"));
                    known = known && (mode.empty() || mode == "normal" || mode == "multiply" || mode == "screen" || mode == "darken" || mode == "lighten");
                    p.mode = mode == "multiply" ? 1 : mode == "screen" ? 2 : mode == "darken" ? 3 : mode == "lighten" ? 4 : 0;
                }
            } else if (tag == "feMerge") {
                p.type = DisplayFilter::Type::Merge;
                p.begin = std::uint32_t(out.values.size());
                for (const Node* k = c->firstChild(); k; k = k->nextSibling())
                    if (const Element* node = toElement(k); node && isSvg(*node, "feMergeNode"))
                        out.values.push_back(float(input(attr(*node, "in"))));
                p.count = std::uint32_t(out.values.size()) - p.begin;
            } else if (tag == "feMorphology") {
                p.type = DisplayFilter::Type::Morphology;
                p.mode = trimSpace(attr(*c, "operator")) == "dilate" ? 1 : 0;
                float r[2] = {0, 0};
                if (numbers(*c, "radius", r, 2) < 2)
                    r[1] = r[0];
                p.v[0] = std::max(0.f, r[0]) * scaleX;
                p.v[1] = std::max(0.f, r[1]) * scaleY;
                reach += std::max(p.v[0], p.v[1]) + 1;
            } else if (tag == "feComponentTransfer") {
                p.type = DisplayFilter::Type::Transfer;
                p.begin = std::uint32_t(out.values.size());
                for (const char* channel : {"feFuncR", "feFuncG", "feFuncB", "feFuncA"}) {
                    const Element* fn = nullptr;
                    for (const Node* k = c->firstChild(); k; k = k->nextSibling())
                        if (const Element* node = toElement(k); node && isSvg(*node, channel))
                            fn = node;  // (the last one counts)
                    const std::string_view type = fn ? trimSpace(attr(*fn, "type")) : std::string_view();
                    if (type == "table" || type == "discrete") {
                        std::vector<float> table(256);
                        table.resize(std::size_t(numbers(*fn, "tableValues", table.data(), 256)));
                        out.values.push_back(type == "table" ? 1.f : 2.f);
                        out.values.push_back(float(table.size()));
                        out.values.insert(out.values.end(), table.begin(), table.end());
                    } else if (type == "linear") {
                        float slope = 1, intercept = 0;
                        numbers(*fn, "slope", &slope, 1);
                        numbers(*fn, "intercept", &intercept, 1);
                        out.values.insert(out.values.end(), {3.f, 2.f, slope, intercept});
                    } else if (type == "gamma") {
                        float amplitude = 1, exponent = 1, offset = 0;
                        numbers(*fn, "amplitude", &amplitude, 1);
                        numbers(*fn, "exponent", &exponent, 1);
                        numbers(*fn, "offset", &offset, 1);
                        out.values.insert(out.values.end(), {4.f, 3.f, amplitude, exponent, offset});
                    } else {
                        out.values.insert(out.values.end(), {0.f, 0.f});
                    }
                }
                p.count = std::uint32_t(out.values.size()) - p.begin;
            } else {
                known = false;  // (feImage, feTile, feTurbulence, the lights, ...)
            }
            // The area of the primitive, when it gives one: a side it does not give is that of the filter's area.
            const char* sides[4] = {"x", "y", "width", "height"};
            float sub[4] = {area[0], area[1], area[2], area[3]};
            for (int i = 0; i < 4; ++i) {
                const std::string_view v = trimSpace(attr(*c, sides[i]));
                if (v.empty())
                    continue;
                p.bounded = true;
                const float box = i % 2 ? b[3] : b[2], viewport = i % 2 ? viewportH_ : viewportW_;
                sub[i] = lengthsInBox ? (i < 2 ? b[i] : 0) + length(v, 1, 0) * box : length(v, viewport, 0);
            }
            if (p.bounded)
                place(sub, p.x, p.y, p.w, p.h);
            names.emplace_back(trimSpace(attr(*c, "result")));
            out.primitives.push_back(p);
        }
        if (!known || out.primitives.empty())
            return false;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Filter;
        place(area, item.x, item.y, item.w, item.h);
        item.spread = reach;
        item.index = std::uint32_t(out_.filters.size());
        out_.filters.push_back(std::move(out));
        out_.items.push_back(item);
        return true;
    }

    /// mask="url(#id)" on `e`: a Mask item, then the items that draw that <mask>. False when `e` has none.
    bool mask(const Element& e, const Matrix& m, int depth)
    {
        const Element* k = referenced(e, "mask", "mask");
        if (!k || masking_ >= 2)
            return false;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Mask;
        const std::string_view style = attr(*k, "style");
        item.inset = trimSpace(attr(*k, "mask-type")) == "alpha" ||
                     (style.find("mask-type") != std::string_view::npos && style.find("alpha") != std::string_view::npos);
        const std::size_t at = out_.items.size();
        out_.items.push_back(item);
        // The bounding box of the element in its user space.
        DisplayList scratch;
        float b[4] = {0, 0, 0, 0};
        const bool boxed = Painter(root_, scratch, nullptr, platform_).measureRoot(0, 0, 100, 100, e, true, b) && b[2] > 0 && b[3] > 0;
        const bool areaInBox = trimSpace(attr(*k, "maskUnits")) != "userSpaceOnUse";
        const bool contentInBox = trimSpace(attr(*k, "maskContentUnits")) == "objectBoundingBox";
        if (boxed || (!areaInBox && !contentInBox)) {
            // The area of the mask clips it: -10%, -10%, 120%, 120% of the box when nothing else is given.
            auto len = [&](const char* name, float fraction, float box, float viewport) {
                return areaInBox ? length(attr(*k, name), 1, fraction) * box : length(attr(*k, name), viewport, fraction * viewport);
            };
            const float x = (areaInBox ? b[0] : 0) + len("x", -0.1f, b[2], viewportW_), y = (areaInBox ? b[1] : 0) + len("y", -0.1f, b[3], viewportH_);
            const float w = len("width", 1.2f, b[2], viewportW_), h = len("height", 1.2f, b[3], viewportH_);
            PathBuilder p(out_, m);
            p.move(x, y);
            p.line(x + w, y);
            p.line(x + w, y + h);
            p.line(x, y + h);
            p.close();
            p.bounds(out_.items[at].x, out_.items[at].y, out_.items[at].w, out_.items[at].h);
            p.item(DisplayPath(), DisplayItem::Kind::ClipPath);
            State base;
            base.svg = k->style ? *k->style->svg : SvgStyle::initial();
            base.color = k->style ? k->style->color : css::Color();
            ++masking_;
            children(*k, contentInBox ? m * translate(b[0], b[1]) * scaling(b[2], b[3]) : m, base, !k->style, depth);
            --masking_;
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
        out_.items[at].index = std::uint32_t(out_.items.size() - at - 1);
        return true;
    }

    /// clip-path="url(#id)" on `e`: a ClipPath item with the shapes of that <clipPath>. False when `e` has none.
    bool clip(const Element& e, const Matrix& m, const State& state, int depth)
    {
        const Element* c = referenced(e, "clip-path", "clipPath");
        if (!c)
            return false;
        clipTo(*c, &e, m, state, depth);
        return true;
    }

    /// A ClipPath item with the shapes of `clip`, for `e` (null: `m` has the box already).
    void clipTo(const Element& clip, const Element* e, const Matrix& m, const State& state, int depth)
    {
        const Element* c = &clip;
        Matrix cm = m;
        bool empty = false;
        if (e && trimSpace(attr(*c, "clipPathUnits")) == "objectBoundingBox") {
            // The unit square is the bounding box of the element.
            DisplayList scratch;
            float b[4];
            if (Painter(root_, scratch, nullptr, platform_).measureRoot(0, 0, 100, 100, *e, true, b))
                cm = cm * translate(b[0], b[1]) * scaling(b[2], b[3]);
            else
                empty = true;
        }
        if (const std::string_view t = attr(*c, "transform"); !t.empty())
            cm = cm * parseTransform(t);
        DisplayPath path;
        path.verbBegin = std::uint32_t(out_.pathVerbs.size());
        path.pointBegin = std::uint32_t(out_.pathPoints.size());
        if (!empty) {
            // The shapes add their geometry and no item.
            clipping_ = true;
            children(*c, cm, state, true, depth);
            clipping_ = false;
        }
        path.verbCount = std::uint32_t(out_.pathVerbs.size()) - path.verbBegin;
        path.evenOdd = trimSpace(attr(*c, "clip-rule")) == "evenodd";
        for (Node* n = c->firstChild(); n && !path.evenOdd; n = n->nextSibling())
            if (const Element* s = toElement(n))
                path.evenOdd = trimSpace(attr(*s, "clip-rule")) == "evenodd";
        out_.paths.push_back(path);
        DisplayItem item;
        item.kind = DisplayItem::Kind::ClipPath;
        item.index = std::uint32_t(out_.paths.size() - 1);
        out_.items.push_back(item);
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
        // A point in the copy is on the <use> element.
        const Element* const outer = owner_;
        if (!owner_)
            owner_ = &e;
        if (isSvg(*target, "symbol")) {
            std::string_view w = attr(e, "width"), h = attr(e, "height");
            nested(*target, e, m, state, true, depth, w.empty() ? attr(*target, "width") : w,
                   h.empty() ? attr(*target, "height") : h);
        } else {
            const Matrix moved =
                m * translate(length(attr(e, "x"), viewportW_, 0), length(attr(e, "y"), viewportH_, 0));
            element(*target, moved, state, true, depth);
        }
        owner_ = outer;
    }

    // ---------------------------------------------------------------------------------------------- text ---

    /// A piece of text in one font: `size` bytes of Text::chars from `begin`, at x (start) and y (baseline).
    struct Run
    {
        std::size_t begin = 0, size = 0;
        platform::Font* font = nullptr;
        const ComputedStyle* style = nullptr;
        RGBA color;
        float x = 0, y = 0, width = 0;
        const Element* element = nullptr;  // the <text> or <tspan> that has the text
    };

    /// A <text> element while it is laid out. A chunk is the text from one absolute position to the next:
    /// text-anchor moves a chunk as a whole.
    struct Text
    {
        Matrix m;
        bool direct = true;  // the matrix only moves: the items take the offset, without a Transform item
        float x = 0, y = 0;  // the pen
        float chunkX = 0;
        std::uint8_t anchor = 0;
        bool space = true;  // the last character was a space, or there is none yet: a space here collapses
        std::string chars;
        std::vector<Run> runs;  // of the chunk
        float px = 0, py = 0;   // the hit test point in user space
        const Element* hit = nullptr;
    };

    void text(const Element& e, const Matrix& m, const State& state)
    {
        if (!platform_ || !e.style)
            return;
        Text t;
        t.m = m;
        t.direct = m.a == 1 && m.b == 0 && m.c == 0 && m.d == 1;
        if (hitTesting_) {
            const float det = m.a * m.d - m.b * m.c;
            if (det == 0)
                return;
            const float dx = point_[0] - m.e, dy = point_[1] - m.f;
            t.px = (m.d * dx - m.c * dy) / det;
            t.py = (m.a * dy - m.b * dx) / det;
        } else if (!t.direct) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Transform;
            const float values[6] = {m.a, m.b, m.c, m.d, m.e, m.f};
            std::copy(values, values + 6, item.m);
            out_.items.push_back(item);
        }
        span(e, state, t, 0);
        flush(t, true);
        if (t.hit)
            hit_ = owner_ ? owner_ : t.hit;
        if (!hitTesting_ && !t.direct) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
    }

    /// The text of a <text>, <tspan> or <a> element and of the elements in it.
    void span(const Element& e, const State& state, Text& t, int depth)
    {
        if (!e.style || depth > kMaxDepth)
            return;
        // The first value of x, y, dx and dy (a list gives one for each character: the others are left out).
        auto len = [&](const char* name, float reference) {
            Scanner s(trimSpace(attr(e, name)));
            float v;
            if (!s.number(v))
                return 0.f;
            const std::string_view unit(s.p, std::size_t(s.end - s.p));
            if (unit.substr(0, 2) == "em")
                return v * e.style->fontSize;
            return unit.substr(0, 1) == "%" ? v * reference / 100 : v;
        };
        const bool hasX = !attr(e, "x").empty(), hasY = !attr(e, "y").empty();
        const bool chunk = depth == 0 || hasX || hasY;
        if (chunk) {
            flush(t, false);
            if (depth == 0 || hasX)
                t.x = len("x", viewportW_);
            if (depth == 0 || hasY)
                t.y = len("y", viewportH_);
            t.anchor = state.svg.textAnchor;
        }
        t.x += len("dx", viewportW_);
        t.y += len("dy", viewportH_);
        if (chunk)
            t.chunkX = t.x;
        platform::Font* font = fontFor(*e.style, *platform_);
        if (!font)
            return;
        for (Node* n = e.firstChild(); n; n = n->nextSibling()) {
            if (const Element* c = toElement(n)) {
                const bool onPath = isSvg(*c, "textPath");
                if (!onPath && !isSvg(*c, "tspan") && !isSvg(*c, "a"))
                    continue;
                State inner;
                float opacity;
                if (!stateOf(*c, state, false, inner, opacity))
                    continue;
                if (onPath)
                    textPath(*c, inner, t);
                else
                    span(*c, inner, t, depth + 1);
                continue;
            }
            if (!n->isText())
                continue;
            Run r;
            r.begin = t.chars.size();
            for (const char ch : static_cast<const CharacterData*>(n)->data()) {
                if (ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\f') {
                    if (!t.space)
                        t.chars += ' ';
                    t.space = true;
                } else {
                    t.chars += ch;
                    t.space = false;
                }
            }
            r.size = t.chars.size() - r.begin;
            if (r.size == 0)
                continue;
            r.font = font;
            r.style = e.style;
            r.element = &e;
            r.width = measureText(*font, std::string_view(t.chars).substr(r.begin, r.size), *e.style);
            r.x = t.x;
            const platform::FontMetrics& metrics = font->metrics;
            const float shifts[] = {0, metrics.xHeight / 2, (metrics.ascent - metrics.descent) / 2, metrics.ascent * 0.8f,
                                    metrics.ascent, -metrics.descent};
            r.y = t.y + shifts[std::min<int>(state.svg.dominantBaseline, 5)];
            if (e.style->visibility == Visibility::Visible) {
                r.color = paintColor(state.svg.fill, state, state.svg.fillOpacity);
                RGBA first;
                if (state.svg.fill.kind == SvgPaint::Url && stops(state.svg.fill.url, state, first, nullptr))
                    r.color = alpha(first, state.svg.fillOpacity);  // a gradient fill: the first stop's color
                if (color_)
                    r.color = alpha(*color_, r.color.a / 255.f);
            }
            t.x += r.width;
            t.runs.push_back(r);
        }
    }

    /// A <textPath>: its text (that of the <tspan> and <a> elements in it too) along the <path> of its href. Each
    /// character has its middle on the path and is turned as the path goes there; a character off the path is not
    /// drawn. startOffset (a length, or a percentage of the path) and text-anchor move the text along the path.
    void textPath(const Element& e, const State& state, Text& t)
    {
        flush(t, false);
        std::string_view href = trimSpace(attr(e, "href"));
        if (href.empty())
            href = trimSpace(attr(e, "xlink:href"));
        if (!e.style || href.size() < 2 || href[0] != '#')
            return;
        const Element* path = byId(href.substr(1));
        platform::Font* font = fontFor(*e.style, *platform_);
        if (!path || !isSvg(*path, "path") || !font)
            return;
        // The path as lines in the user space of the text; `at` is the length of the path before the line.
        struct Piece
        {
            float x0, y0, x1, y1, at;
        };
        std::vector<Piece> pieces;
        float total = 0;
        {
            PathBuilder p(out_, parseTransform(attr(*path, "transform")));
            parsePathData(attr(*path, "d"), p);
            p.flatten([&](float x0, float y0, float x1, float y1) {
                const float d = std::hypot(x1 - x0, y1 - y0);
                if (d > 0) {
                    pieces.push_back(Piece{x0, y0, x1, y1, total});
                    total += d;
                }
            });
            p.discard();
        }
        if (pieces.empty())
            return;
        // The text: runs of one style (the <textPath>, or a <tspan> or an <a> in it).
        struct Part
        {
            std::size_t end;  // in `chars`
            platform::Font* font;
            const ComputedStyle* style;
            const Element* element;
            RGBA color;
            float shift;  // of the baseline
        };
        std::string chars;
        std::vector<Part> parts;
        bool space = true;
        const std::function<void(const Element&, const State&, int)> collect = [&](const Element& owner, const State& st, int depth) {
            platform::Font* f = depth == 0 ? font : fontFor(*owner.style, *platform_);
            if (!f || depth > kMaxDepth)
                return;
            for (const Node* n = owner.firstChild(); n; n = n->nextSibling()) {
                if (const Element* c = toElement(n)) {
                    State inner;
                    float opacity;
                    if ((isSvg(*c, "tspan") || isSvg(*c, "a")) && c->style && stateOf(*c, st, false, inner, opacity))
                        collect(*c, inner, depth + 1);
                    continue;
                }
                if (!n->isText())
                    continue;
                for (const char ch : static_cast<const CharacterData*>(n)->data()) {
                    const bool white = ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\f';
                    if (!white || !space)
                        chars += white ? ' ' : ch;
                    space = white;
                }
                if (!parts.empty() && parts.back().end == chars.size())
                    continue;
                Part part{chars.size(), f, owner.style, &owner, RGBA{0, 0, 0, 0}, 0};
                const platform::FontMetrics& metrics = f->metrics;
                const float shifts[] = {0, metrics.xHeight / 2, (metrics.ascent - metrics.descent) / 2, metrics.ascent * 0.8f,
                                        metrics.ascent, -metrics.descent};
                part.shift = shifts[std::min<int>(st.svg.dominantBaseline, 5)];
                if (owner.style->visibility == Visibility::Visible) {
                    part.color = paintColor(st.svg.fill, st, st.svg.fillOpacity);
                    RGBA first;
                    if (st.svg.fill.kind == SvgPaint::Url && stops(st.svg.fill.url, st, first, nullptr))
                        part.color = alpha(first, st.svg.fillOpacity);
                    if (color_)
                        part.color = alpha(*color_, part.color.a / 255.f);
                }
                parts.push_back(part);
            }
        };
        collect(e, state, 0);
        if (space && !chars.empty())
            chars.pop_back();  // (the space at the end of the text does not count)
        if (chars.empty())
            return;
        // The place of each character (a UTF-8 sequence) on the line of the text: as in Safari, each has its own
        // advance (no kerning between the characters).
        struct Glyph
        {
            std::size_t begin, size;
            const Part* part;
            float x, advance;
        };
        std::vector<Glyph> glyphs;
        float width = 0;
        for (std::size_t i = 0, p = 0; i < chars.size();) {
            std::size_t size = 1;
            while (i + size < chars.size() && (std::uint8_t(chars[i + size]) & 0xC0) == 0x80)
                ++size;
            while (p + 1 < parts.size() && parts[p].end <= i)
                ++p;
            const float advance = measureText(*parts[p].font, std::string_view(chars).substr(i, size), *parts[p].style);
            glyphs.push_back(Glyph{i, size, &parts[p], width, advance});
            width += advance;
            i += size;
        }
        float start = 0;
        if (Scanner s(trimSpace(attr(e, "startOffset"))); s.number(start) && s.p < s.end && *s.p == '%')
            start = start * total / 100;
        start += state.svg.textAnchor == 1 ? -width / 2 : state.svg.textAnchor == 2 ? -width : 0;
        for (const Glyph& g : glyphs) {
            const float advance = g.advance, middle = start + g.x + advance / 2;
            if (middle < 0 || middle > total)
                continue;
            const Piece& piece = *std::prev(std::upper_bound(pieces.begin(), pieces.end(), middle,
                                                             [](float v, const Piece& p) { return v < p.at; }));
            const float length = std::hypot(piece.x1 - piece.x0, piece.y1 - piece.y0);
            const float ux = (piece.x1 - piece.x0) / length, uy = (piece.y1 - piece.y0) / length;
            // The space of the character: its middle on the baseline is the point of the path, x goes along the path.
            const Matrix local{ux, uy, -uy, ux, piece.x0 + ux * (middle - piece.at), piece.y0 + uy * (middle - piece.at)};
            const Part& part = *g.part;
            const float top = part.shift - part.font->metrics.ascent, bottom = part.shift + part.font->metrics.descent;
            if (measure_) {
                if (inside_)
                    addBounds(-advance / 2, top, advance / 2, bottom, t.m * local);
                else if (part.element == measure_ || &e == measure_)
                    addBounds(-advance / 2, top, advance / 2, bottom, measureLocal_ ? local : t.m * local);
                continue;
            }
            if (hitTesting_) {
                const float dx = t.px - local.e, dy = t.py - local.f;
                const float along = dx * ux + dy * uy, across = dy * ux - dx * uy;
                if (!part.style->pointerEventsNone && std::abs(along) <= advance / 2 && across >= top && across < bottom)
                    t.hit = part.element;
                continue;
            }
            if (part.color.a == 0 || chars[g.begin] == ' ')
                continue;
            const Matrix m = t.direct ? translate(t.m.e, t.m.f) * local : local;
            DisplayItem turn;
            turn.kind = DisplayItem::Kind::Transform;
            const float values[6] = {m.a, m.b, m.c, m.d, m.e, m.f};
            std::copy(values, values + 6, turn.m);
            out_.items.push_back(turn);
            DisplayItem item;
            item.kind = DisplayItem::Kind::Text;
            item.font = part.font;
            item.x = -advance / 2;
            item.y = part.shift;
            item.color = part.color;
            item.textOffset = std::uint32_t(out_.text.size());
            item.textLength = std::uint32_t(g.size);
            out_.text.append(chars, g.begin, g.size);
            out_.items.push_back(item);
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
        // The text after the path goes on from the end of the path.
        t.x = t.chunkX = pieces.back().x1;
        t.y = pieces.back().y1;
    }

    /// Place the chunk as its text-anchor says, and draw it (or test the point against it).
    void flush(Text& t, bool last)
    {
        if (t.runs.empty())
            return;
        if (Run& r = t.runs.back(); last && t.space && r.begin + r.size == t.chars.size()) {
            // The space at the end of the text does not count.
            --r.size;
            const float width = r.size ? measureText(*r.font, std::string_view(t.chars).substr(r.begin, r.size), *r.style) : 0;
            t.x -= r.width - width;
            r.width = width;
        }
        const float width = t.x - t.chunkX;
        const float shift = t.anchor == 1 ? -width / 2 : t.anchor == 2 ? -width : 0;
        for (const Run& r : t.runs) {
            const float x = r.x + shift;
            if (measure_) {
                if (inside_)
                    addBounds(x, r.y - r.font->metrics.ascent, x + r.width, r.y + r.font->metrics.descent, t.m);
                else if (r.element == measure_)
                    addBounds(x, r.y - r.font->metrics.ascent, x + r.width, r.y + r.font->metrics.descent,
                              measureLocal_ ? Matrix{} : t.m);
                continue;
            }
            if (hitTesting_) {
                if (!r.style->pointerEventsNone && t.px >= x && t.px < x + r.width && t.py >= r.y - r.font->metrics.ascent &&
                    t.py < r.y + r.font->metrics.descent)
                    t.hit = r.element;
                continue;
            }
            if (r.color.a == 0 || r.size == 0)
                continue;
            DisplayItem item;
            item.kind = DisplayItem::Kind::Text;
            item.font = r.font;
            item.x = t.direct ? t.m.e + x : x;
            item.y = t.direct ? t.m.f + r.y : r.y;
            item.color = r.color;
            item.letterSpacing = r.style->letterSpacing;
            item.wordSpacing = r.style->wordSpacing;
            item.textOffset = std::uint32_t(out_.text.size());
            item.textLength = std::uint32_t(r.size);
            out_.text.append(t.chars, r.begin, r.size);
            out_.items.push_back(item);
        }
        t.runs.clear();
        t.chars.clear();
        t.chunkX = t.x;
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
        // Markers go on the vertices of paths and lines.
        const Element* markers[3] = {nullptr, nullptr, nullptr};
        std::vector<Vertex> vertices;
        if (!hitTesting_ && !clipping_ && !color_ && (tag == "path" || tag == "line" || tag == "polyline" || tag == "polygon")) {
            markers[0] = markerOf(e, "marker-start");
            markers[1] = markerOf(e, "marker-mid");
            markers[2] = markerOf(e, "marker-end");
            if (markers[0] || markers[1] || markers[2])
                p.vertices = &vertices;
        }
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
        // vector-effect: non-scaling-stroke keeps the stroke's width in CSS px.
        const bool fixed = (e.style && e.style->nonScalingStroke) || trimSpace(attr(e, "vector-effect")) == "non-scaling-stroke";
        const float strokeScale = fixed ? 1 : m.scale();
        const float strokeWidth = state.svg.strokeWidthPercent ? state.svg.strokeWidth * diagonal / 100 : state.svg.strokeWidth;
        if (clipping_)
            return;  // (the geometry stays, for the clip path)
        if (measure_) {
            float bx, by, bw, bh;
            p.bounds(bx, by, bw, bh);
            if (inside_ && !p.empty())
                addBounds(bx, by, bx + bw, by + bh, Matrix{});
            p.discard();
            return;
        }
        if (hitTesting_) {
            // pointer-events: visiblePainted: the fill and the stroke that have a paint, a transparent one too.
            const float half = std::max(strokeWidth * strokeScale / 2, 1.f);
            if (!(e.style && e.style->pointerEventsNone) &&
                ((state.svg.fill.kind != SvgPaint::None && p.contains(point_[0], point_[1], state.svg.fillEvenOdd)) ||
                 (state.svg.stroke.kind != SvgPaint::None && strokeWidth > 0 && p.onStroke(point_[0], point_[1], half))))
                hit_ = owner_ ? owner_ : &e;
            p.discard();
            return;
        }
        // A fill that is a <pattern>: its tiles, clipped to the shape, under the stroke.
        const Element* pattern = !color_ && state.svg.fill.kind == SvgPaint::Url && state.svg.fill.url ? byId(state.svg.fill.url) : nullptr;
        const bool patterned = pattern && isSvg(*pattern, "pattern") && !p.empty() && patternDepth_ < 2;
        if (patterned) {
            DisplayPath area;
            area.evenOdd = state.svg.fillEvenOdd;
            p.item(area, DisplayItem::Kind::ClipPath);
            const bool layer = state.svg.fillOpacity < 1;
            DisplayItem item;
            if (layer) {
                item.kind = DisplayItem::Kind::Opacity;
                item.alpha = state.svg.fillOpacity;
                out_.items.push_back(item);
            }
            ++patternDepth_;
            tiles(*pattern, e, m);
            --patternDepth_;
            item = DisplayItem();
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
            if (layer)
                out_.items.push_back(item);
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
        path.strokeWidth = strokeWidth * strokeScale;
        path.dashCount = state.svg.dashCount;
        for (int i = 0; i < path.dashCount; ++i)
            path.dashes[i] = state.svg.dashes[i] * strokeScale;
        path.dashOffset = state.svg.dashOffset * strokeScale;
        path.evenOdd = state.svg.fillEvenOdd;
        path.lineCap = state.svg.lineCap;
        path.lineJoin = state.svg.lineJoin;
        if (!patterned)
            p.finish(path);
        else if (path.stroke.a != 0 && path.strokeWidth > 0)
            p.item(path, DisplayItem::Kind::Path);  // (the points stay: the clip of the tiles has them)
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            const Vertex& v = vertices[i];
            const int which = i == 0 ? 0 : i + 1 == vertices.size() ? 2 : 1;
            if (!markers[which] || ++uses_ > kMaxUses)
                continue;
            // The direction: out of the first vertex, into the last, between the two at the others.
            const float in = std::atan2(v.inY, v.inX), out = std::atan2(v.outY, v.outX);
            float angle = which == 0 ? out : which == 2 ? in : in + std::remainder(out - in, 2 * kPi) / 2;
            if ((v.inX == 0 && v.inY == 0) || (v.outX == 0 && v.outY == 0))
                angle = v.inX == 0 && v.inY == 0 ? out : in;
            marker(*markers[which], m, state, v.x, v.y, angle, which == 0, strokeWidth);
        }
    }

    /// The tiles of `pattern` that cover the shape `e` (the caller clips to the shape).
    void tiles(const Element& pattern, const Element& e, const Matrix& m)
    {
        // The bounding box of the shape in its user space.
        DisplayList scratch;
        float b[4];
        if (!Painter(root_, scratch, nullptr, platform_).measureRoot(0, 0, 100, 100, e, true, b) || b[2] <= 0 || b[3] <= 0)
            return;
        // The first tile: fractions of the box, or user units.
        const bool boxUnits = trimSpace(attr(pattern, "patternUnits")) != "userSpaceOnUse";
        const float x = boxUnits ? b[0] + length(attr(pattern, "x"), 1, 0) * b[2] : length(attr(pattern, "x"), viewportW_, 0);
        const float y = boxUnits ? b[1] + length(attr(pattern, "y"), 1, 0) * b[3] : length(attr(pattern, "y"), viewportH_, 0);
        const float tw = boxUnits ? length(attr(pattern, "width"), 1, 0) * b[2] : length(attr(pattern, "width"), viewportW_, 0);
        const float th = boxUnits ? length(attr(pattern, "height"), 1, 0) * b[3] : length(attr(pattern, "height"), viewportH_, 0);
        if (tw <= 0 || th <= 0)
            return;
        const Matrix pt = parseTransform(attr(pattern, "patternTransform"));
        const float det = pt.a * pt.d - pt.b * pt.c;
        if (det == 0)
            return;
        // The tiles that cover the box: its corners in the space of the pattern.
        float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
        for (int corner = 0; corner < 4; ++corner) {
            const float ux = b[0] + (corner & 1 ? b[2] : 0) - pt.e, uy = b[1] + (corner & 2 ? b[3] : 0) - pt.f;
            const float px = (pt.d * ux - pt.c * uy) / det, py = (pt.a * uy - pt.b * ux) / det;
            minX = std::min(minX, px), maxX = std::max(maxX, px);
            minY = std::min(minY, py), maxY = std::max(maxY, py);
        }
        const int i0 = int(std::floor((minX - x) / tw)), i1 = int(std::ceil((maxX - x) / tw));
        const int j0 = int(std::floor((minY - y) / th)), j1 = int(std::ceil((maxY - y) / th));
        if (double(i1 - i0) * double(j1 - j0) > 2500)
            return;  // (too many tiles to draw one by one)
        float vb[4];
        const bool box = viewBox(pattern, vb);
        const Matrix content = box ? fitViewBox(vb, attr(pattern, "preserveAspectRatio"), 0, 0, tw, th)
                               : trimSpace(attr(pattern, "patternContentUnits")) == "objectBoundingBox" ? scaling(b[2], b[3])
                                                                                                          : Matrix{};
        // (The content takes its paint from the pattern, not from the shape.)
        State base;
        base.svg = pattern.style ? *pattern.style->svg : SvgStyle::initial();
        base.color = pattern.style ? pattern.style->color : css::Color();
        const float savedW = viewportW_, savedH = viewportH_;
        if (box) {
            viewportW_ = vb[2];
            viewportH_ = vb[3];
        }
        for (int j = j0; j < j1; ++j)
            for (int i = i0; i < i1; ++i) {
                const Matrix place = m * pt * translate(x + float(i) * tw, y + float(j) * th);
                // A tile clips its content.
                PathBuilder p(out_, place);
                p.move(0, 0);
                p.line(tw, 0);
                p.line(tw, th);
                p.line(0, th);
                p.close();
                p.item(DisplayPath(), DisplayItem::Kind::ClipPath);
                children(pattern, place * content, base, !pattern.style, 0);
                DisplayItem item;
                item.kind = DisplayItem::Kind::Restore;
                out_.items.push_back(item);
            }
        viewportW_ = savedW;
        viewportH_ = savedH;
    }

    /// The <marker> that the property `name` of `e` names (it inherits): the attribute, or the style attribute.
    const Element* markerOf(const Element& e, std::string_view name)
    {
        for (const Element* a = &e; a && a->ns() == Namespace::Svg; a = toElement(a->parent())) {
            std::string_view v = trimSpace(attr(*a, name));
            const std::string_view style = attr(*a, "style");
            for (const std::string_view key : {name, std::string_view("marker")}) {
                if (!v.empty())
                    break;
                std::size_t k = style.find(key);
                // ("marker" alone, not the start of "marker-end".)
                while (k != std::string_view::npos && k + key.size() < style.size() && style[k + key.size()] == '-')
                    k = style.find(key, k + 1);
                if (k == std::string_view::npos)
                    continue;
                v = style.substr(k + key.size());
                v = trimSpace(v.substr(0, v.find(';')));
                v = !v.empty() && v[0] == ':' ? trimSpace(v.substr(1)) : std::string_view();
            }
            if (v.empty())
                continue;
            if (v.substr(0, 4) != "url(" || v.back() != ')')
                return nullptr;  // (none)
            v = trimSpace(v.substr(4, v.size() - 5));
            if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0])
                v = v.substr(1, v.size() - 2);
            const Element* found = v.size() >= 2 && v[0] == '#' ? byId(v.substr(1)) : nullptr;
            return found && isSvg(*found, "marker") ? found : nullptr;
        }
        return nullptr;
    }

    /// One <marker> at the vertex x, y of a shape, turned to `angle` (radians) when its orient is auto.
    void marker(const Element& e, const Matrix& m, const State& state, float x, float y, float angle, bool start, float strokeWidth)
    {
        const float mw = attr(e, "markerWidth").empty() ? 3 : length(attr(e, "markerWidth"), viewportW_, 3);
        const float mh = attr(e, "markerHeight").empty() ? 3 : length(attr(e, "markerHeight"), viewportH_, 3);
        if (mw <= 0 || mh <= 0)
            return;
        const std::string_view orient = trimSpace(attr(e, "orient"));
        float turn = 0;
        if (orient == "auto") {
            turn = angle;
        } else if (orient == "auto-start-reverse") {
            turn = start ? angle + kPi : angle;
        } else {
            Scanner s(orient);
            float degrees = 0;
            if (s.number(degrees))
                turn = degrees * kPi / 180;
        }
        const float cs = std::cos(turn), sn = std::sin(turn);
        const float unit = trimSpace(attr(e, "markerUnits")) == "userSpaceOnUse" ? 1 : strokeWidth;
        float vb[4];
        const bool box = viewBox(e, vb);
        const Matrix fit = box ? fitViewBox(vb, attr(e, "preserveAspectRatio"), 0, 0, mw, mh) : Matrix{};
        // The reference point of the marker goes on the vertex.
        const float rx = length(attr(e, "refX"), box ? vb[2] : mw, 0), ry = length(attr(e, "refY"), box ? vb[3] : mh, 0);
        const float px = fit.a * rx + fit.c * ry + fit.e, py = fit.b * rx + fit.d * ry + fit.f;
        const Matrix place = m * translate(x, y) * Matrix{cs, sn, -sn, cs, 0, 0} * scaling(unit, unit) * translate(-px, -py);
        const std::string_view overflow = trimSpace(attr(e, "overflow"));
        const bool clips = overflow != "visible" && overflow != "auto" && attr(e, "style").find("overflow") == std::string_view::npos;
        if (clips) {
            // The viewport of the marker clips (it can be turned: a path).
            PathBuilder p(out_, place);
            p.move(0, 0);
            p.line(mw, 0);
            p.line(mw, mh);
            p.line(0, mh);
            p.close();
            DisplayPath path;
            path.verbBegin = std::uint32_t(out_.pathVerbs.size()) - 5;
            path.verbCount = 5;
            path.pointBegin = std::uint32_t(out_.pathPoints.size()) - 8;
            out_.paths.push_back(path);
            DisplayItem item;
            item.kind = DisplayItem::Kind::ClipPath;
            item.index = std::uint32_t(out_.paths.size() - 1);
            out_.items.push_back(item);
        }
        // (The content takes its paint from the marker, not from the shape.)
        State base;
        base.svg = e.style ? *e.style->svg : SvgStyle::initial();
        base.color = e.style ? e.style->color : state.color;
        const float savedW = viewportW_, savedH = viewportH_;
        viewportW_ = box ? vb[2] : mw;
        viewportH_ = box ? vb[3] : mh;
        children(e, place * fit, base, !e.style, 0);
        viewportW_ = savedW;
        viewportH_ = savedH;
        if (clips) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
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

    /// Add the rectangle x0, y0, x1, y1 under `m` to the measured bounds.
    void addBounds(float x0, float y0, float x1, float y1, const Matrix& m)
    {
        const float corners[4][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}};
        for (const auto& c : corners) {
            const float x = m.a * c[0] + m.c * c[1] + m.e, y = m.b * c[0] + m.d * c[1] + m.f;
            bounds_[0] = measured_ ? std::min(bounds_[0], x) : x;
            bounds_[1] = measured_ ? std::min(bounds_[1], y) : y;
            bounds_[2] = measured_ ? std::max(bounds_[2], x) : x;
            bounds_[3] = measured_ ? std::max(bounds_[3], y) : y;
            measured_ = true;
        }
    }

    const Element& root_;
    DisplayList& out_;
    const RGBA* color_;  // the one color of a mask
    platform::Platform* platform_;  // for the fonts of text; without one, text is not drawn
    bool hitTesting_ = false;
    bool clipping_ = false;  // the shapes of a <clipPath> are being collected
    float point_[2] = {0, 0};
    const Element* hit_ = nullptr;
    const Element* owner_ = nullptr;  // the outermost <use> whose copy is being drawn
    const Element* measure_ = nullptr;  // the element whose bounds measureRoot takes
    bool measureLocal_ = false;
    int inside_ = 0;  // > 0 in the measured element
    bool measured_ = false;
    float bounds_[4] = {0, 0, 0, 0};
    float viewportW_ = 300, viewportH_ = 150;
    int uses_ = 0;
    int masking_ = 0;       // masks in masks: a guard against a mask that masks itself
    int patternDepth_ = 0;  // patterns in patterns: a guard against a pattern that fills itself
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
    mutable std::shared_ptr<platform::Image> pixels;  ///< see raster()
};

}  // namespace

void paint(const Element& root, float x, float y, float w, float h, DisplayList& out, const RGBA* color,
           platform::Platform* platform, const std::function<std::shared_ptr<platform::Image>(const char* url)>* images)
{
    Painter painter(root, out, color, platform);
    painter.images = images;
    painter.paintRoot(x, y, w, h);
}

const Element* hitTest(const Element& root, float x, float y, float w, float h, float px, float py,
                       platform::Platform& platform)
{
    DisplayList scratch;
    return Painter(root, scratch, nullptr, &platform).hitRoot(x, y, w, h, px, py);
}

bool bounds(const Element& root, float x, float y, float w, float h, const Element& element, bool local,
            platform::Platform& platform, float out[4])
{
    DisplayList scratch;
    return Painter(root, scratch, nullptr, &platform).measureRoot(x, y, w, h, element, local, out);
}

#if WEBKIT_WITH_CLIP_PATH
bool clipPath(const ClipShape& shape, const Element* element, const float box[4], const float area[4], DisplayList& out)
{
    const float x = area[0], y = area[1], w = area[2], h = area[3];
    const Length* v = shape.lengths;
    if (shape.type == ClipShape::Url) {
        const Element* c = element ? element->document().getElementById(shape.text) : nullptr;
        if (!c || !isSvg(*c, "clipPath"))
            return false;
        Painter(*c, out, nullptr, nullptr).clipBox(*c, box);
        return true;
    }
    PathBuilder p(out, translate(x, y));
    // An ellipse with a corner of each curve at the sides.
    const auto rounded = [&](float l, float t, float r, float b, const float (&rx)[4], const float (&ry)[4]) {
        p.move(l + rx[0], t);
        p.line(r - rx[1], t);
        p.arc(rx[1], ry[1], 0, false, true, r, t + ry[1]);
        p.line(r, b - ry[2]);
        p.arc(rx[2], ry[2], 0, false, true, r - rx[2], b);
        p.line(l + rx[3], b);
        p.arc(rx[3], ry[3], 0, false, true, l, b - ry[3]);
        p.line(l, t + ry[0]);
        p.arc(rx[0], ry[0], 0, false, true, l + rx[0], t);
        p.close();
    };
    switch (shape.type) {
    case ClipShape::Circle:
    case ClipShape::Ellipse: {
        const bool circle = shape.type == ClipShape::Circle;
        const float cx = v[circle ? 1 : 2].resolve(w), cy = v[circle ? 2 : 3].resolve(h);
        const float nearX = std::min(std::abs(cx), std::abs(w - cx)), nearY = std::min(std::abs(cy), std::abs(h - cy));
        const float farX = std::max(std::abs(cx), std::abs(w - cx)), farY = std::max(std::abs(cy), std::abs(h - cy));
        float rx, ry;
        if (circle)
            rx = ry = v[0].kind == Length::Auto ? std::min(nearX, nearY) : v[0].kind == Length::None ? std::max(farX, farY) : v[0].resolve(std::sqrt((w * w + h * h) / 2));
        else
            rx = v[0].kind == Length::Auto ? nearX : v[0].kind == Length::None ? farX : v[0].resolve(w), ry = v[1].kind == Length::Auto ? nearY : v[1].kind == Length::None ? farY : v[1].resolve(h);
        if (rx > 0 && ry > 0)
            rounded(cx - rx, cy - ry, cx + rx, cy + ry, {rx, rx, rx, rx}, {ry, ry, ry, ry});
        break;
    }
    case ClipShape::Polygon:
        for (int i = 0; i + 1 < shape.count; i += 2) {
            const float px = v[i].resolve(w), py = v[i + 1].resolve(h);
            i ? p.line(px, py) : p.move(px, py);
        }
        p.close();
        break;
    case ClipShape::Path: parsePathData(shape.text, p); break;
    default: {
        // inset(), or only a box: that one has the corners of the element.
        float side[4] = {0, 0, 0, 0}, rx[4] = {0, 0, 0, 0}, ry[4] = {0, 0, 0, 0};
        if (shape.type == ClipShape::Inset) {
            for (int i = 0; i < 4; ++i)
                side[i] = v[i].resolve(i % 2 ? w : h);
            // Insets that meet: the area is empty, at a place between them.
            for (int i = 0; i < 2; ++i)
                if (const float sum = side[i] + side[i + 2], room = i ? w : h; sum > room && sum > 0)
                    side[i] *= room / sum, side[i + 2] *= room / sum;
            for (int i = 0; i < 4; ++i)
                rx[i] = std::max(0.f, v[4 + i].resolve(w)), ry[i] = std::max(0.f, v[8 + i].resolve(h));
        } else if (element && element->style) {
            const float grow[4] = {box[0] - x, box[1] - y, x + w - box[0] - box[2], y + h - box[1] - box[3]};
            for (int i = 0; i < 4; ++i) {
                const float r = std::max(0.f, element->style->radius[i].resolve(std::min(box[2], box[3])));
                rx[i] = r > 0 ? std::max(0.f, r + grow[i == 1 || i == 2 ? 2 : 0]) : 0;
                ry[i] = r > 0 ? std::max(0.f, r + grow[i >= 2 ? 3 : 1]) : 0;
            }
        }
        const float l = side[3], t = side[0], r = w - side[1], b = h - side[2];
        float f = 1;
        const auto fit = [&](float sum, float room) { f = sum > room && sum > 0 ? std::min(f, std::max(0.f, room) / sum) : f; };
        fit(rx[0] + rx[1], r - l), fit(rx[2] + rx[3], r - l), fit(ry[0] + ry[3], b - t), fit(ry[1] + ry[2], b - t);
        for (int i = 0; i < 4; ++i)
            rx[i] *= f, ry[i] *= f;
        if (r > l && b > t)
            rounded(l, t, r, b, rx, ry);
    }
    }
    p.item(DisplayPath(), DisplayItem::Kind::ClipPath);
    out.paths.back().evenOdd = shape.evenOdd;
    return true;
}

bool clipPathHas(const DisplayList& list, float x, float y)
{
    const DisplayPath& path = list.paths.back();
    return PathBuilder(const_cast<DisplayList&>(list), path).contains(x, y, path.evenOdd);
}
#endif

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

std::shared_ptr<platform::Image> raster(const platform::Image& image, platform::Platform& platform)
{
    const auto* svg = dynamic_cast<const SvgImage*>(&image);
    if (!svg || svg->pixels)
        return svg ? svg->pixels : nullptr;
    const int w = svg->width, h = svg->height;
    const std::unique_ptr<platform::Canvas> canvas = w <= 8192 && h <= 8192 ? platform.createCanvas(w, h) : nullptr;
    if (!canvas)
        return nullptr;
    DisplayList list;
    list.width = float(w), list.height = float(h);
    paint(*svg->root, 0, 0, float(w), float(h), list, nullptr, &platform);
    std::vector<std::uint8_t> pixels(std::size_t(w) * std::size_t(h) * 4);
    if (!platform.renderInto(list, pixels.data(), w, h, std::size_t(w) * 4, 1, {}))
        return nullptr;
    // (The canvas takes R, G, B, A without the alpha in the colors.)
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        std::uint8_t* p = &pixels[i];
        std::swap(p[0], p[2]);
        if (p[3] && p[3] != 255)
            for (int k = 0; k < 3; ++k)
                p[k] = std::uint8_t(std::min(255, (p[k] * 255 + p[3] / 2) / p[3]));
    }
    canvas->write(0, 0, w, h, pixels.data());
    return svg->pixels = canvas->snapshot();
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
