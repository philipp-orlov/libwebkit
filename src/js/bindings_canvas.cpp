// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The 2D context of <canvas>: CanvasRenderingContext2D, CanvasGradient, CanvasPattern, Path2D and TextMetrics. The
// state and the paths are kept here; the platform's Canvas draws the pixels. Without one (the headless platform), a
// context keeps its state and draws nothing.

#include <algorithm>
#include <cmath>
#include <deque>

#ifdef WEBKIT_WITH_ZIP
#include <zip/zip.hpp>
#endif

#include "base/string.hpp"
#include "css/tokenizer.hpp"
#include "css/values.hpp"
#include "dom/rare.hpp"
#include "js/bindings_internal.hpp"
#include "net/public_suffix.hpp"
#include "page/fingerprint.hpp"
#include "page/image_resource.hpp"
#include "svg/svg.hpp"
#include "webkit/platform.hpp"

namespace webkit {

using platform::CanvasColor;
using platform::CanvasPaint;
using platform::CanvasPath;
using platform::Matrix2D;

namespace {

const char kContextKey = 0;
const char kGradientKey = 0;
const char kPatternKey = 0;
const char kPathKey = 0;

constexpr double kPi = 3.14159265358979323846;

const char* const kAligns[] = {"start", "end", "left", "right", "center"};
const char* const kBaselines[] = {"alphabetic", "top", "hanging", "middle", "ideographic", "bottom"};
const char* const kCaps[] = {"butt", "round", "square"};
const char* const kJoins[] = {"miter", "round", "bevel"};
const char* const kDirections[] = {"inherit", "ltr", "rtl"};
const char* const kQualities[] = {"low", "medium", "high"};

/// The index of `name` in `names`, or -1.
template <std::size_t N>
int indexOf(const char* const (&names)[N], std::string_view name)
{
    for (std::size_t i = 0; i < N; ++i)
        if (name == names[i])
            return int(i);
    return -1;
}

/// m after n: the point goes through n first.
Matrix2D concat(const Matrix2D& m, const Matrix2D& n)
{
    return {m.a * n.a + m.c * n.b, m.b * n.a + m.d * n.b, m.a * n.c + m.c * n.d,
            m.b * n.c + m.d * n.d, m.a * n.e + m.c * n.f + m.e, m.b * n.e + m.d * n.f + m.f};
}

bool invert(const Matrix2D& m, Matrix2D& out)
{
    const double det = double(m.a) * m.d - double(m.b) * m.c;
    if (det == 0 || !std::isfinite(det))
        return false;
    out.a = float(m.d / det);
    out.b = float(-m.b / det);
    out.c = float(-m.c / det);
    out.d = float(m.a / det);
    out.e = float((double(m.c) * m.f - double(m.d) * m.e) / det);
    out.f = float((double(m.b) * m.e - double(m.a) * m.f) / det);
    return true;
}

bool identity(const Matrix2D& m)
{
    return m.a == 1 && m.b == 0 && m.c == 0 && m.d == 1 && m.e == 0 && m.f == 0;
}

void map(const Matrix2D& m, float x, float y, float& ox, float& oy)
{
    ox = m.a * x + m.c * y + m.e;
    oy = m.b * x + m.d * y + m.f;
}

/// The points of a path through m.
CanvasPath transformed(const CanvasPath& p, const Matrix2D& m)
{
    CanvasPath out;
    out.verbs = p.verbs;
    out.points.resize(p.points.size());
    for (std::size_t i = 0; i + 1 < p.points.size(); i += 2)
        map(m, p.points[i], p.points[i + 1], out.points[i], out.points[i + 1]);
    return out;
}

/// A path being made: the context's (in canvas pixels: each call maps its points through the transform of that time)
/// or a Path2D's (in its own units: the transform is the identity).
struct PathMaker
{
    CanvasPath path;
    float startX = 0, startY = 0, x = 0, y = 0;  ///< the first point of the subpath and the pen, in the path's units
    bool open = false;                           ///< the subpath has its first point

    void clear()
    {
        path.verbs.clear();
        path.points.clear();
        open = false;
    }
    void add(std::uint8_t verb, const Matrix2D& m, std::initializer_list<float> points)
    {
        path.verbs.push_back(verb);
        for (auto it = points.begin(); it != points.end(); it += 2) {
            float px, py;
            map(m, it[0], it[1], px, py);
            path.points.push_back(px);
            path.points.push_back(py);
            x = px;
            y = py;
        }
    }
    void moveTo(const Matrix2D& m, float ux, float uy)
    {
        add(CanvasPath::Move, m, {ux, uy});
        startX = x;
        startY = y;
        open = true;
    }
    void lineTo(const Matrix2D& m, float ux, float uy)
    {
        if (!open)
            moveTo(m, ux, uy);
        else
            add(CanvasPath::Line, m, {ux, uy});
    }
    void quadTo(const Matrix2D& m, float cx, float cy, float ux, float uy)
    {
        if (!open)
            moveTo(m, cx, cy);
        add(CanvasPath::Quad, m, {cx, cy, ux, uy});
    }
    void cubicTo(const Matrix2D& m, float c1x, float c1y, float c2x, float c2y, float ux, float uy)
    {
        if (!open)
            moveTo(m, c1x, c1y);
        add(CanvasPath::Cubic, m, {c1x, c1y, c2x, c2y, ux, uy});
    }
    void close()
    {
        if (!open)
            return;
        path.verbs.push_back(CanvasPath::Close);
        x = startX;
        y = startY;
    }
    /// The pen in the units of the calls (through the inverse of m).
    void pen(const Matrix2D& m, float& ux, float& uy) const
    {
        Matrix2D inverse;
        if (invert(m, inverse))
            map(inverse, x, y, ux, uy);
        else {
            ux = x;
            uy = y;
        }
    }

    /// An arc of an ellipse, from angle a0 to a1, as cubic curves. A line goes to its start first.
    void ellipse(const Matrix2D& m, double cx, double cy, double rx, double ry, double rotation, double a0, double a1, bool ccw)
    {
        const double tau = 2 * kPi;
        double sweep = a1 - a0;
        if (!ccw) {
            if (sweep >= tau)
                sweep = tau;
            else if ((sweep = std::fmod(sweep, tau)) < 0)
                sweep += tau;
        } else {
            if (sweep <= -tau)
                sweep = -tau;
            else if ((sweep = std::fmod(sweep, tau)) > 0)
                sweep -= tau;
        }
        const double cr = std::cos(rotation), sr = std::sin(rotation);
        auto at = [&](double u, double v, float& px, float& py) {  // a point of the unit circle on the ellipse
            px = float(cx + cr * rx * u - sr * ry * v);
            py = float(cy + sr * rx * u + cr * ry * v);
        };
        float sx, sy;
        at(std::cos(a0), std::sin(a0), sx, sy);
        lineTo(m, sx, sy);
        const int segments = int(std::ceil(std::abs(sweep) / (kPi / 2) - 1e-9));
        if (segments <= 0)
            return;
        const double step = sweep / segments, k = 4.0 / 3 * std::tan(step / 4);
        double t = a0;
        for (int i = 0; i < segments; ++i) {
            const double c1 = std::cos(t), s1 = std::sin(t), c2 = std::cos(t + step), s2 = std::sin(t + step);
            float ax, ay, bx, by, ex, ey;
            at(c1 - k * s1, s1 + k * c1, ax, ay);
            at(c2 + k * s2, s2 - k * c2, bx, by);
            at(c2, s2, ex, ey);
            add(CanvasPath::Cubic, m, {ax, ay, bx, by, ex, ey});
            t += step;
        }
    }

    void arcTo(const Matrix2D& m, float x1, float y1, float x2, float y2, float r)
    {
        if (!open)
            moveTo(m, x1, y1);
        float x0, y0;
        pen(m, x0, y0);
        const double ax = x0 - x1, ay = y0 - y1, bx = x2 - x1, by = y2 - y1;
        const double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
        const double cross = ax * by - ay * bx;
        if (la == 0 || lb == 0 || r == 0 || std::abs(cross) < 1e-9 * la * lb) {
            lineTo(m, x1, y1);
            return;
        }
        const double ux = ax / la, uy = ay / la, vx = bx / lb, vy = by / lb;
        const double angle = std::acos(std::clamp(ux * vx + uy * vy, -1.0, 1.0));  // between the two lines
        const double tangent = r / std::tan(angle / 2);
        const double t1x = x1 + ux * tangent, t1y = y1 + uy * tangent, t2x = x1 + vx * tangent, t2y = y1 + vy * tangent;
        const double hx = ux + vx, hy = uy + vy, hl = std::hypot(hx, hy);
        const double d = r / std::sin(angle / 2);
        const double cx = x1 + hx / hl * d, cy = y1 + hy / hl * d;
        const double a0 = std::atan2(t1y - cy, t1x - cx);
        double delta = std::atan2(t2y - cy, t2x - cx) - a0;
        while (delta > kPi)
            delta -= 2 * kPi;
        while (delta <= -kPi)
            delta += 2 * kPi;
        ellipse(m, cx, cy, r, r, 0, a0, a0 + delta, delta < 0);
    }

    void rect(const Matrix2D& m, float rx, float ry, float w, float h)
    {
        moveTo(m, rx, ry);
        lineTo(m, rx + w, ry);
        lineTo(m, rx + w, ry + h);
        lineTo(m, rx, ry + h);
        close();
        moveTo(m, rx, ry);
    }

    /// radii: top left, top right, bottom right, bottom left.
    void roundRect(const Matrix2D& m, float rx, float ry, float w, float h, float radii[4])
    {
        if (w < 0) {
            rx += w;
            w = -w;
        }
        if (h < 0) {
            ry += h;
            h = -h;
        }
        float scale = 1;
        auto fit = [&](float side, float a, float b) {
            if (a + b > side && a + b > 0)
                scale = std::min(scale, side / (a + b));
        };
        fit(w, radii[0], radii[1]);
        fit(w, radii[3], radii[2]);
        fit(h, radii[0], radii[3]);
        fit(h, radii[1], radii[2]);
        const float tl = radii[0] * scale, tr = radii[1] * scale, br = radii[2] * scale, bl = radii[3] * scale;
        moveTo(m, rx + tl, ry);
        lineTo(m, rx + w - tr, ry);
        if (tr > 0)
            ellipse(m, rx + w - tr, ry + tr, tr, tr, 0, -kPi / 2, 0, false);
        lineTo(m, rx + w, ry + h - br);
        if (br > 0)
            ellipse(m, rx + w - br, ry + h - br, br, br, 0, 0, kPi / 2, false);
        lineTo(m, rx + bl, ry + h);
        if (bl > 0)
            ellipse(m, rx + bl, ry + h - bl, bl, bl, 0, kPi / 2, kPi, false);
        lineTo(m, rx, ry + tl);
        if (tl > 0)
            ellipse(m, rx + tl, ry + tl, tl, tl, 0, kPi, 1.5 * kPi, false);
        close();
        moveTo(m, rx, ry);
    }

    /// Another path's points through m, after these.
    void append(const CanvasPath& other, const Matrix2D& m)
    {
        const CanvasPath p = transformed(other, m);
        path.verbs.insert(path.verbs.end(), p.verbs.begin(), p.verbs.end());
        path.points.insert(path.points.end(), p.points.begin(), p.points.end());
        if (p.points.size() >= 2) {
            x = p.points[p.points.size() - 2];
            y = p.points.back();
            open = true;
        }
    }
};

/// Whether x, y is inside the path (each subpath closed), by the nonzero or the even-odd rule.
bool contains(const CanvasPath& p, float px, float py, bool evenOdd)
{
    int winding = 0;
    float cx = 0, cy = 0, sx = 0, sy = 0;
    auto edge = [&](float x0, float y0, float x1, float y1) {
        if ((y0 <= py) != (y1 <= py)) {
            const float t = (py - y0) / (y1 - y0);
            if (x0 + t * (x1 - x0) > px)
                winding += y1 > y0 ? 1 : -1;
        }
    };
    std::size_t k = 0;
    const std::size_t n = p.points.size();
    for (std::uint8_t verb : p.verbs) {
        const std::size_t need = verb == CanvasPath::Close ? 0 : verb == CanvasPath::Quad ? 4 : verb == CanvasPath::Cubic ? 6 : 2;
        if (k + need > n)
            break;
        const float* q = p.points.data() + k;
        switch (verb) {
        case CanvasPath::Move:
            edge(cx, cy, sx, sy);
            cx = sx = q[0];
            cy = sy = q[1];
            break;
        case CanvasPath::Line:
            edge(cx, cy, q[0], q[1]);
            cx = q[0];
            cy = q[1];
            break;
        case CanvasPath::Quad:
        case CanvasPath::Cubic: {
            // Flattened into 16 lines.
            float lx = cx, ly = cy;
            for (int i = 1; i <= 16; ++i) {
                const float t = float(i) / 16, u = 1 - t;
                float x, y;
                if (verb == CanvasPath::Quad) {
                    x = u * u * cx + 2 * u * t * q[0] + t * t * q[2];
                    y = u * u * cy + 2 * u * t * q[1] + t * t * q[3];
                } else {
                    x = u * u * u * cx + 3 * u * u * t * q[0] + 3 * u * t * t * q[2] + t * t * t * q[4];
                    y = u * u * u * cy + 3 * u * u * t * q[1] + 3 * u * t * t * q[3] + t * t * t * q[5];
                }
                edge(lx, ly, x, y);
                lx = x;
                ly = y;
            }
            cx = lx;
            cy = ly;
            break;
        }
        case CanvasPath::Close:
            edge(cx, cy, sx, sy);
            cx = sx;
            cy = sy;
            break;
        }
        k += need;
    }
    edge(cx, cy, sx, sy);
    return evenOdd ? (winding & 1) != 0 : winding != 0;
}

std::shared_ptr<CanvasPaint> colorPaint(CanvasColor c)
{
    auto p = std::make_shared<CanvasPaint>();
    p->color = c;
    return p;
}

bool parseCanvasColor(std::string_view text, CanvasColor& out)
{
    std::vector<css::Token> tokens;
    std::deque<std::string> storage;
    css::tokenize(text, tokens, storage);
    while (!tokens.empty() && tokens.back().type == css::TokenType::Whitespace)
        tokens.pop_back();
    while (!tokens.empty() && tokens.front().type == css::TokenType::Whitespace)
        tokens.erase(tokens.begin());
    css::Color c;
    bool current = false;
    if (tokens.empty() || !css::parseColor(tokens.data(), tokens.size(), c, &current))
        return false;
    if (current)
        c = css::Color::rgb(0, 0, 0);
    out = CanvasColor{c.r, c.g, c.b, c.a};
    return true;
}

/// A color as the context gives it back: #rrggbb when opaque, rgba() when not.
std::string colorText(CanvasColor c)
{
    if (c.a == 255) {
        static const char kHex[] = "0123456789abcdef";
        std::string out = "#";
        for (std::uint8_t v : {c.r, c.g, c.b}) {
            out += kHex[v >> 4];
            out += kHex[v & 15];
        }
        return out;
    }
    // The alpha with two decimals when they give the same byte back, else three (as browsers write it).
    double alpha = std::round(c.a / 2.55) / 100;
    if (int(std::lround(alpha * 255)) != c.a)
        alpha = std::round(c.a / 0.255) / 1000;
    return "rgba(" + std::to_string(c.r) + ", " + std::to_string(c.g) + ", " + std::to_string(c.b) + ", " + formatNumber(alpha) + ")";
}

/// The CSS font shorthand as the context takes it: [style] [variant] [weight] [stretch] size[/line-height] family.
bool parseFont(std::string_view text, platform::FontDescription& out, std::string& normalized)
{
    std::vector<std::string_view> words;
    std::size_t k = 0;
    while (k < text.size()) {
        while (k < text.size() && text[k] == ' ')
            ++k;
        if (k >= text.size())
            break;
        std::size_t start = k;
        while (k < text.size() && text[k] != ' ')
            ++k;
        words.push_back(text.substr(start, k - start));
        // The family list is the rest once the size came.
        const std::string_view w = words.back();
        if (!w.empty() && (std::isdigit(static_cast<unsigned char>(w[0])) || w[0] == '.'))
            break;
    }
    if (words.empty())
        return false;
    platform::FontDescription d;
    d.family.clear();
    bool sized = false;
    for (std::size_t i = 0; i + 1 < words.size(); ++i) {
        const std::string w = asciiLower(words[i]);
        if (w == "italic" || w == "oblique")
            d.italic = true;
        else if (w == "bold" || w == "bolder")
            d.weight = 700;
        else if (w == "lighter")
            d.weight = 300;
        else if (w.size() == 3 && std::isdigit(static_cast<unsigned char>(w[0])) && w.substr(1) == "00")
            d.weight = (w[0] - '0') * 100;
        else if (w != "normal" && w != "small-caps" && w.find("condensed") == std::string::npos && w.find("expanded") == std::string::npos)
            return false;
    }
    // The size, with a line height after a slash.
    std::string_view size = words.back();
    if (const std::size_t slash = size.find('/'); slash != std::string_view::npos)
        size = size.substr(0, slash);
    std::size_t unitAt = 0;
    while (unitAt < size.size() && (std::isdigit(static_cast<unsigned char>(size[unitAt])) || size[unitAt] == '.'))
        ++unitAt;
    double value = 0;
    if (unitAt == 0 || !parseHtmlFloat(size.substr(0, unitAt), value) || value < 0)
        return false;
    const std::string unit = asciiLower(size.substr(unitAt));
    if (unit == "px")
        d.size = float(value);
    else if (unit == "pt")
        d.size = float(value * 4 / 3);
    else if (unit == "em" || unit == "rem")
        d.size = float(value * 10);
    else if (unit == "%")
        d.size = float(value / 10);
    else
        return false;
    sized = true;
    // A line height given apart ("12px / 1.5 Arial") is left out.
    std::string_view rest = text.substr(std::min(k, text.size()));
    while (!rest.empty() && rest.front() == ' ')
        rest.remove_prefix(1);
    if (!rest.empty() && rest.front() == '/') {
        rest.remove_prefix(1);
        while (!rest.empty() && rest.front() == ' ')
            rest.remove_prefix(1);
        const std::size_t space = rest.find(' ');
        rest = space == std::string_view::npos ? std::string_view() : rest.substr(space + 1);
    }
    while (!rest.empty() && rest.back() == ' ')
        rest.remove_suffix(1);
    if (!sized || rest.empty())
        return false;
    d.family = std::string(rest);
    out = d;
    normalized.clear();
    if (d.italic)
        normalized += "italic ";
    if (d.weight != 400)
        normalized += d.weight == 700 ? "bold " : std::to_string(d.weight) + " ";
    normalized += formatNumber(d.size) + "px " + d.family;
    return true;
}

/// PNG of RGBA pixels (no premultiplied alpha), or nothing without a deflater.
std::string encodePng(int width, int height, const std::vector<std::uint8_t>& rgba)
{
#ifdef WEBKIT_WITH_ZIP
    std::string raw;
    raw.reserve(std::size_t(height) * (std::size_t(width) * 4 + 1));
    for (int y = 0; y < height; ++y) {
        raw += '\0';  // no filter
        raw.append(reinterpret_cast<const char*>(rgba.data()) + std::size_t(y) * std::size_t(width) * 4, std::size_t(width) * 4);
    }
    std::string compressed;
    const zip::Status status = zip::deflate(zip::Format::Zlib, raw, compressed);
    if (status != zip::Status::Ok && status != zip::Status::End)
        return {};
    std::string out("\x89PNG\r\n\x1a\n", 8);
    auto u32 = [](std::string& s, std::uint32_t v) {
        for (int shift = 24; shift >= 0; shift -= 8)
            s += char((v >> shift) & 0xff);
    };
    auto chunk = [&](const char* type, const std::string& data) {
        u32(out, std::uint32_t(data.size()));
        const std::string body = std::string(type, 4) + data;
        out += body;
        u32(out, zip::crc32(body));
    };
    std::string header;
    u32(header, std::uint32_t(width));
    u32(header, std::uint32_t(height));
    header += std::string("\x08\x06\x00\x00\x00", 5);  // 8 bits, RGBA, deflate, no filter method, no interlace
    chunk("IHDR", header);
    chunk("IDAT", compressed);
    chunk("IEND", std::string());
    return out;
#else
    (void)width;
    (void)height;
    (void)rgba;
    return {};
#endif
}

std::string base64(const std::string& data)
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::uint32_t n = std::uint32_t(std::uint8_t(data[i])) << 16 |
                                (i + 1 < data.size() ? std::uint32_t(std::uint8_t(data[i + 1])) << 8 : 0) |
                                (i + 2 < data.size() ? std::uint32_t(std::uint8_t(data[i + 2])) : 0);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += i + 1 < data.size() ? kAlphabet[(n >> 6) & 63] : '=';
        out += i + 2 < data.size() ? kAlphabet[n & 63] : '=';
    }
    return out;
}

}  // namespace

/// What save() keeps and restore() gives back.
struct CanvasDrawState
{
    platform::CanvasState draw;
    platform::CanvasStroke stroke;
    std::shared_ptr<CanvasPaint> fill = colorPaint(CanvasColor{});
    std::shared_ptr<CanvasPaint> strokePaint = colorPaint(CanvasColor{});
    Value fillObject, strokeObject;  ///< the gradient or the pattern of the paint, for the getters
    std::string font = "10px sans-serif";
    platform::FontDescription fontDescription{"sans-serif", 10, 400, false};
    std::uint8_t align = 0, baseline = 0, direction = 0, quality = 0;
    std::string filter = "none";
};

/// A CanvasRenderingContext2D.
struct Canvas2D
{
    Bindings::Impl* impl = nullptr;
    std::shared_ptr<bool> alive;  ///< false once the bindings go
    Ref<Node> element;            ///< the <canvas>
    std::unique_ptr<platform::Canvas> canvas;
    int width = -1, height = -1;
    CanvasDrawState state;
    std::vector<CanvasDrawState> stack;
    PathMaker path;
    bool listed = false;  ///< in impl->dirtyCanvases
    bool tainted = false; ///< something of another origin was drawn: its pixels stay here
};

namespace {

void finalizeContext(void* p)
{
    auto* cx = static_cast<Canvas2D*>(p);
    if (*cx->alive) {
        for (auto* list : {&cx->impl->dirtyCanvases, &cx->impl->canvases})
            list->erase(std::remove(list->begin(), list->end(), cx), list->end());
    }
    delete cx;
}

struct GradientRef
{
    std::shared_ptr<CanvasPaint> paint;
    bool foreign = false;  ///< see Impl::foreignImage
};
void finalizeGradient(void* p) { delete static_cast<GradientRef*>(p); }

struct PathRef
{
    PathMaker maker;
};
void finalizePath(void* p) { delete static_cast<PathRef*>(p); }

const Matrix2D kIdentity;

}  // namespace

void Bindings::Impl::canvasChanged(Canvas2D& cx)
{
    if (cx.listed)
        return;
    cx.listed = true;
    dirtyCanvases.push_back(&cx);
    host.canvasChanged();
}

void Bindings::Impl::releaseCanvases()
{
    for (Canvas2D* cx : canvases) {
        cx->state = CanvasDrawState();
        cx->stack.clear();
    }
    canvases.clear();
}

void Bindings::updateCanvases()
{
    Impl& d = *impl_;
    for (Canvas2D* cx : d.dirtyCanvases) {
        cx->listed = false;
        ElementRare& r = static_cast<Element*>(cx->element.get())->rare();
        if (!r.image)
            r.image = std::make_shared<ImageResource>();
        r.image->image = cx->canvas ? cx->canvas->snapshot() : nullptr;
    }
    d.dirtyCanvases.clear();
#if WEBKIT_WITH_WEBGL
    d.updateWebGL();
#endif
}

std::string Bindings::Impl::canvasNoiseSite()
{
    const std::string top = host.firstParty();
    return top.empty() ? host.document().url.origin() : registrableDomain(top);
}

std::shared_ptr<platform::Image> Bindings::Impl::canvasImage(const Value& v, bool& ok)
{
    ok = true;
    foreignImage = false;
    if (Element* e = elementOf(v)) {
        if (e->hasTag(names::canvas)) {
#if WEBKIT_WITH_WEBGL
            if (WebGLContext* g = webglOf(*e))
                return webglPicture(*g);
#endif
            const Value cached = wrap(e).get("__context2d");
            auto* cx = cached.isObject() ? static_cast<Canvas2D*>(cached.nativeHandle(&kContextKey)) : nullptr;
            foreignImage = cx && cx->tainted;
            return cx && cx->canvas ? cx->canvas->snapshot() : nullptr;
        }
        if (const ElementRare* r = e->rareIfExists(); r && r->videoFrame) {
            // (A video: the frame it shows. The player of the system does not tell what its server allows.)
            const Url from = host.document().completeUrl(v.get("currentSrc").toString());
            foreignImage = from.scheme != "data" && from.scheme != "blob" && (from.origin() != host.document().url.origin() || from.origin() == "null");
            return r->videoFrame;
        }
        if (const ElementRare* r = e->rareIfExists(); r && r->image && r->image->image) {
            foreignImage = r->image->foreign;
            if (svg::imageRoot(*r->image->image))
                return svg::raster(*r->image->image, host.platform());
            return r->image->image;
        }
        return nullptr;
    }
    // An ImageBitmap: what it was made from.
    if (v.isObject())
        if (const Value source = v.get("__bitmap"); source.isObject())
            return canvasImage(source, ok);
    ok = false;
    return nullptr;
}

void Bindings::Impl::installCanvas()
{
    // The size of the bitmap follows the width and height attributes; a new size clears it and the state.
    auto sync = [this](Canvas2D& cx, bool force) {
        auto& e = *static_cast<Element*>(cx.element.get());
        long w = 300, h = 150;
        if (!parseHtmlInteger(e.attribute(names::width), w) || w < 0)
            w = 300;
        if (!parseHtmlInteger(e.attribute(names::height), h) || h < 0)
            h = 150;
        if (!force && w == cx.width && h == cx.height)
            return;
        cx.width = int(std::min(w, 1L << 20));
        cx.height = int(std::min(h, 1L << 20));
        cx.canvas = host.platform().createCanvas(cx.width, cx.height);
        cx.tainted = false;
        cx.state = CanvasDrawState();
        cx.stack.clear();
        cx.path.clear();
        canvasChanged(cx);
    };
    auto self = [this, sync](CallInfo& c) -> Canvas2D& {
        auto* cx = static_cast<Canvas2D*>(c.thisValue().nativeHandle(&kContextKey));
        if (!cx)
            throwType("Illegal invocation");
        sync(*cx, false);
        return *cx;
    };
    auto need = [this](CallInfo& c, std::size_t n, const char* name) {
        if (c.size() < n)
            throwType(std::string("Failed to execute '") + name + "': " + std::to_string(n) + " arguments required, but only " +
                      std::to_string(c.size()) + " present.");
    };
    // The first n arguments as finite numbers; false (the call does nothing) when one is not.
    auto numbers = [](CallInfo& c, std::size_t from, std::size_t n, float* out) {
        for (std::size_t i = 0; i < n; ++i) {
            const double v = c.arg(from + i).toDouble();
            if (!std::isfinite(v))
                return false;
            out[i] = float(v);
        }
        return true;
    };
    auto contextOf = [this](Element& canvas) -> Canvas2D* {
        Value cached = wrap(&canvas).get("__context2d");
        return cached.isObject() ? static_cast<Canvas2D*>(cached.nativeHandle(&kContextKey)) : nullptr;
    };
    auto imageOf = [this](const Value& v, bool& ok) { return canvasImage(v, ok); };

    // ----------------------------------------------------------------------------------------- CanvasGradient ---
    makeClass("CanvasGradient", gradientProto, Value());
    method(gradientProto, "addColorStop", [this, need](CallInfo& c) {
        need(c, 2, "addColorStop");
        auto* g = static_cast<GradientRef*>(c.thisValue().nativeHandle(&kGradientKey));
        if (!g)
            throwType("Illegal invocation");
        const double offset = c.arg(0).toDouble();
        if (!(offset >= 0 && offset <= 1))
            throwDom("IndexSizeError", "The provided value (" + formatNumber(offset) + ") is outside the range (0.0, 1.0).");
        CanvasColor color;
        if (!parseCanvasColor(c.arg(1).toString(), color))
            throwDom("SyntaxError", "The value provided ('" + c.arg(1).toString() + "') could not be parsed as a color.");
        CanvasPaint& p = *g->paint;
        // After the stops of the same offset or less: the order of the calls stays.
        std::size_t at = 0;
        while (at < p.offsets.size() && p.offsets[at] <= float(offset))
            ++at;
        p.offsets.insert(p.offsets.begin() + std::ptrdiff_t(at), float(offset));
        p.colors.insert(p.colors.begin() + std::ptrdiff_t(at), color);
        return Value::undefined();
    }, 2);

    // ------------------------------------------------------------------------------------------ CanvasPattern ---
    makeClass("CanvasPattern", patternProto, Value());
    method(patternProto, "setTransform", [](CallInfo&) { return Value::undefined(); }, 0);

    // ------------------------------------------------------------------------------------------- TextMetrics ---
    makeClass("TextMetrics", textMetricsProto, Value());

    // ------------------------------------------------------------------------------------------------ Path2D ---
    auto pathOf = [](const Value& v) { return static_cast<PathRef*>(v.nativeHandle(&kPathKey)); };
    makeClass("Path2D", path2dProto, Value(), [this, pathOf](CallInfo& c) -> Value {
        if (!c.isConstructorCall())
            throwType("Failed to construct 'Path2D': Please use the 'new' operator.");
        auto* ref = new PathRef;
        if (PathRef* other = pathOf(c.arg(0)))
            ref->maker = other->maker;
        else if (c.arg(0).isString()) {
            svg::pathData(c.arg(0).toString(), ref->maker.path.verbs, ref->maker.path.points);
            if (ref->maker.path.points.size() >= 2) {
                ref->maker.x = ref->maker.path.points[ref->maker.path.points.size() - 2];
                ref->maker.y = ref->maker.path.points.back();
                ref->maker.open = true;
            }
        }
        Value v = ctx.native(&kPathKey, ref, finalizePath, ref);
        v.setPrototype(path2dProto);
        return v;
    });
    method(path2dProto, "addPath", [this, pathOf](CallInfo& c) {
        PathRef* self = pathOf(c.thisValue());
        PathRef* other = pathOf(c.arg(0));
        if (!self || !other)
            throwType("Failed to execute 'addPath' on 'Path2D': parameter 1 is not of type 'Path2D'.");
        Matrix2D m;
        if (c.arg(1).isObject()) {
            const Value& t = c.arg(1);
            auto read = [&](const char* a, const char* b, float fallback) {
                Value v = t.get(a);
                if (v.isUndefined())
                    v = t.get(b);
                return v.isUndefined() ? fallback : float(v.toDouble());
            };
            m = Matrix2D{read("a", "m11", 1), read("b", "m12", 0), read("c", "m21", 0), read("d", "m22", 1), read("e", "m41", 0),
                         read("f", "m42", 0)};
        }
        const CanvasPath copy = other->maker.path;
        self->maker.append(copy, m);
        return Value::undefined();
    }, 1);

    // The path methods of the context and of Path2D: (maker, transform) of `this`.
    auto pathTarget = [self, pathOf](CallInfo& c, const Matrix2D*& m) -> PathMaker& {
        if (PathRef* p = pathOf(c.thisValue())) {
            m = &kIdentity;
            return p->maker;
        }
        Canvas2D& cx = self(c);
        m = &cx.state.draw.transform;
        return cx.path;
    };
    makeClass("CanvasRenderingContext2D", contextProto, Value());
    for (Value* proto : {&contextProto, &path2dProto}) {
        Value& p = *proto;
        method(p, "closePath", [pathTarget](CallInfo& c) {
            const Matrix2D* m;
            pathTarget(c, m).close();
            return Value::undefined();
        });
        method(p, "moveTo", [pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[2];
            if (numbers(c, 0, 2, v))
                path.moveTo(*m, v[0], v[1]);
            return Value::undefined();
        }, 2);
        method(p, "lineTo", [pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[2];
            if (numbers(c, 0, 2, v))
                path.lineTo(*m, v[0], v[1]);
            return Value::undefined();
        }, 2);
        method(p, "quadraticCurveTo", [pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[4];
            if (numbers(c, 0, 4, v))
                path.quadTo(*m, v[0], v[1], v[2], v[3]);
            return Value::undefined();
        }, 4);
        method(p, "bezierCurveTo", [pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[6];
            if (numbers(c, 0, 6, v))
                path.cubicTo(*m, v[0], v[1], v[2], v[3], v[4], v[5]);
            return Value::undefined();
        }, 6);
        method(p, "arcTo", [this, pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[5];
            if (!numbers(c, 0, 5, v))
                return Value::undefined();
            if (v[4] < 0)
                throwDom("IndexSizeError", "The radius provided (" + formatNumber(v[4]) + ") is negative.");
            path.arcTo(*m, v[0], v[1], v[2], v[3], v[4]);
            return Value::undefined();
        }, 5);
        method(p, "arc", [this, pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[5];
            if (!numbers(c, 0, 5, v))
                return Value::undefined();
            if (v[2] < 0)
                throwDom("IndexSizeError", "The radius provided (" + formatNumber(v[2]) + ") is negative.");
            path.ellipse(*m, v[0], v[1], v[2], v[2], 0, c.arg(3).toDouble(), c.arg(4).toDouble(), c.arg(5).toBool());
            return Value::undefined();
        }, 5);
        method(p, "ellipse", [this, pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[7];
            if (!numbers(c, 0, 7, v))
                return Value::undefined();
            if (v[2] < 0 || v[3] < 0)
                throwDom("IndexSizeError", "The radius provided is negative.");
            path.ellipse(*m, v[0], v[1], v[2], v[3], c.arg(4).toDouble(), c.arg(5).toDouble(), c.arg(6).toDouble(),
                         c.arg(7).toBool());
            return Value::undefined();
        }, 7);
        method(p, "rect", [pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[4];
            if (numbers(c, 0, 4, v))
                path.rect(*m, v[0], v[1], v[2], v[3]);
            return Value::undefined();
        }, 4);
        method(p, "roundRect", [this, pathTarget, numbers](CallInfo& c) {
            const Matrix2D* m;
            PathMaker& path = pathTarget(c, m);
            float v[4];
            if (!numbers(c, 0, 4, v))
                return Value::undefined();
            // One to four radii (a number or a point's x each), as border-radius gives them.
            std::vector<float> list;
            auto radius = [&](const Value& r) {
                const double x = r.isObject() ? r.get("x").toDouble() : r.toDouble();
                if (!std::isfinite(x))
                    return false;
                if (x < 0)
                    ctx.fail(script::ErrorCode::RangeError, "The radius provided (" + formatNumber(x) + ") is negative.");
                list.push_back(float(x));
                return true;
            };
            const Value& r = c.arg(4);
            if (r.isUndefined())
                list.push_back(0);
            else if (r.isObject() && !r.get("length").isUndefined()) {
                const std::uint32_t n = r.length();
                if (n < 1 || n > 4)
                    ctx.fail(script::ErrorCode::RangeError, std::to_string(n) + " radii provided. Between one and four radii are necessary.");
                for (std::uint32_t i = 0; i < n; ++i)
                    if (!radius(r.get(std::to_string(i))))
                        return Value::undefined();
            } else if (!radius(r)) {
                return Value::undefined();
            }
            float radii[4];
            switch (list.size()) {
            case 1: radii[0] = radii[1] = radii[2] = radii[3] = list[0]; break;
            case 2: radii[0] = radii[2] = list[0], radii[1] = radii[3] = list[1]; break;
            case 3: radii[0] = list[0], radii[1] = radii[3] = list[1], radii[2] = list[2]; break;
            default: std::copy(list.begin(), list.begin() + 4, radii);
            }
            path.roundRect(*m, v[0], v[1], v[2], v[3], radii);
            return Value::undefined();
        }, 5);
    }

    // ------------------------------------------------------------------------------- CanvasRenderingContext2D ---
    Value& p = contextProto;
    accessor(p, "canvas", [this, self](CallInfo& c) { return wrap(self(c).element.get()); });

    // A paint from a style value: a color string, a gradient or a pattern. False when the value is none of them.
    auto paintFrom = [](Canvas2D& cx, const Value& v, std::shared_ptr<CanvasPaint>& paint, Value& object) {
        if (auto* g = static_cast<GradientRef*>(v.nativeHandle(&kGradientKey))) {
            paint = g->paint;
            object = v;
            return true;
        }
        if (auto* g = static_cast<GradientRef*>(v.nativeHandle(&kPatternKey))) {
            cx.tainted = cx.tainted || g->foreign;
            paint = g->paint;
            object = v;
            return true;
        }
        CanvasColor color;
        if (v.isObject() || !parseCanvasColor(v.toString(), color))
            return false;
        paint = colorPaint(color);
        object = Value();
        return true;
    };
    accessor(p, "fillStyle", [this, self](CallInfo& c) {
        Canvas2D& cx = self(c);
        return cx.state.fillObject.isObject() ? cx.state.fillObject : str(colorText(cx.state.fill->color));
    }, [self, paintFrom](CallInfo& c) {
        Canvas2D& cx = self(c);
        paintFrom(cx, c.arg(0), cx.state.fill, cx.state.fillObject);
        return Value::undefined();
    });
    accessor(p, "strokeStyle", [this, self](CallInfo& c) {
        Canvas2D& cx = self(c);
        return cx.state.strokeObject.isObject() ? cx.state.strokeObject : str(colorText(cx.state.strokePaint->color));
    }, [self, paintFrom](CallInfo& c) {
        Canvas2D& cx = self(c);
        paintFrom(cx, c.arg(0), cx.state.strokePaint, cx.state.strokeObject);
        return Value::undefined();
    });
    // Number properties: a value that is not finite (or out of range) is left out.
    // min: 0 for any value, 1 for one above 0, 2 for one of 0 or more.
    auto numberProperty = [this, self](const char* name, auto field, int min) {
        accessor(contextProto, name, [self, field](CallInfo& c) { return Value(double(field(self(c).state))); },
                 [self, field, min](CallInfo& c) {
                     const double v = c.arg(0).toDouble();
                     if (std::isfinite(v) && (min == 0 || (min == 1 ? v > 0 : v >= 0)))
                         field(self(c).state) = float(v);
                     return Value::undefined();
                 });
    };
    numberProperty("lineWidth", [](CanvasDrawState& s) -> float& { return s.stroke.width; }, 1);
    numberProperty("miterLimit", [](CanvasDrawState& s) -> float& { return s.stroke.miterLimit; }, 1);
    numberProperty("lineDashOffset", [](CanvasDrawState& s) -> float& { return s.stroke.dashOffset; }, 0);
    numberProperty("shadowBlur", [](CanvasDrawState& s) -> float& { return s.draw.shadowBlur; }, 2);
    numberProperty("shadowOffsetX", [](CanvasDrawState& s) -> float& { return s.draw.shadowX; }, 0);
    numberProperty("shadowOffsetY", [](CanvasDrawState& s) -> float& { return s.draw.shadowY; }, 0);
    accessor(p, "globalAlpha", [self](CallInfo& c) { return Value(double(self(c).state.draw.alpha)); }, [self](CallInfo& c) {
        const double v = c.arg(0).toDouble();
        if (v >= 0 && v <= 1)
            self(c).state.draw.alpha = float(v);
        return Value::undefined();
    });
    // Keyword properties.
    auto keywordProperty = [this, self](const char* name, auto names, auto field) {
        accessor(contextProto, name, [this, self, names, field](CallInfo& c) { return str((*names)[field(self(c).state)]); },
                 [self, names, field](CallInfo& c) {
                     const int i = indexOf(*names, c.arg(0).toString());
                     if (i >= 0)
                         field(self(c).state) = std::uint8_t(i);
                     return Value::undefined();
                 });
    };
    keywordProperty("lineCap", &kCaps, [](CanvasDrawState& s) -> std::uint8_t& { return s.stroke.cap; });
    keywordProperty("lineJoin", &kJoins, [](CanvasDrawState& s) -> std::uint8_t& { return s.stroke.join; });
    keywordProperty("textAlign", &kAligns, [](CanvasDrawState& s) -> std::uint8_t& { return s.align; });
    keywordProperty("textBaseline", &kBaselines, [](CanvasDrawState& s) -> std::uint8_t& { return s.baseline; });
    keywordProperty("direction", &kDirections, [](CanvasDrawState& s) -> std::uint8_t& { return s.direction; });
    keywordProperty("imageSmoothingQuality", &kQualities, [](CanvasDrawState& s) -> std::uint8_t& { return s.quality; });
    keywordProperty("globalCompositeOperation", &platform::kCanvasComposites,
                    [](CanvasDrawState& s) -> std::uint8_t& { return s.draw.composite; });
    accessor(p, "imageSmoothingEnabled", [self](CallInfo& c) { return Value(self(c).state.draw.smoothing); }, [self](CallInfo& c) {
        self(c).state.draw.smoothing = c.arg(0).toBool();
        return Value::undefined();
    });
    accessor(p, "shadowColor", [this, self](CallInfo& c) { return str(colorText(self(c).state.draw.shadowColor)); },
             [self](CallInfo& c) {
                 CanvasColor color;
                 if (parseCanvasColor(c.arg(0).toString(), color))
                     self(c).state.draw.shadowColor = color;
                 return Value::undefined();
             });
    accessor(p, "font", [this, self](CallInfo& c) { return str(self(c).state.font); }, [self](CallInfo& c) {
        Canvas2D& cx = self(c);
        platform::FontDescription d;
        std::string text;
        if (parseFont(c.arg(0).toString(), d, text)) {
            cx.state.fontDescription = d;
            cx.state.font = text;
        }
        return Value::undefined();
    });
    accessor(p, "filter", [this, self](CallInfo& c) { return str(self(c).state.filter); }, [self](CallInfo& c) {
        self(c).state.filter = c.arg(0).toString();  // kept, not drawn
        return Value::undefined();
    });
    for (const char* name : {"letterSpacing", "wordSpacing"})
        accessor(p, name, [this](CallInfo&) { return str("0px"); }, [](CallInfo&) { return Value::undefined(); });
    for (const char* name : {"fontKerning", "fontStretch", "fontVariantCaps", "textRendering"})
        accessor(p, name, [this](CallInfo&) { return str("auto"); }, [](CallInfo&) { return Value::undefined(); });

    // State.
    method(p, "save", [self](CallInfo& c) {
        Canvas2D& cx = self(c);
        cx.stack.push_back(cx.state);
        if (cx.canvas)
            cx.canvas->save();
        return Value::undefined();
    });
    method(p, "restore", [self](CallInfo& c) {
        Canvas2D& cx = self(c);
        if (cx.stack.empty())
            return Value::undefined();
        cx.state = std::move(cx.stack.back());
        cx.stack.pop_back();
        if (cx.canvas)
            cx.canvas->restore();
        return Value::undefined();
    });
    method(p, "reset", [self, sync](CallInfo& c) {
        sync(self(c), true);
        return Value::undefined();
    });
    method(p, "isContextLost", [](CallInfo&) { return Value(false); });
    method(p, "getContextAttributes", [this](CallInfo&) {
        Value o = ctx.object();
        o.set("alpha", Value(true));
        o.set("colorSpace", str("srgb"));
        o.set("desynchronized", Value(false));
        o.set("willReadFrequently", Value(false));
        return o;
    });

    // Transforms.
    auto apply = [](Canvas2D& cx, const Matrix2D& m) { cx.state.draw.transform = concat(cx.state.draw.transform, m); };
    method(p, "scale", [self, numbers, apply](CallInfo& c) {
        float v[2];
        if (numbers(c, 0, 2, v))
            apply(self(c), Matrix2D{v[0], 0, 0, v[1], 0, 0});
        return Value::undefined();
    }, 2);
    method(p, "rotate", [self, numbers, apply](CallInfo& c) {
        float v[1];
        if (numbers(c, 0, 1, v)) {
            const float cs = float(std::cos(double(v[0]))), sn = float(std::sin(double(v[0])));
            apply(self(c), Matrix2D{cs, sn, -sn, cs, 0, 0});
        }
        return Value::undefined();
    }, 1);
    method(p, "translate", [self, numbers, apply](CallInfo& c) {
        float v[2];
        if (numbers(c, 0, 2, v))
            apply(self(c), Matrix2D{1, 0, 0, 1, v[0], v[1]});
        return Value::undefined();
    }, 2);
    method(p, "transform", [self, numbers, apply](CallInfo& c) {
        float v[6];
        if (numbers(c, 0, 6, v))
            apply(self(c), Matrix2D{v[0], v[1], v[2], v[3], v[4], v[5]});
        return Value::undefined();
    }, 6);
    method(p, "setTransform", [self, numbers](CallInfo& c) {
        Canvas2D& cx = self(c);
        if (c.arg(0).isObject()) {
            const Value& t = c.arg(0);
            auto read = [&](const char* a, const char* b, double fallback) {
                Value v = t.get(a);
                if (v.isUndefined())
                    v = t.get(b);
                return v.isUndefined() ? fallback : v.toDouble();
            };
            const double m[6] = {read("a", "m11", 1), read("b", "m12", 0), read("c", "m21", 0),
                                 read("d", "m22", 1), read("e", "m41", 0), read("f", "m42", 0)};
            for (double v : m)
                if (!std::isfinite(v))
                    return Value::undefined();
            cx.state.draw.transform = Matrix2D{float(m[0]), float(m[1]), float(m[2]), float(m[3]), float(m[4]), float(m[5])};
            return Value::undefined();
        }
        if (c.size() == 0) {
            cx.state.draw.transform = Matrix2D();
            return Value::undefined();
        }
        float v[6];
        if (numbers(c, 0, 6, v))
            cx.state.draw.transform = Matrix2D{v[0], v[1], v[2], v[3], v[4], v[5]};
        return Value::undefined();
    }, 0);
    method(p, "resetTransform", [self](CallInfo& c) {
        self(c).state.draw.transform = Matrix2D();
        return Value::undefined();
    });
    method(p, "getTransform", [this, self](CallInfo& c) {
        const Matrix2D& m = self(c).state.draw.transform;
        Value list = ctx.array();
        for (float v : {m.a, m.b, m.c, m.d, m.e, m.f})
            list.push(Value(double(v)));
        return global.get("DOMMatrix").construct({list});
    });

    // Paints.
    method(p, "createLinearGradient", [this, need, numbers](CallInfo& c) {
        need(c, 4, "createLinearGradient");
        float v[4];
        if (!numbers(c, 0, 4, v))
            throwType("Failed to execute 'createLinearGradient': The provided double value is non-finite.");
        auto* g = new GradientRef{std::make_shared<CanvasPaint>()};
        g->paint->kind = CanvasPaint::Kind::Linear;
        g->paint->x0 = v[0], g->paint->y0 = v[1], g->paint->x1 = v[2], g->paint->y1 = v[3];
        Value o = ctx.native(&kGradientKey, g, finalizeGradient, g);
        o.setPrototype(gradientProto);
        return o;
    }, 4);
    method(p, "createRadialGradient", [this, need, numbers](CallInfo& c) {
        need(c, 6, "createRadialGradient");
        float v[6];
        if (!numbers(c, 0, 6, v))
            throwType("Failed to execute 'createRadialGradient': The provided double value is non-finite.");
        if (v[2] < 0 || v[5] < 0)
            throwDom("IndexSizeError", "The radius provided is negative.");
        auto* g = new GradientRef{std::make_shared<CanvasPaint>()};
        CanvasPaint& pt = *g->paint;
        pt.kind = CanvasPaint::Kind::Radial;
        pt.x0 = v[0], pt.y0 = v[1], pt.r0 = v[2], pt.x1 = v[3], pt.y1 = v[4], pt.r1 = v[5];
        Value o = ctx.native(&kGradientKey, g, finalizeGradient, g);
        o.setPrototype(gradientProto);
        return o;
    }, 6);
    method(p, "createConicGradient", [this, need](CallInfo& c) {
        need(c, 3, "createConicGradient");
        // Not drawn: a linear gradient of no length paints nothing.
        auto* g = new GradientRef{std::make_shared<CanvasPaint>()};
        g->paint->kind = CanvasPaint::Kind::Linear;
        Value o = ctx.native(&kGradientKey, g, finalizeGradient, g);
        o.setPrototype(gradientProto);
        return o;
    }, 3);
    method(p, "createPattern", [this, need, imageOf](CallInfo& c) {
        need(c, 2, "createPattern");
        bool ok = false;
        std::shared_ptr<platform::Image> image = imageOf(c.arg(0), ok);
        if (!ok)
            throwType("Failed to execute 'createPattern': The provided value is not of type 'CanvasImageSource'.");
        std::string repetition = c.arg(1).isNullish() ? "repeat" : c.arg(1).toString();
        if (repetition.empty())
            repetition = "repeat";
        if (repetition != "repeat" && repetition != "repeat-x" && repetition != "repeat-y" && repetition != "no-repeat")
            throwDom("SyntaxError", "The provided type ('" + repetition + "') is not one of 'repeat', 'no-repeat', 'repeat-x', or 'repeat-y'.");
        if (!image || image->width <= 0 || image->height <= 0)
            return Value::null();
        auto* g = new GradientRef{std::make_shared<CanvasPaint>()};
        g->paint->kind = CanvasPaint::Kind::Pattern;
        g->paint->image = image;
        g->foreign = foreignImage;
        g->paint->repeatX = repetition == "repeat" || repetition == "repeat-x";
        g->paint->repeatY = repetition == "repeat" || repetition == "repeat-y";
        Value o = ctx.native(&kPatternKey, g, finalizeGradient, g);
        o.setPrototype(patternProto);
        return o;
    }, 2);

    // Drawing. A path in canvas pixels goes back to the units of the transform, which the canvas applies again (so a
    // stroke has the width and a gradient the place the transform gives them).
    auto userPath = [](const Canvas2D& cx, const CanvasPath& path, CanvasPath& tmp) -> const CanvasPath* {
        const Matrix2D& m = cx.state.draw.transform;
        if (identity(m))
            return &path;
        Matrix2D inverse;
        if (!invert(m, inverse))
            return nullptr;
        tmp = transformed(path, inverse);
        return &tmp;
    };
    auto ruleOf = [this](const Value& v) {
        if (v.isUndefined())
            return false;
        const std::string rule = v.toString();
        if (rule == "evenodd")
            return true;
        if (rule != "nonzero")
            throwType("Failed to execute: The provided value '" + rule + "' is not a valid enum value of type CanvasFillRule.");
        return false;
    };
    method(p, "beginPath", [self](CallInfo& c) {
        self(c).path.clear();
        return Value::undefined();
    });
    method(p, "fill", [this, self, pathOf, userPath, ruleOf](CallInfo& c) {
        Canvas2D& cx = self(c);
        PathRef* given = pathOf(c.arg(0));
        const bool evenOdd = ruleOf(c.arg(given ? 1 : 0));
        if (!cx.canvas)
            return Value::undefined();
        CanvasPath tmp;
        const CanvasPath* path = given ? &given->maker.path : userPath(cx, cx.path.path, tmp);
        if (path) {
            cx.canvas->fill(*path, evenOdd, *cx.state.fill, cx.state.draw);
            canvasChanged(cx);
        }
        return Value::undefined();
    });
    method(p, "stroke", [this, self, pathOf, userPath](CallInfo& c) {
        Canvas2D& cx = self(c);
        PathRef* given = pathOf(c.arg(0));
        if (!cx.canvas)
            return Value::undefined();
        CanvasPath tmp;
        const CanvasPath* path = given ? &given->maker.path : userPath(cx, cx.path.path, tmp);
        if (path) {
            cx.canvas->stroke(*path, cx.state.stroke, *cx.state.strokePaint, cx.state.draw);
            canvasChanged(cx);
        }
        return Value::undefined();
    });
    method(p, "clip", [self, pathOf, userPath, ruleOf](CallInfo& c) {
        Canvas2D& cx = self(c);
        PathRef* given = pathOf(c.arg(0));
        const bool evenOdd = ruleOf(c.arg(given ? 1 : 0));
        if (!cx.canvas)
            return Value::undefined();
        CanvasPath tmp;
        const CanvasPath* path = given ? &given->maker.path : userPath(cx, cx.path.path, tmp);
        cx.canvas->clip(path ? *path : CanvasPath(), evenOdd, cx.state.draw.transform);
        return Value::undefined();
    });
    method(p, "isPointInPath", [self, pathOf, ruleOf](CallInfo& c) {
        Canvas2D& cx = self(c);
        PathRef* given = pathOf(c.arg(0));
        const std::size_t at = given ? 1 : 0;
        const double x = c.arg(at).toDouble(), y = c.arg(at + 1).toDouble();
        const bool evenOdd = ruleOf(c.arg(at + 2));
        if (!std::isfinite(x) || !std::isfinite(y))
            return Value(false);
        if (given)
            return Value(contains(transformed(given->maker.path, cx.state.draw.transform), float(x), float(y), evenOdd));
        return Value(contains(cx.path.path, float(x), float(y), evenOdd));
    }, 2);
    method(p, "isPointInStroke", [](CallInfo&) { return Value(false); }, 2);
    method(p, "drawFocusIfNeeded", [](CallInfo&) { return Value::undefined(); }, 1);
    method(p, "scrollPathIntoView", [](CallInfo&) { return Value::undefined(); }, 0);

    auto rectPath = [](float x, float y, float w, float h) {
        CanvasPath path;
        path.verbs = {CanvasPath::Move, CanvasPath::Line, CanvasPath::Line, CanvasPath::Line, CanvasPath::Close};
        path.points = {x, y, x + w, y, x + w, y + h, x, y + h};
        return path;
    };
    method(p, "fillRect", [this, self, numbers, rectPath](CallInfo& c) {
        Canvas2D& cx = self(c);
        float v[4];
        if (!cx.canvas || !numbers(c, 0, 4, v) || v[2] == 0 || v[3] == 0)
            return Value::undefined();
        cx.canvas->fill(rectPath(v[0], v[1], v[2], v[3]), false, *cx.state.fill, cx.state.draw);
        canvasChanged(cx);
        return Value::undefined();
    }, 4);
    method(p, "strokeRect", [this, self, numbers, rectPath](CallInfo& c) {
        Canvas2D& cx = self(c);
        float v[4];
        if (!cx.canvas || !numbers(c, 0, 4, v))
            return Value::undefined();
        cx.canvas->stroke(rectPath(v[0], v[1], v[2], v[3]), cx.state.stroke, *cx.state.strokePaint, cx.state.draw);
        canvasChanged(cx);
        return Value::undefined();
    }, 4);
    method(p, "clearRect", [this, self, numbers](CallInfo& c) {
        Canvas2D& cx = self(c);
        float v[4];
        if (!cx.canvas || !numbers(c, 0, 4, v))
            return Value::undefined();
        cx.canvas->clear(v[0], v[1], v[2], v[3], cx.state.draw.transform);
        canvasChanged(cx);
        return Value::undefined();
    }, 4);
    method(p, "setLineDash", [self](CallInfo& c) {
        Canvas2D& cx = self(c);
        const Value& list = c.arg(0);
        if (!list.isObject())
            return Value::undefined();
        std::vector<float> dash;
        const std::uint32_t n = std::min<std::uint32_t>(list.length(), 1024);
        for (std::uint32_t i = 0; i < n; ++i) {
            const double v = list.get(std::to_string(i)).toDouble();
            if (!std::isfinite(v) || v < 0)
                return Value::undefined();
            dash.push_back(float(v));
        }
        if (dash.size() % 2)
            dash.insert(dash.end(), dash.begin(), dash.end());
        if (std::all_of(dash.begin(), dash.end(), [](float v) { return v == 0; }))
            dash.clear();
        cx.state.stroke.dash = std::move(dash);
        return Value::undefined();
    }, 1);
    method(p, "getLineDash", [this, self](CallInfo& c) {
        Value list = ctx.array();
        for (float v : self(c).state.stroke.dash)
            list.push(Value(double(v)));
        return list;
    });

    // Text.
    auto fontOf = [this](Canvas2D& cx) -> platform::Font& { return *host.platform().fonts().font(cx.state.fontDescription); };
    auto plain = [](std::string text) {
        for (char& ch : text)
            if (ch == '\t' || ch == '\n' || ch == '\f' || ch == '\r')
                ch = ' ';
        return text;
    };
    // How far the start of the text is from x (by textAlign) and the baseline from y (by textBaseline).
    auto offsets = [](const CanvasDrawState& s, platform::Font& font, float width, float& dx, float& dy) {
        const bool rtl = s.direction == 2;
        switch (s.align) {
        case 0: dx = rtl ? -width : 0; break;   // start
        case 1: dx = rtl ? 0 : -width; break;   // end
        case 2: dx = 0; break;                  // left
        case 3: dx = -width; break;             // right
        default: dx = -width / 2; break;        // center
        }
        const platform::FontMetrics& m = font.metrics;
        switch (s.baseline) {
        case 1: dy = m.ascent; break;                          // top
        case 2: dy = m.ascent * 0.8f; break;                   // hanging
        case 3: dy = (m.ascent - m.descent) / 2; break;        // middle
        case 4: case 5: dy = -m.descent; break;                // ideographic, bottom
        default: dy = 0; break;                                // alphabetic
        }
    };
    auto drawText = [this, self, need, numbers, fontOf, plain, offsets](CallInfo& c, bool stroke) {
        need(c, 3, stroke ? "strokeText" : "fillText");
        Canvas2D& cx = self(c);
        float v[2];
        if (!cx.canvas || !numbers(c, 1, 2, v))
            return Value::undefined();
        const std::string text = plain(c.arg(0).toString());
        platform::Font& font = fontOf(cx);
        const float width = font.measure(text);
        float dx, dy;
        offsets(cx.state, font, width, dx, dy);
        platform::CanvasState state = cx.state.draw;
        float scale = 1;
        if (!c.arg(3).isUndefined()) {
            const double max = c.arg(3).toDouble();
            if (!std::isfinite(max) || max <= 0)
                return Value::undefined();
            if (width > max)
                scale = float(max) / width;
        }
        state.transform = concat(state.transform, Matrix2D{scale, 0, 0, 1, v[0], v[1]});
        if (stroke)
            cx.canvas->text(text, font, dx, dy, &cx.state.stroke, *cx.state.strokePaint, state);
        else
            cx.canvas->text(text, font, dx, dy, nullptr, *cx.state.fill, state);
        canvasChanged(cx);
        return Value::undefined();
    };
    method(p, "fillText", [drawText](CallInfo& c) { return drawText(c, false); }, 3);
    method(p, "strokeText", [drawText](CallInfo& c) { return drawText(c, true); }, 3);
    method(p, "measureText", [this, self, need, fontOf, plain, offsets](CallInfo& c) {
        need(c, 1, "measureText");
        Canvas2D& cx = self(c);
        const std::string text = plain(c.arg(0).toString());
        platform::Font& font = fontOf(cx);
        const float width = font.measure(text);
        float dx, dy;
        offsets(cx.state, font, width, dx, dy);
        const platform::FontMetrics& m = font.metrics;
        Value o = ctx.object();
        o.setPrototype(textMetricsProto);
        auto set = [&](const char* name, float v) { o.defineProperty(name, Value(double(v)), script::PropertyFlags::Enumerable); };
        set("width", width);
        set("actualBoundingBoxLeft", -dx);
        set("actualBoundingBoxRight", width + dx);
        set("fontBoundingBoxAscent", m.ascent + dy);
        set("fontBoundingBoxDescent", m.descent - dy);
        set("actualBoundingBoxAscent", (text.empty() ? 0 : m.ascent) + dy);
        set("actualBoundingBoxDescent", (text.empty() ? 0 : m.descent) - dy);
        set("emHeightAscent", m.ascent + dy);
        set("emHeightDescent", m.descent - dy);
        set("hangingBaseline", m.ascent * 0.8f + dy);
        set("alphabeticBaseline", dy);
        set("ideographicBaseline", -m.descent + dy);
        return o;
    }, 1);

    // Images.
    method(p, "drawImage", [this, self, need, imageOf](CallInfo& c) {
        need(c, 3, "drawImage");
        Canvas2D& cx = self(c);
        bool ok = false;
        std::shared_ptr<platform::Image> image = imageOf(c.arg(0), ok);
        const bool foreign = foreignImage;
        if (!ok)
            throwType("Failed to execute 'drawImage': The provided value is not of type '(CSSImageValue or HTMLCanvasElement or "
                      "HTMLImageElement or HTMLVideoElement or ImageBitmap or OffscreenCanvas or SVGImageElement or VideoFrame)'.");
        if (!cx.canvas || !image || image->width <= 0 || image->height <= 0)
            return Value::undefined();
        double a[8];
        const std::size_t n = c.size() >= 9 ? 8 : c.size() >= 5 ? 4 : 2;
        for (std::size_t i = 0; i < n; ++i) {
            a[i] = c.arg(1 + i).toDouble();
            if (!std::isfinite(a[i]))
                return Value::undefined();
        }
        cx.tainted = cx.tainted || foreign;
        const double iw = image->width, ih = image->height;
        double sx = 0, sy = 0, sw = iw, sh = ih, dx, dy, dw, dh;
        if (n == 8) {
            sx = a[0], sy = a[1], sw = a[2], sh = a[3], dx = a[4], dy = a[5], dw = a[6], dh = a[7];
        } else {
            dx = a[0], dy = a[1];
            dw = n == 4 ? a[2] : iw;
            dh = n == 4 ? a[3] : ih;
        }
        // Negative sizes turn the rectangles around; the part of the source outside the image is cut, with the
        // destination by the same ratio.
        if (sw < 0)
            sx += sw, sw = -sw;
        if (sh < 0)
            sy += sh, sh = -sh;
        if (dw < 0)
            dx += dw, dw = -dw;
        if (dh < 0)
            dy += dh, dh = -dh;
        if (sw == 0 || sh == 0 || dw == 0 || dh == 0)
            return Value::undefined();
        const double kx = dw / sw, ky = dh / sh;
        if (sx < 0) {
            dx -= sx * kx, dw += sx * kx, sw += sx, sx = 0;
        }
        if (sy < 0) {
            dy -= sy * ky, dh += sy * ky, sh += sy, sy = 0;
        }
        if (sx + sw > iw) {
            dw -= (sx + sw - iw) * kx, sw = iw - sx;
        }
        if (sy + sh > ih) {
            dh -= (sy + sh - ih) * ky, sh = ih - sy;
        }
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
            return Value::undefined();
        cx.canvas->image(*image, float(sx), float(sy), float(sw), float(sh), float(dx), float(dy), float(dw), float(dh),
                         cx.state.draw);
        canvasChanged(cx);
        return Value::undefined();
    }, 3);

    // Pixels: ImageData is the prelude's (width, height, and data: a Uint8ClampedArray).
    auto newImageData = [this](int w, int h, const std::vector<std::uint8_t>* pixels) {
        Value buffer = ctx.newArrayBuffer(std::size_t(w) * std::size_t(h) * 4);
        if (pixels && !pixels->empty())
            std::copy(pixels->begin(), pixels->end(), buffer.bytes().data);
        Value data = global.get("Uint8ClampedArray").construct({buffer});
        return global.get("ImageData").construct({data, Value(double(w)), Value(double(h))});
    };
    auto checkedSize = [this](double w, double h, const char* name) {
        if (!std::isfinite(w) || !std::isfinite(h))
            throwType(std::string("Failed to execute '") + name + "': The provided double value is non-finite.");
        if (w == 0 || h == 0)
            throwDom("IndexSizeError", std::string("The source ") + (w == 0 ? "width" : "height") + " is 0.");
        const double aw = std::abs(w), ah = std::abs(h);
        if (aw * ah * 4 > double(1u << 30))
            throwDom("IndexSizeError", "The requested image data is too large.");
    };
    method(p, "createImageData", [need, newImageData, checkedSize](CallInfo& c) {
        need(c, 1, "createImageData");
        if (c.arg(0).isObject()) {
            const Value& other = c.arg(0);
            return newImageData(other.get("width").toInt(), other.get("height").toInt(), nullptr);
        }
        need(c, 2, "createImageData");
        const double w = std::trunc(c.arg(0).toDouble()), h = std::trunc(c.arg(1).toDouble());
        checkedSize(w, h, "createImageData");
        return newImageData(int(std::abs(w)), int(std::abs(h)), nullptr);
    }, 1);
    method(p, "getImageData", [this, self, need, newImageData, checkedSize](CallInfo& c) {
        need(c, 4, "getImageData");
        Canvas2D& cx = self(c);
        double x = std::trunc(c.arg(0).toDouble()), y = std::trunc(c.arg(1).toDouble());
        double w = std::trunc(c.arg(2).toDouble()), h = std::trunc(c.arg(3).toDouble());
        checkedSize(w, h, "getImageData");
        if (cx.tainted)
            throwDom("SecurityError", "Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.");
        if (w < 0)
            x += w, w = -w;
        if (h < 0)
            y += h, h = -h;
        std::vector<std::uint8_t> pixels(std::size_t(w) * std::size_t(h) * 4);
        if (cx.canvas && std::isfinite(x) && std::isfinite(y) && std::abs(x) < 1e9 && std::abs(y) < 1e9)
            cx.canvas->read(int(x), int(y), int(w), int(h), pixels.data());
        if (host.strictFingerprintProtection() && std::abs(x) < 1e9 && std::abs(y) < 1e9)
            addCanvasNoise(pixels.data(), int(x), int(y), int(w), int(h), canvasNoiseSite());
        return newImageData(int(w), int(h), &pixels);
    }, 4);
    method(p, "putImageData", [this, self, need](CallInfo& c) {
        need(c, 3, "putImageData");
        Canvas2D& cx = self(c);
        const Value& image = c.arg(0);
        if (!image.isObject() || !image.get("data").isTypedArray())
            throwType("Failed to execute 'putImageData': parameter 1 is not of type 'ImageData'.");
        const int w = image.get("width").toInt(), h = image.get("height").toInt();
        double a[6] = {c.arg(1).toDouble(), c.arg(2).toDouble(), 0, 0, double(w), double(h)};
        if (c.size() >= 7)
            for (int i = 0; i < 4; ++i)
                a[2 + i] = c.arg(3 + std::size_t(i)).toDouble();
        for (double v : a)
            if (!std::isfinite(v))
                return Value::undefined();
        if (!cx.canvas)
            return Value::undefined();
        // The dirty rectangle within the image data.
        double dx = a[2], dy = a[3], dw = a[4], dh = a[5];
        if (dw < 0)
            dx += dw, dw = -dw;
        if (dh < 0)
            dy += dh, dh = -dh;
        const int x0 = int(std::max(0.0, std::trunc(dx))), y0 = int(std::max(0.0, std::trunc(dy)));
        const int x1 = int(std::min(double(w), std::trunc(dx + dw))), y1 = int(std::min(double(h), std::trunc(dy + dh)));
        if (x1 <= x0 || y1 <= y0)
            return Value::undefined();
        const Value::Bytes bytes = image.get("data").bytes();
        if (bytes.size < std::size_t(w) * std::size_t(h) * 4)
            return Value::undefined();
        const int ox = int(std::trunc(a[0])), oy = int(std::trunc(a[1]));
        if (x0 == 0 && y0 == 0 && x1 == w && y1 == h) {
            cx.canvas->write(ox, oy, w, h, bytes.data);
        } else {
            std::vector<std::uint8_t> part(std::size_t(x1 - x0) * std::size_t(y1 - y0) * 4);
            for (int row = y0; row < y1; ++row)
                std::copy_n(bytes.data + (std::size_t(row) * std::size_t(w) + std::size_t(x0)) * 4, std::size_t(x1 - x0) * 4,
                            part.data() + std::size_t(row - y0) * std::size_t(x1 - x0) * 4);
            cx.canvas->write(ox + x0, oy + y0, x1 - x0, y1 - y0, part.data());
        }
        canvasChanged(cx);
        return Value::undefined();
    }, 3);

    // ------------------------------------------------------------------------------------- HTMLCanvasElement ---
    Value canvasProto = global.get("HTMLCanvasElement").get("prototype");
    auto canvasThis = [this](CallInfo& c) -> Element& {
        Element* e = elementOf(c.thisValue());
        if (!e || !e->hasTag(names::canvas))
            throwType("Illegal invocation");
        return *e;
    };
    // Setting the width or the height clears the canvas, even to the same value.
    for (const char* name : {"width", "height"}) {
        const Atom a = std::string_view(name) == "width" ? names::width : names::height;
        const long fallback = a == names::width ? 300 : 150;
        accessor(canvasProto, name, [canvasThis, a, fallback](CallInfo& c) {
            long v = fallback;
            if (!parseHtmlInteger(canvasThis(c).attribute(a), v) || v < 0)
                v = fallback;
            return Value(double(v));
        }, [this, canvasThis, contextOf, sync, a](CallInfo& c) {
            Element& e = canvasThis(c);
            const double v = c.arg(0).toDouble();
            e.setAttribute(a, std::to_string(std::isfinite(v) && v >= 0 && v <= 2147483647.0 ? long(v) : 0L));
            if (Canvas2D* cx = contextOf(e))
                sync(*cx, true);
#if WEBKIT_WITH_WEBGL
            if (WebGLContext* g = webglOf(e))
                webglResized(*g);
#endif
            return Value::undefined();
        });
    }
    method(canvasProto, "getContext", [this, canvasThis, sync](CallInfo& c) {
        Element& e = canvasThis(c);
        if (c.size() < 1)
            throwType("Failed to execute 'getContext' on 'HTMLCanvasElement': 1 argument required, but only 0 present.");
        Value self = c.thisValue();
        Value cached = self.get("__context2d");
        const std::string type = c.arg(0).toString();
#if WEBKIT_WITH_WEBGL
        if (type == "webgl" || type == "webgl2" || type == "experimental-webgl") {
            if (cached.isObject())
                return Value::null();
            const Value known = self.get("__webgl");
            // (A canvas has one context: WebGL 1 or WebGL 2.)
            if (known.isObject())
                return known.prototype() == webglContextProto[type == "webgl2" ? 1 : 0] ? known : Value::null();
            return webglContext(e, self, type, c.arg(1));
        }
        if (self.get("__webgl").isObject())
            return Value::null();
#endif
        if (type != "2d")
            return Value::null();
        if (cached.isObject())
            return cached;
        auto* cx = new Canvas2D;
        cx->impl = this;
        cx->alive = alive;
        cx->element = Ref<Node>(&e);
        Value v = ctx.native(&kContextKey, cx, finalizeContext, cx);
        canvases.push_back(cx);
        v.setPrototype(contextProto);
        sync(*cx, true);
        self.defineProperty("__context2d", v, script::PropertyFlags::None);
        return v;
    }, 1);
    method(canvasProto, "toDataURL", [this, canvasThis, contextOf](CallInfo& c) {
        Element& e = canvasThis(c);
        Canvas2D* cx = contextOf(e);
        if (cx && cx->tainted)
            throwDom("SecurityError", "Failed to execute 'toDataURL' on 'HTMLCanvasElement': Tainted canvases may not be exported.");
        long w = 300, h = 150;
        if (!parseHtmlInteger(e.attribute(names::width), w) || w < 0)
            w = 300;
        if (!parseHtmlInteger(e.attribute(names::height), h) || h < 0)
            h = 150;
        if (w == 0 || h == 0 || w * h > (1L << 24))
            return str("data:,");
        std::vector<std::uint8_t> pixels(std::size_t(w) * std::size_t(h) * 4);
        if (cx && cx->canvas && cx->width == w && cx->height == h)
            cx->canvas->read(0, 0, int(w), int(h), pixels.data());
#if WEBKIT_WITH_WEBGL
        if (WebGLContext* g = webglOf(e))
            if (const std::shared_ptr<platform::Image> image = webglPicture(*g))
                if (const std::unique_ptr<platform::Canvas> canvas = host.platform().createCanvas(int(w), int(h))) {
                    canvas->image(*image, 0, 0, float(w), float(h), 0, 0, float(w), float(h), platform::CanvasState());
                    canvas->read(0, 0, int(w), int(h), pixels.data());
                }
#endif
        if (host.strictFingerprintProtection())
            addCanvasNoise(pixels.data(), 0, 0, int(w), int(h), canvasNoiseSite());
        const std::string png = encodePng(int(w), int(h), pixels);
        return str(png.empty() ? std::string("data:,") : "data:image/png;base64," + base64(png));
    }, 0);
    method(canvasProto, "transferControlToOffscreen", [this](CallInfo&) -> Value {
        throwDom("NotSupportedError", "OffscreenCanvas is not supported.");
    });
#if WEBKIT_WITH_WEBGL && defined(_WIN32)  // (the platform of macOS has no renderer for it yet)
    installWebGL();
#endif
}

}  // namespace webkit
