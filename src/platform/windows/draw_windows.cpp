// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The drawing of a display list with Direct2D: for the view (view_windows.cpp) and for snapshots
// (platform_windows.cpp). The macOS renderer (drawDisplayList in platform_mac.mm) draws the same pictures with Core
// Graphics; this one keeps what costs much and does not change from frame to frame (the blurred shapes of shadows,
// the stops of gradients, conic gradients) between frames.

#include "platform/windows/win.hpp"

#include <d2d1_1helper.h>
#include <d2d1effects.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#include <unordered_map>

namespace webkit::platform::win {

namespace {

using Matrix = D2D1::Matrix3x2F;

D2D1_COLOR_F colorOf(RGBA c) { return D2D1_COLOR_F{c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f}; }

bool rounded(const float* r) { return r[0] > 0 || r[1] > 0 || r[2] > 0 || r[3] > 0; }

/// The bounds of a rectangle after a transform.
D2D1_RECT_F transformedBounds(const D2D1_RECT_F& r, const D2D1_MATRIX_3X2_F& m)
{
    const D2D1_POINT_2F p[4] = {{r.left, r.top}, {r.right, r.top}, {r.right, r.bottom}, {r.left, r.bottom}};
    D2D1_RECT_F out{1e30f, 1e30f, -1e30f, -1e30f};
    for (const D2D1_POINT_2F& q : p) {
        const float x = q.x * m._11 + q.y * m._21 + m._31, y = q.x * m._12 + q.y * m._22 + m._32;
        out.left = std::min(out.left, x), out.top = std::min(out.top, y);
        out.right = std::max(out.right, x), out.bottom = std::max(out.bottom, y);
    }
    return out;
}

D2D1_RECT_F intersect(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
    D2D1_RECT_F r{std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
    if (r.right < r.left)
        r.right = r.left;
    if (r.bottom < r.top)
        r.bottom = r.top;
    return r;
}

bool axisAligned(const D2D1_MATRIX_3X2_F& m) { return m._12 == 0 && m._21 == 0; }

float scaleOf(const D2D1_MATRIX_3X2_F& m) { return std::sqrt(std::abs(m._11 * m._22 - m._12 * m._21)); }

// ------------------------------------------------------------------------------------------------ paths ---

/// A path geometry made with the calls of Core Graphics (a current point, figures that a move starts).
class PathBuilder
{
public:
    explicit PathBuilder(bool evenOdd = false)
    {
        if (SUCCEEDED(graphics().factory->CreatePathGeometry(geometry_.GetAddressOf())) && SUCCEEDED(geometry_->Open(sink_.GetAddressOf())))
            sink_->SetFillMode(evenOdd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
    }
    bool ok() const { return sink_ != nullptr; }

    void moveTo(float x, float y)
    {
        if (!sink_)
            return;
        endFigure();
        sink_->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
        open_ = true;
        x_ = startX_ = x, y_ = startY_ = y;
        empty_ = false;
    }
    void lineTo(float x, float y)
    {
        if (!begin())
            return;
        sink_->AddLine(D2D1::Point2F(x, y));
        x_ = x, y_ = y;
    }
    void quadTo(float cx, float cy, float x, float y)
    {
        if (!begin())
            return;
        sink_->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx, cy), D2D1::Point2F(x, y)));
        x_ = x, y_ = y;
    }
    void cubicTo(float c1x, float c1y, float c2x, float c2y, float x, float y)
    {
        if (!begin())
            return;
        sink_->AddBezier(D2D1::BezierSegment(D2D1::Point2F(c1x, c1y), D2D1::Point2F(c2x, c2y), D2D1::Point2F(x, y)));
        x_ = x, y_ = y;
    }
    /// An arc of radius r that touches the line from the current point to (x1, y1) and the line from there to (x2, y2)
    /// (CGPathAddArcToPoint).
    void arcTo(float x1, float y1, float x2, float y2, float r)
    {
        if (!begin())
            return;
        const float ax = x1 - x_, ay = y1 - y_, bx = x2 - x1, by = y2 - y1;
        const float la = std::hypot(ax, ay), lb = std::hypot(bx, by);
        const float cross = ax * by - ay * bx;
        if (r <= 0 || la == 0 || lb == 0 || std::abs(cross) < 1e-6f * la * lb) {
            lineTo(x1, y1);
            return;
        }
        // The angle between the two lines, and how distant from the corner the arc touches them.
        const float cosine = std::clamp(-(ax * bx + ay * by) / (la * lb), -1.f, 1.f);
        const float d = r / std::tan(std::acos(cosine) / 2);
        lineTo(x1 - ax / la * d, y1 - ay / la * d);
        const D2D1_POINT_2F end = D2D1::Point2F(x1 + bx / lb * d, y1 + by / lb * d);
        sink_->AddArc(D2D1::ArcSegment(end, D2D1::SizeF(r, r), 0, cross > 0 ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                       D2D1_ARC_SIZE_SMALL));
        x_ = end.x, y_ = end.y;
    }
    void close()
    {
        if (open_) {
            sink_->EndFigure(D2D1_FIGURE_END_CLOSED);
            open_ = false;
            x_ = startX_, y_ = startY_;
        }
    }
    bool empty() const { return empty_; }

    ComPtr<ID2D1PathGeometry> finish()
    {
        if (!sink_)
            return nullptr;
        endFigure();
        const bool good = SUCCEEDED(sink_->Close());
        sink_.Reset();
        return good ? geometry_ : nullptr;
    }

private:
    bool begin()
    {
        if (!sink_)
            return false;
        if (!open_) {
            sink_->BeginFigure(D2D1::Point2F(x_, y_), D2D1_FIGURE_BEGIN_FILLED);
            open_ = true;
            startX_ = x_, startY_ = y_;
            empty_ = false;
        }
        return true;
    }
    void endFigure()
    {
        if (open_) {
            sink_->EndFigure(D2D1_FIGURE_END_OPEN);
            open_ = false;
        }
    }

    ComPtr<ID2D1PathGeometry> geometry_;
    ComPtr<ID2D1GeometrySink> sink_;
    bool open_ = false, empty_ = true;
    float x_ = 0, y_ = 0, startX_ = 0, startY_ = 0;
};

/// The radii of a box that fit in it: radii that do not fit are scaled down together.
void fitRadii(float w, float h, const float* radii, float shrink, float r[4])
{
    for (int i = 0; i < 4; ++i)
        r[i] = std::max(0.f, radii[i] - shrink);
    float f = 1;
    if (r[0] + r[1] > w)
        f = std::min(f, w / (r[0] + r[1]));
    if (r[3] + r[2] > w)
        f = std::min(f, w / (r[3] + r[2]));
    if (r[0] + r[3] > h)
        f = std::min(f, h / (r[0] + r[3]));
    if (r[1] + r[2] > h)
        f = std::min(f, h / (r[1] + r[2]));
    for (int i = 0; i < 4; ++i)
        r[i] *= f;
}

void addRoundedRect(PathBuilder& path, float x, float y, float w, float h, const float* radii, float shrink = 0)
{
    if (w < 0 || h < 0)
        return;
    float r[4];
    fitRadii(w, h, radii, shrink, r);
    path.moveTo(x + r[0], y);
    path.lineTo(x + w - r[1], y);
    path.arcTo(x + w, y, x + w, y + r[1], r[1]);
    path.lineTo(x + w, y + h - r[2]);
    path.arcTo(x + w, y + h, x + w - r[2], y + h, r[2]);
    path.lineTo(x + r[3], y + h);
    path.arcTo(x, y + h, x, y + h - r[3], r[3]);
    path.lineTo(x, y + r[0]);
    path.arcTo(x, y, x + r[0], y, r[0]);
    path.close();
}

/// The geometry of a box with rounded corners: a rounded rectangle when the corners are alike, else a path.
ComPtr<ID2D1Geometry> roundedGeometry(float x, float y, float w, float h, const float* radii)
{
    float r[4];
    fitRadii(std::max(w, 0.f), std::max(h, 0.f), radii, 0, r);
    ComPtr<ID2D1Geometry> out;
    if (r[0] == r[1] && r[1] == r[2] && r[2] == r[3]) {
        ComPtr<ID2D1RoundedRectangleGeometry> g;
        if (SUCCEEDED(graphics().factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r[0], r[0]),
                                                                         g.GetAddressOf())))
            out = g;
        return out;
    }
    PathBuilder path;
    addRoundedRect(path, x, y, w, h, radii);
    out = path.finish();
    return out;
}

/// The path `p` of the list; null when its data is not whole.
ComPtr<ID2D1PathGeometry> createPath(const DisplayList& list, const DisplayPath& p, bool* empty = nullptr)
{
    if (p.verbBegin + p.verbCount > list.pathVerbs.size())
        return nullptr;
    PathBuilder path(p.evenOdd);
    std::size_t k = p.pointBegin;
    const std::size_t end = list.pathPoints.size();
    const float* pt = list.pathPoints.data();
    for (std::uint32_t i = 0; i < p.verbCount; ++i) {
        switch (list.pathVerbs[p.verbBegin + i]) {
        case DisplayPath::Move:
            if (k + 2 > end)
                return nullptr;
            path.moveTo(pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Line:
            if (k + 2 > end)
                return nullptr;
            path.lineTo(pt[k], pt[k + 1]);
            k += 2;
            break;
        case DisplayPath::Cubic:
            if (k + 6 > end)
                return nullptr;
            path.cubicTo(pt[k], pt[k + 1], pt[k + 2], pt[k + 3], pt[k + 4], pt[k + 5]);
            k += 6;
            break;
        case DisplayPath::Close: path.close(); break;
        }
    }
    if (empty)
        *empty = path.empty();
    return path.finish();
}

// ------------------------------------------------------------------------------------------------ caches ---

/// Stroke styles, by their properties (they belong to the factory and do not change).
ID2D1StrokeStyle* strokeStyle(D2D1_CAP_STYLE cap, D2D1_LINE_JOIN join, const float* dashes, int dashCount, float dashOffset, D2D1_CAP_STYLE dashCap)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, ComPtr<ID2D1StrokeStyle>> styles;
    std::string key;
    key.push_back(char(cap));
    key.push_back(char(join));
    key.push_back(char(dashCap));
    key.append(reinterpret_cast<const char*>(&dashOffset), sizeof dashOffset);
    key.append(reinterpret_cast<const char*>(dashes), std::size_t(dashCount) * sizeof(float));
    std::lock_guard<std::mutex> lock(mutex);
    auto found = styles.find(key);
    if (found != styles.end())
        return found->second.Get();
    if (styles.size() > 256)
        styles.clear();
    const D2D1_STROKE_STYLE_PROPERTIES properties{cap, cap, dashCap, join, 10, dashCount ? D2D1_DASH_STYLE_CUSTOM : D2D1_DASH_STYLE_SOLID, dashOffset};
    ComPtr<ID2D1StrokeStyle> made;
    graphics().factory->CreateStrokeStyle(properties, dashCount ? dashes : nullptr, UINT32(dashCount), made.GetAddressOf());
    return (styles[key] = made).Get();
}

/// Kept resources of the device, by a key; all of them go when they are more than `limit` (or the device changed).
template <class T>
class DeviceCache
{
public:
    explicit DeviceCache(std::size_t limit) : limit_(limit) {}
    T* find(const std::string& key)
    {
        if (generation_ != graphics().generation) {
            items_.clear();
            generation_ = graphics().generation;
        }
        auto found = items_.find(key);
        return found == items_.end() ? nullptr : found->second.Get();
    }
    T* add(const std::string& key, ComPtr<T> value, std::size_t cost = 1)
    {
        if (used_ + cost > limit_) {
            items_.clear();
            used_ = 0;
        }
        used_ += cost;
        return (items_[key] = std::move(value)).Get();
    }

private:
    std::size_t limit_, used_ = 0;
    std::uint64_t generation_ = 0;
    std::unordered_map<std::string, ComPtr<T>> items_;
};

template <class... A>
std::string keyOf(const A&... values)
{
    std::string key;
    (key.append(reinterpret_cast<const char*>(&values), sizeof values), ...);
    return key;
}

/// A device context for a picture inside a drawing (a mask, a filter, a shadow): one for each depth.
ID2D1DeviceContext* scratchContext(std::size_t depth)
{
    static std::vector<ComPtr<ID2D1DeviceContext>> contexts;
    static std::uint64_t generation = 0;
    if (generation != graphics().generation) {
        contexts.clear();
        generation = graphics().generation;
    }
    while (contexts.size() <= depth)
        contexts.push_back(graphics().createContext());
    return contexts[depth].Get();
}

ComPtr<ID2D1Bitmap1> createTarget(ID2D1DeviceContext* context, UINT32 w, UINT32 h)
{
    ComPtr<ID2D1Bitmap1> bitmap;
    const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
    if (context)
        context->CreateBitmap(D2D1::SizeU(std::max(w, 1u), std::max(h, 1u)), nullptr, 0, properties, bitmap.GetAddressOf());
    return bitmap;
}

// ---------------------------------------------------------------------------------------------- drawing ---

class Renderer
{
public:
    Renderer(ID2D1DeviceContext* context, const DisplayList& list, const DrawOptions& options, std::size_t depth)
        : context_(context), list_(list), options_(options), depth_(depth)
    {
        context_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), brush_.GetAddressOf());
        clip_ = options.clip;
        if (clip_.right <= clip_.left || clip_.bottom <= clip_.top) {
            ComPtr<ID2D1Image> target;
            context_->GetTarget(target.GetAddressOf());
            ComPtr<ID2D1Bitmap> bitmap;
            if (target && SUCCEEDED(target.As(&bitmap))) {
                const D2D1_SIZE_U size = bitmap->GetPixelSize();
                clip_ = D2D1::RectF(0, 0, float(size.width), float(size.height));
            } else {
                clip_ = D2D1::RectF(0, 0, 1e6f, 1e6f);
            }
        }
        textMode_ = options.clearType ? D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE : D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE;
        context_->SetTextAntialiasMode(textMode_);
    }

    void draw(const DisplayItem* items, std::size_t begin, std::size_t end)
    {
        if (!brush_)
            return;
        const std::size_t base = stack_.size();
#if WEBKIT_WITH_FILTERS
        if (!rooted_) {
            rooted_ = true;
            rootBegin_ = begin;
            rootTransform_ = transform();
        }
#endif
        for (std::size_t at = begin; at < end; ++at) {
            const DisplayItem& it = items[at];
            switch (it.kind) {
            case DisplayItem::Kind::Rect: fillShape(it); break;
            case DisplayItem::Kind::Border: drawBorder(it); break;
            case DisplayItem::Kind::Text: drawText(it); break;
            case DisplayItem::Kind::Image: drawImage(it); break;
            case DisplayItem::Kind::Gradient: drawGradient(it); break;
            case DisplayItem::Kind::Shadow: drawShadow(it); break;
            case DisplayItem::Kind::Path: drawPath(it); break;
            case DisplayItem::Kind::Line: drawLine(it); break;
#if WEBKIT_WITH_FILTERS
            case DisplayItem::Kind::Backdrop: backdrop(it, items, at); break;
#endif
            case DisplayItem::Kind::Clip:
                save();
                clipRounded(it.x, it.y, it.w, it.h, it.radii);
                break;
            case DisplayItem::Kind::ClipPath: {
                save();
                bool empty = true;
                ComPtr<ID2D1PathGeometry> path = it.index < list_.paths.size() ? createPath(list_, list_.paths[it.index], &empty) : nullptr;
                if (!path || empty)
                    clipNothing();  // (an empty clip path shows nothing)
                else
                    clipGeometry(path.Get());
                break;
            }
            case DisplayItem::Kind::Mask: {
                save();
                const std::size_t count = std::min<std::size_t>(it.index, end - at - 1);
                mask(it, items, at + 1, at + 1 + count);
                at += count;
                break;
            }
            case DisplayItem::Kind::Filter: {
                const std::size_t close = closeOf(items, at, end);
                filter(it, items, at + 1, close);
                at = close;
                break;
            }
            case DisplayItem::Kind::Opacity: {
                save();
                const float alpha = std::clamp(it.alpha, 0.f, 1.f);
                if (alpha < 1) {
                    // (A layer without bounds is as large as the clip: the bounds of the content make it small and fast.)
                    D2D1_LAYER_PARAMETERS1 layer = D2D1::LayerParameters1(it.w > 0 && it.h > 0 ? D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h)
                                                                                               : D2D1::InfiniteRect(),
                                                                          nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, Matrix::Identity(), alpha);
                    pushLayer(layer);
                }
                break;
            }
            case DisplayItem::Kind::Transform: {
#if WEBKIT_WITH_TRANSFORMS_3D
                if (it.hasPerspective()) {
                    const std::size_t close = closeOf(items, at, end);
                    perspective(it, items, at + 1, close);
                    at = close;
                    break;
                }
#endif
                save();
                D2D1_MATRIX_3X2_F now;
                context_->GetTransform(&now);
                const Matrix m(it.m[0], it.m[1], it.m[2], it.m[3], it.m[4], it.m[5]);
                context_->SetTransform(m * Matrix::ReinterpretBaseType(&now)[0]);
                break;
            }
            case DisplayItem::Kind::Restore:
                if (stack_.size() > base)
                    restore();
                break;
            }
        }
        while (stack_.size() > base)
            restore();
    }

private:
    /// The Restore of the group that starts at `at`.
    static std::size_t closeOf(const DisplayItem* items, std::size_t at, std::size_t end)
    {
        std::size_t close = at + 1;
        for (std::size_t depth = 1; close < end; ++close) {
            const DisplayItem::Kind k = items[close].kind;
            if (k == DisplayItem::Kind::Restore) {
                if (--depth == 0)
                    break;
            } else if (k == DisplayItem::Kind::Clip || k == DisplayItem::Kind::ClipPath || k == DisplayItem::Kind::Opacity ||
                       k == DisplayItem::Kind::Transform || k == DisplayItem::Kind::Mask || k == DisplayItem::Kind::Filter) {
                ++depth;
            }
        }
        return close;
    }

    /// What a Restore undoes: the clips and layers that the item pushed (in order), and the transform before it.
    struct Saved
    {
        D2D1_MATRIX_3X2_F transform;
        D2D1_RECT_F clip;  ///< in device pixels
        std::uint8_t pushed[2];
        std::uint8_t count = 0;
        int layers = 0;
    };
    enum : std::uint8_t { kAxisClip, kLayer };

    void save()
    {
        Saved s{};
        context_->GetTransform(&s.transform);
        s.clip = clip_;
        s.layers = layers_;
        stack_.push_back(s);
    }

    void restore()
    {
        Saved& s = stack_.back();
        for (int i = s.count - 1; i >= 0; --i) {
            if (s.pushed[i] == kAxisClip)
                context_->PopAxisAlignedClip();
            else
                context_->PopLayer();
        }
        context_->SetTransform(s.transform);
        clip_ = s.clip;
        layers_ = s.layers;
        stack_.pop_back();
        if (layers_ == 0)
            context_->SetTextAntialiasMode(textMode_);
    }

    void pushed(std::uint8_t what)
    {
        Saved& s = stack_.back();
        if (s.count < 2)
            s.pushed[s.count++] = what;
    }

    void pushLayer(const D2D1_LAYER_PARAMETERS1& layer)
    {
        context_->PushLayer(layer, nullptr);
        pushed(kLayer);
        // (ClearType needs the pixels below the text; a layer does not have them.)
        if (layers_++ == 0)
            context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }

    D2D1_MATRIX_3X2_F transform() const
    {
        D2D1_MATRIX_3X2_F m;
        context_->GetTransform(&m);
        return m;
    }

    void clipRect(float x, float y, float w, float h)
    {
        const D2D1_MATRIX_3X2_F m = transform();
        const D2D1_RECT_F r = D2D1::RectF(x, y, x + std::max(w, 0.f), y + std::max(h, 0.f));
        clip_ = intersect(clip_, transformedBounds(r, m));
        if (axisAligned(m)) {
            context_->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            pushed(kAxisClip);
            return;
        }
        ComPtr<ID2D1RectangleGeometry> g;
        graphics().factory->CreateRectangleGeometry(r, g.GetAddressOf());
        // (The bounds of the clip make the layer as small as the clip: else it is as large as the clip before it.)
        if (g)
            pushLayer(D2D1::LayerParameters1(r, g.Get()));
    }

    void clipRounded(float x, float y, float w, float h, const float* radii)
    {
        if (!rounded(radii)) {
            clipRect(x, y, w, h);
            return;
        }
        clip_ = intersect(clip_, transformedBounds(D2D1::RectF(x, y, x + w, y + h), transform()));
        ComPtr<ID2D1Geometry> g = roundedGeometry(x, y, w, h, radii);
        if (g)
            pushLayer(D2D1::LayerParameters1(D2D1::RectF(x, y, x + std::max(w, 0.f), y + std::max(h, 0.f)), g.Get()));
    }

    void clipGeometry(ID2D1Geometry* g)
    {
        D2D1_RECT_F bounds{};
        if (SUCCEEDED(g->GetBounds(transform(), &bounds)))
            clip_ = intersect(clip_, bounds);
        D2D1_RECT_F local{};
        pushLayer(D2D1::LayerParameters1(SUCCEEDED(g->GetBounds(nullptr, &local)) ? local : D2D1::InfiniteRect(), g));
    }

    void clipNothing()
    {
        const D2D1_MATRIX_3X2_F m = transform();
        context_->SetTransform(Matrix::Identity());
        context_->PushAxisAlignedClip(D2D1::RectF(0, 0, 0, 0), D2D1_ANTIALIAS_MODE_ALIASED);
        context_->SetTransform(m);
        pushed(kAxisClip);
        clip_ = D2D1::RectF(0, 0, 0, 0);
    }

    ID2D1SolidColorBrush* brush(RGBA c)
    {
        brush_->SetColor(colorOf(c));
        return brush_.Get();
    }

    // ------------------------------------------------------------------------------------------- items ---

    void fillShape(const DisplayItem& it)
    {
        if (it.color.a == 0)
            return;
        if (!rounded(it.radii)) {
            context_->FillRectangle(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), brush(it.color));
            return;
        }
        if (it.w < 0 || it.h < 0)
            return;
        float r[4];
        fitRadii(it.w, it.h, it.radii, 0, r);
        if (r[0] == r[1] && r[1] == r[2] && r[2] == r[3]) {
            context_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), r[0], r[0]), brush(it.color));
            return;
        }
        PathBuilder path;
        addRoundedRect(path, it.x, it.y, it.w, it.h, it.radii);
        if (ComPtr<ID2D1PathGeometry> g = path.finish())
            context_->FillGeometry(g.Get(), brush(it.color));
    }

    void drawBorder(const DisplayItem& it)
    {
        const float* wd = it.widths;
        const bool same = wd[0] == wd[1] && wd[1] == wd[2] && wd[2] == wd[3] && std::memcmp(&it.colors[0], &it.colors[1], 4) == 0 &&
                          std::memcmp(&it.colors[1], &it.colors[2], 4) == 0 && std::memcmp(&it.colors[2], &it.colors[3], 4) == 0 &&
                          it.styles[0] == it.styles[1] && it.styles[1] == it.styles[2] && it.styles[2] == it.styles[3];
        if (same && wd[0] > 0 && (rounded(it.radii) || it.styles[0] == LineStyle::Dotted || it.styles[0] == LineStyle::Dashed)) {
            // One stroke along the middle of the border.
            if (it.colors[0].a == 0)
                return;
            PathBuilder path;
            addRoundedRect(path, it.x + wd[0] / 2, it.y + wd[0] / 2, it.w - wd[0], it.h - wd[0], it.radii, wd[0] / 2);
            ComPtr<ID2D1PathGeometry> g = path.finish();
            if (!g)
                return;
            // (Dash lengths of Direct2D are in stroke widths.)
            ID2D1StrokeStyle* style = nullptr;
            if (it.styles[0] == LineStyle::Dotted) {
                const float pattern[] = {0, 2};
                style = strokeStyle(D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, pattern, 2, 0, D2D1_CAP_STYLE_ROUND);
            } else if (it.styles[0] == LineStyle::Dashed) {
                const float pattern[] = {3, 3};
                style = strokeStyle(D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, pattern, 2, 0, D2D1_CAP_STYLE_FLAT);
            }
            context_->DrawGeometry(g.Get(), brush(it.colors[0]), wd[0], style);
            return;
        }
        // Four trapezoids: the sides may differ in width and color.
        const float x0 = it.x, y0 = it.y, x1 = it.x + it.w, y1 = it.y + it.h;
        const bool round = rounded(it.radii);
        bool clipped = false;
        if (round) {
            // Solid sides of one width and color, where each rounded corner has both of its sides: one stroke along the
            // middle of the sides that are there (a field outline in parts is so).
            const auto on = [&](int s) { return wd[s] > 0 && it.colors[s].a > 0; };
            int first = -1, ref = -1;
            bool plain = true;
            for (int s = 0; s < 4; ++s) {
                const int prev = (s + 3) % 4;
                if (!on(s)) {
                    first = (s + 1) % 4;
                    continue;
                }
                if (ref < 0)
                    ref = s;
                plain = plain && it.styles[s] == LineStyle::Solid && wd[s] == wd[ref] && std::memcmp(&it.colors[s], &it.colors[ref], 4) == 0;
                // (Corner s is where side s starts and the side before it ends.)
                if (!on(prev) && it.radii[s] > 0)
                    plain = false;
                if (!on((s + 1) % 4) && it.radii[(s + 1) % 4] > 0)
                    plain = false;
            }
            if (plain && ref >= 0 && first >= 0) {
                const float half = wd[ref] / 2;
                const float l = x0 + (on(3) ? half : 0), t = y0 + (on(0) ? half : 0), r = x1 - (on(1) ? half : 0), b = y1 - (on(2) ? half : 0);
                const D2D1_POINT_2F corner[4] = {{l, t}, {r, t}, {r, b}, {l, b}};
                const D2D1_POINT_2F dir[4] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
                const float limit = std::min(r - l, b - t) / 2;
                const auto radius = [&](int c) { return std::clamp(it.radii[c] - half, 0.f, std::max(0.f, limit)); };
                PathBuilder path;
                for (int k = 0; k < 4; ++k) {
                    const int s = (first + k) % 4, next = (s + 1) % 4;
                    if (!on(s))
                        continue;
                    const float ra = on((s + 3) % 4) ? radius(s) : 0, rb = on(next) ? radius(next) : 0;
                    const D2D1_POINT_2F a = {corner[s].x + dir[s].x * ra, corner[s].y + dir[s].y * ra};
                    const D2D1_POINT_2F e = {corner[next].x - dir[s].x * rb, corner[next].y - dir[s].y * rb};
                    if (k > 0 && on((s + 3) % 4))
                        path.arcTo(corner[s].x, corner[s].y, a.x, a.y, ra);
                    else
                        path.moveTo(a.x, a.y);
                    path.lineTo(e.x, e.y);
                }
                if (ComPtr<ID2D1PathGeometry> g = path.finish())
                    context_->DrawGeometry(g.Get(), brush(it.colors[ref]), wd[ref]);
                return;
            }
            // Rounded corners: only the ring between the outer and the inner rounded edge shows.
            PathBuilder ring(true);
            addRoundedRect(ring, it.x, it.y, it.w, it.h, it.radii);
            addRoundedRect(ring, it.x + wd[3], it.y + wd[0], std::max(0.f, it.w - wd[1] - wd[3]), std::max(0.f, it.h - wd[0] - wd[2]), it.radii,
                           std::max(std::max(wd[0], wd[1]), std::max(wd[2], wd[3])));
            if (ComPtr<ID2D1PathGeometry> g = ring.finish()) {
                save();
                clipGeometry(g.Get());
                clipped = true;
            }
        }
        const D2D1_POINT_2F outer[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
        const D2D1_POINT_2F inner[4] = {{x0 + wd[3], y0 + wd[0]}, {x1 - wd[1], y0 + wd[0]}, {x1 - wd[1], y1 - wd[2]}, {x0 + wd[3], y1 - wd[2]}};
        auto quad = [&](const D2D1_POINT_2F (&q)[4], RGBA color) {
            PathBuilder path;
            path.moveTo(q[0].x, q[0].y);
            for (int i = 1; i < 4; ++i)
                path.lineTo(q[i].x, q[i].y);
            path.close();
            if (ComPtr<ID2D1PathGeometry> g = path.finish())
                context_->FillGeometry(g.Get(), brush(color));
        };
        for (int side = 0; side < 4; ++side) {
            if (wd[side] <= 0 || it.colors[side].a == 0)
                continue;
            const int a = side, b = (side + 1) % 4;
            if (it.styles[side] == LineStyle::Double && wd[side] >= 3) {
                // Two lines of a third each.
                for (int part = 0; part < 2; ++part) {
                    const float t0 = part == 0 ? 0.f : 2.f / 3, t1 = part == 0 ? 1.f / 3 : 1.f;
                    auto mix = [](D2D1_POINT_2F p, D2D1_POINT_2F q, float t) { return D2D1::Point2F(p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t); };
                    const D2D1_POINT_2F q[4] = {mix(outer[a], inner[a], t0), mix(outer[b], inner[b], t0), mix(outer[b], inner[b], t1),
                                                mix(outer[a], inner[a], t1)};
                    quad(q, it.colors[side]);
                }
                continue;
            }
            // (A side that is a rectangle, the usual case: a rectangle is faster than a path.)
            if (!round && wd[(side + 3) % 4] == 0 && wd[(side + 1) % 4] == 0) {
                const D2D1_RECT_F r = side == 0   ? D2D1::RectF(x0, y0, x1, y0 + wd[0])
                                      : side == 1 ? D2D1::RectF(x1 - wd[1], y0, x1, y1)
                                      : side == 2 ? D2D1::RectF(x0, y1 - wd[2], x1, y1)
                                                  : D2D1::RectF(x0, y0, x0 + wd[3], y1);
                context_->FillRectangle(r, brush(it.colors[side]));
                continue;
            }
            const D2D1_POINT_2F q[4] = {outer[a], outer[b], inner[b], inner[a]};
            quad(q, it.colors[side]);
        }
        if (clipped)
            restore();
    }

    void drawRun(const GlyphRun& run, float x, float y, ID2D1Brush* b)
    {
        const DWRITE_GLYPH_RUN glyphs{run.face.Get(),
                                      run.size,
                                      UINT32(run.glyphs.size()),
                                      run.glyphs.data(),
                                      run.advances.empty() ? nullptr : run.advances.data(),
                                      run.offsets.empty() ? nullptr : run.offsets.data(),
                                      run.sideways,
                                      run.bidiLevel};
        context_->DrawGlyphRun(D2D1::Point2F(x + run.x, y + run.y), &glyphs, b, DWRITE_MEASURING_MODE_NATURAL);
    }

    void drawText(const DisplayItem& it)
    {
        auto* font = dynamic_cast<WinFont*>(it.font);
        if (!font || it.textLength == 0 || it.color.a == 0)
            return;
        std::shared_ptr<const Line> line = font->line(list_.textOf(it), it.letterSpacing);
        if (!line)
            return;
        const bool gray = !it.smooth && layers_ == 0 && textMode_ == D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;
        if (gray)
            context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ID2D1SolidColorBrush* b = brush(it.color);
        for (const GlyphRun& run : line->runs) {
            if (run.layerCount == 0) {
                drawRun(run, it.x, it.y, b);
                continue;
            }
            // A color glyph: its layers, each in its color.
            for (std::uint32_t i = run.layerBegin; i < run.layerBegin + run.layerCount; ++i) {
                const GlyphRun::Layer& layer = line->layers[i];
                if (layer.textColor) {
                    brush_->SetColor(colorOf(it.color));
                } else {
                    D2D1_COLOR_F c = layer.color;
                    c.a *= it.color.a / 255.f;
                    brush_->SetColor(c);
                }
                drawRun(line->colorRuns[layer.run], it.x, it.y, b);
            }
            // (The layers changed the color of the brush: the next runs have the color of the text.)
            b = brush(it.color);
        }
        if (gray)
            context_->SetTextAntialiasMode(textMode_);
    }

    void drawImage(const DisplayItem& it)
    {
        if (it.index >= list_.images.size() || !list_.images[it.index])
            return;
        auto* image = dynamic_cast<WinImage*>(list_.images[it.index].get());
        if (!image || !image->bitmap())
            return;
        const bool clipped = rounded(it.radii);
        if (clipped) {
            save();
            clipRounded(it.x, it.y, it.w, it.h, it.radii);
        }
        // Without a rotation, the image goes to whole device pixels, from a copy of that size (WinImage::scaled).
        const D2D1_MATRIX_3X2_F m = transform();
        const bool upright = axisAligned(m) && m._11 > 0 && m._22 > 0;
        if (it.tiled && it.tileW > 0.5f && it.tileH > 0.5f) {
            // The tiles: a brush that repeats the image (one copy at the size of a tile).
            ID2D1Bitmap1* picture = image->bitmap();
            if (upright && !image->transient) {
                const float dw = std::round(it.tileW * m._11), dh = std::round(it.tileH * m._22);
                if (dw >= 1 && dh >= 1)
                    if (ID2D1Bitmap1* copy = image->scaled(UINT32(dw), UINT32(dh)))
                        picture = copy;
            }
            const D2D1_SIZE_U size = picture->GetPixelSize();
            ComPtr<ID2D1BitmapBrush1> tiles;
            const D2D1_BITMAP_BRUSH_PROPERTIES1 properties{D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_INTERPOLATION_MODE_LINEAR};
            const D2D1_BRUSH_PROPERTIES placement{1, Matrix::Scale(it.tileW / float(size.width), it.tileH / float(size.height)) *
                                                         Matrix::Translation(it.originX, it.originY)};
            if (SUCCEEDED(context_->CreateBitmapBrush(picture, properties, placement, tiles.GetAddressOf())))
                context_->FillRectangle(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), tiles.Get());
        } else {
            float x = it.x, y = it.y, w = it.w, h = it.h;
            ID2D1Bitmap1* picture = image->bitmap();
            D2D1_INTERPOLATION_MODE mode = D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
            if (upright) {
                const float l = x * m._11 + m._31, t = y * m._22 + m._32;
                const float dw = std::round(w * m._11), dh = std::round(h * m._22);
                // (A frame of a video is drawn once: no copy.)
                if (ID2D1Bitmap1* copy = dw >= 1 && dh >= 1 && !image->transient ? image->scaled(UINT32(dw), UINT32(dh)) : nullptr) {
                    x = (std::round(l) - m._31) / m._11, y = (std::round(t) - m._32) / m._22;
                    w = dw / m._11, h = dh / m._22;
                    picture = copy;
                    mode = D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
                }
            }
            context_->DrawBitmap(picture, D2D1::RectF(x, y, x + w, y + h), 1, mode, nullptr, nullptr);
        }
        if (clipped)
            restore();
    }

    /// The stops of a gradient for Direct2D, kept: to make them is costly, and pages draw the same gradients again.
    ID2D1GradientStopCollection* stops(const std::vector<D2D1_GRADIENT_STOP>& list)
    {
        static DeviceCache<ID2D1GradientStopCollection> cache(512);
        std::string key(reinterpret_cast<const char*>(list.data()), list.size() * sizeof(D2D1_GRADIENT_STOP));
        if (ID2D1GradientStopCollection* found = cache.find(key))
            return found;
        ComPtr<ID2D1GradientStopCollection> made;
        // (Premultiplied colors between the stops, in sRGB: as CSS has them.)
        ComPtr<ID2D1GradientStopCollection1> one;
        if (FAILED(context_->CreateGradientStopCollection(list.data(), UINT32(list.size()), D2D1_COLOR_SPACE_SRGB, D2D1_COLOR_SPACE_SRGB,
                                                          D2D1_BUFFER_PRECISION_8BPC_UNORM, D2D1_EXTEND_MODE_CLAMP,
                                                          D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, one.GetAddressOf())))
            return nullptr;
        made = one;
        return cache.add(key, made);
    }

    void drawGradient(const DisplayItem& it)
    {
        if (it.index >= list_.gradients.size())
            return;
        const DisplayGradient& g = list_.gradients[it.index];
        if (g.count == 0)
            return;
        std::vector<float> locations;
        std::vector<D2D1_COLOR_F> colors;
        auto add = [&](int i, float at) {
            colors.push_back(colorOf(g.colors[i]));
            locations.push_back(at);
        };
        // A repeating gradient: its stops again and again over the line. The line is then from `from` to `to` (parts of
        // the line of the plain gradient), so that the first and the last copy are whole.
        float from = 0, to = 1;
        const float first = g.stops[0], period = g.stops[g.count - 1] - first;
        if (g.repeating && period > 0.002f && (first > 0 || first + period < 1)) {
            from = first - std::ceil(first / period) * period;
            to = from;
            for (; to < 1; to += period)
                for (int i = 0; i < g.count; ++i)
                    add(i, to + g.stops[i] - first);
            for (float& at : locations)
                at = (at - from) / (to - from);
        } else {
            for (int i = 0; i < g.count; ++i)
                add(i, g.stops[i]);
        }
        const bool clipped = rounded(it.radii);
        save();
        if (clipped)
            clipRounded(it.x, it.y, it.w, it.h, it.radii);
        const D2D1_RECT_F box = D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h);
        const float cx = it.x + it.w * (g.radial ? g.cx : 0.5f), cy = it.y + it.h * (g.radial ? g.cy : 0.5f);
        if (g.conic) {
            drawConic(it, g, locations, colors, from, to);
        } else if (g.radial) {
            // An ellipse (to the farthest corner when no radii are given). The stops are at their radii: the part of a
            // repeating one before the center is left out, with the color at the center.
            const float rx = g.rx >= 0 ? g.rx : it.w / 2 * std::sqrt(2.f), ry = g.rx >= 0 ? g.ry : it.h / 2 * std::sqrt(2.f);
            std::vector<D2D1_GRADIENT_STOP> list;
            for (std::size_t i = 0; i < locations.size(); ++i) {
                const float at = to > 0 ? (from + locations[i] * (to - from)) / to : 0;
                if (at < 0 && i + 1 < locations.size()) {
                    const float next = (from + locations[i + 1] * (to - from)) / to;
                    if (next > 0) {
                        const float f = -at / (next - at);
                        const D2D1_COLOR_F a = colors[i], b = colors[i + 1];
                        list.push_back(D2D1_GRADIENT_STOP{0, D2D1_COLOR_F{a.r + (b.r - a.r) * f, a.g + (b.g - a.g) * f, a.b + (b.b - a.b) * f,
                                                                          a.a + (b.a - a.a) * f}});
                    }
                    continue;
                }
                list.push_back(D2D1_GRADIENT_STOP{std::max(at, 0.f), colors[i]});
            }
            ID2D1GradientStopCollection* collection = list.empty() ? nullptr : stops(list);
            ComPtr<ID2D1RadialGradientBrush> radial;
            if (collection && rx * to > 0 && ry * to > 0 &&
                SUCCEEDED(context_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), rx * to,
                                                                                                  ry * to),
                                                              collection, radial.GetAddressOf()))) {
                context_->FillRectangle(box, radial.Get());
            } else if (!list.empty()) {
                // (A radius of 0: the color of the last stop.)
                brush_->SetColor(list.back().color);
                context_->FillRectangle(box, brush_.Get());
            }
        } else {
            const float a = g.angle * float(M_PI) / 180;
            const float dx = std::sin(a), dy = -std::cos(a);
            const float half = (std::abs(it.w * std::sin(a)) + std::abs(it.h * std::cos(a))) / 2;
            const float t0 = 2 * from - 1, t1 = 2 * to - 1;
            std::vector<D2D1_GRADIENT_STOP> list;
            for (std::size_t i = 0; i < locations.size(); ++i)
                list.push_back(D2D1_GRADIENT_STOP{locations[i], colors[i]});
            ID2D1GradientStopCollection* collection = stops(list);
            ComPtr<ID2D1LinearGradientBrush> linear;
            if (collection &&
                SUCCEEDED(context_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(cx + dx * half * t0, cy + dy * half * t0),
                                                                                                  D2D1::Point2F(cx + dx * half * t1, cy + dy * half * t1)),
                                                              collection, linear.GetAddressOf())))
                context_->FillRectangle(box, linear.Get());
        }
        restore();
    }

    /// A conic gradient: a picture in device pixels, where each pixel has the color of its angle about the center (4
    /// samples a pixel). Kept by its gradient, size and scale.
    void drawConic(const DisplayItem& it, const DisplayGradient& g, const std::vector<float>& locations, const std::vector<D2D1_COLOR_F>& colors,
                   float from, float to)
    {
        float scale = scaleOf(transform());
        scale = std::min(scale, 2048 / std::max(1.f, std::max(it.w, it.h)));
        const int w = std::max(1, int(std::ceil(it.w * scale))), h = std::max(1, int(std::ceil(it.h * scale)));
        static DeviceCache<ID2D1Bitmap1> cache(16u * 1024 * 1024);
        const std::string key = keyOf(g, w, h, scale, it.w, it.h);
        ID2D1Bitmap1* picture = cache.find(key);
        if (!picture) {
            const std::size_t n = locations.size();
            auto sample = [&](float t, float* rgba) {
                t = from + (t - from) - std::floor((t - from) / (to - from)) * (to - from);  // into the line
                const float u = (t - from) / (to - from);
                std::size_t k = 0;
                while (k + 1 < n && locations[k + 1] <= u)
                    ++k;
                const D2D1_COLOR_F c0 = colors[k];
                if (u < locations[0] || k + 1 >= n) {
                    rgba[0] += c0.r * c0.a, rgba[1] += c0.g * c0.a, rgba[2] += c0.b * c0.a, rgba[3] += c0.a;
                    return;
                }
                const D2D1_COLOR_F c1 = colors[k + 1];
                const float span = locations[k + 1] - locations[k], f = span > 0 ? (u - locations[k]) / span : 0;
                rgba[0] += c0.r * c0.a * (1 - f) + c1.r * c1.a * f;
                rgba[1] += c0.g * c0.a * (1 - f) + c1.g * c1.a * f;
                rgba[2] += c0.b * c0.a * (1 - f) + c1.b * c1.a * f;
                rgba[3] += c0.a * (1 - f) + c1.a * f;
            };
            std::vector<std::uint8_t> pixels(std::size_t(w) * std::size_t(h) * 4);
            const float ox = it.w * g.cx, oy = it.h * g.cy, start = g.angle / 360;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float rgba[4] = {0, 0, 0, 0};
                    for (int s = 0; s < 4; ++s) {
                        const float px = (float(x) + (s & 1 ? 0.75f : 0.25f)) / scale - ox, py = (float(y) + (s & 2 ? 0.75f : 0.25f)) / scale - oy;
                        float t = std::atan2(px, -py) / (2 * float(M_PI)) - start;
                        t -= std::floor(t);
                        sample(t, rgba);
                    }
                    std::uint8_t* p = &pixels[(std::size_t(y) * std::size_t(w) + std::size_t(x)) * 4];
                    // (BGRA)
                    p[0] = std::uint8_t(std::clamp(rgba[2] / 4 * 255 + 0.5f, 0.f, 255.f));
                    p[1] = std::uint8_t(std::clamp(rgba[1] / 4 * 255 + 0.5f, 0.f, 255.f));
                    p[2] = std::uint8_t(std::clamp(rgba[0] / 4 * 255 + 0.5f, 0.f, 255.f));
                    p[3] = std::uint8_t(std::clamp(rgba[3] / 4 * 255 + 0.5f, 0.f, 255.f));
                }
            ComPtr<ID2D1Bitmap1> made;
            const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_NONE, nullptr};
            if (FAILED(context_->CreateBitmap(D2D1::SizeU(UINT32(w), UINT32(h)), pixels.data(), UINT32(w) * 4, properties, made.GetAddressOf())))
                return;
            picture = cache.add(key, made, std::size_t(w) * std::size_t(h));
        }
        context_->DrawBitmap(picture, D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), 1, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
    }

    void drawPath(const DisplayItem& it)
    {
        if (it.index >= list_.paths.size())
            return;
        const DisplayPath& p = list_.paths[it.index];
        ComPtr<ID2D1PathGeometry> path = createPath(list_, p);
        if (!path)
            return;
        if (p.fillGradient >= 0) {
            save();
            clipGeometry(path.Get());
            DisplayItem g = it;
            g.kind = DisplayItem::Kind::Gradient;
            g.index = std::uint32_t(p.fillGradient);
            std::fill(std::begin(g.radii), std::end(g.radii), 0.f);
            drawGradient(g);
            restore();
        } else if (p.fill.a) {
            context_->FillGeometry(path.Get(), brush(p.fill));
        }
        if (p.stroke.a && p.strokeWidth > 0) {
            static const D2D1_CAP_STYLE caps[] = {D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_SQUARE};
            static const D2D1_LINE_JOIN joins[] = {D2D1_LINE_JOIN_MITER_OR_BEVEL, D2D1_LINE_JOIN_ROUND, D2D1_LINE_JOIN_BEVEL};
            const D2D1_CAP_STYLE cap = caps[std::min<int>(p.lineCap, 2)];
            float dashes[6];
            for (int i = 0; i < p.dashCount; ++i)
                dashes[i] = p.dashes[i] / p.strokeWidth;
            ID2D1StrokeStyle* style = strokeStyle(cap, joins[std::min<int>(p.lineJoin, 2)], dashes, p.dashCount, p.dashOffset / p.strokeWidth, cap);
            context_->DrawGeometry(path.Get(), brush(p.stroke), p.strokeWidth, style);
        }
    }

    /// The picture of a blurred box (white, in its alpha), kept: a page has the same shadows frame after frame, and a
    /// blur costs much more than a copy. `inset`: the frame around the hole of the box instead.
    ID2D1Bitmap1* blurredBox(float w, float h, const float* radii, float sigma, float margin, float holeX, float holeY, bool inset, float scale)
    {
        static DeviceCache<ID2D1Bitmap1> cache(24u * 1024 * 1024);
        const std::string key = keyOf(w, h, radii[0], radii[1], radii[2], radii[3], sigma, margin, holeX, holeY, inset, scale);
        if (ID2D1Bitmap1* found = cache.find(key))
            return found;
        const UINT32 pw = UINT32(std::ceil((w + 2 * margin) * scale)), ph = UINT32(std::ceil((h + 2 * margin) * scale));
        if (pw == 0 || ph == 0 || std::size_t(pw) * ph > 16u * 1024 * 1024)
            return nullptr;
        ID2D1DeviceContext* scratch = scratchContext(depth_ + 1);
        ComPtr<ID2D1Bitmap1> shape = createTarget(scratch, pw, ph), out = createTarget(scratch, pw, ph);
        if (!shape || !out)
            return nullptr;
        ComPtr<ID2D1SolidColorBrush> white;
        scratch->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), white.GetAddressOf());
        scratch->SetTarget(shape.Get());
        scratch->BeginDraw();
        scratch->Clear(D2D1::ColorF(0, 0, 0, 0));
        scratch->SetTransform(Matrix::Scale(scale, scale) * Matrix::Identity());
        if (!inset) {
            if (ComPtr<ID2D1Geometry> g = roundedGeometry(margin, margin, w, h, radii))
                scratch->FillGeometry(g.Get(), white.Get());
        } else {
            PathBuilder frame(true);
            frame.moveTo(0, 0);
            frame.lineTo(w + 2 * margin, 0);
            frame.lineTo(w + 2 * margin, h + 2 * margin);
            frame.lineTo(0, h + 2 * margin);
            frame.close();
            addRoundedRect(frame, margin + holeX, margin + holeY, std::max(0.f, w - 2 * holeX), std::max(0.f, h - 2 * holeY), radii);
            if (ComPtr<ID2D1PathGeometry> g = frame.finish())
                scratch->FillGeometry(g.Get(), white.Get());
        }
        scratch->SetTransform(Matrix::Identity());
        scratch->EndDraw();
        ComPtr<ID2D1Effect> blur;
        if (FAILED(scratch->CreateEffect(CLSID_D2D1GaussianBlur, blur.GetAddressOf())))
            return nullptr;
        blur->SetInput(0, shape.Get());
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma * scale);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, inset ? D2D1_BORDER_MODE_HARD : D2D1_BORDER_MODE_SOFT);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
        scratch->SetTarget(out.Get());
        scratch->BeginDraw();
        scratch->Clear(D2D1::ColorF(0, 0, 0, 0));
        scratch->DrawImage(blur.Get());
        const HRESULT hr = scratch->EndDraw();
        scratch->SetTarget(nullptr);
        if (FAILED(hr))
            return nullptr;
        return cache.add(key, out, std::size_t(pw) * ph);
    }

    void drawShadow(const DisplayItem& it)
    {
        if (it.color.a == 0)
            return;
        const float distant = 100000;
        const float scale = std::max(0.01f, scaleOf(transform()));
        const float sigma = it.blur / 2;
        if (!it.inset) {
            // Not under the box itself.
            save();
            if (ComPtr<ID2D1Geometry> box = roundedGeometry(it.x, it.y, it.w, it.h, it.radii)) {
                ComPtr<ID2D1RectangleGeometry> all;
                graphics().factory->CreateRectangleGeometry(D2D1::RectF(it.x - distant, it.y - distant, it.x + it.w + distant, it.y + it.h + distant),
                                                            all.GetAddressOf());
                ID2D1Geometry* parts[] = {all.Get(), box.Get()};
                ComPtr<ID2D1GeometryGroup> outside;
                if (all && SUCCEEDED(graphics().factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, parts, 2, outside.GetAddressOf())))
                    pushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), outside.Get()));
            }
            float r[4];
            for (int i = 0; i < 4; ++i)
                r[i] = it.radii[i] > 0 ? it.radii[i] + it.spread : 0;
            const float x = it.x + it.dx - it.spread, y = it.y + it.dy - it.spread, w = it.w + 2 * it.spread, h = it.h + 2 * it.spread;
            if (sigma <= 0) {
                if (ComPtr<ID2D1Geometry> g = roundedGeometry(x, y, w, h, r))
                    context_->FillGeometry(g.Get(), brush(it.color));
            } else {
                const float margin = std::ceil(sigma * 3);
                maskWith(blurredBox(w, h, r, sigma, margin, 0, 0, false, scale), x - margin, y - margin, w + 2 * margin, h + 2 * margin, it.color);
            }
            restore();
            return;
        }
        save();
        clipRounded(it.x, it.y, it.w, it.h, it.radii);
        float r[4];
        for (int i = 0; i < 4; ++i)
            r[i] = std::max(0.f, it.radii[i] - it.spread);
        if (sigma <= 0) {
            PathBuilder frame(true);
            frame.moveTo(it.x - it.w - distant, it.y - it.h - distant);
            frame.lineTo(it.x + 2 * it.w + distant, it.y - it.h - distant);
            frame.lineTo(it.x + 2 * it.w + distant, it.y + 2 * it.h + distant);
            frame.lineTo(it.x - it.w - distant, it.y + 2 * it.h + distant);
            frame.close();
            addRoundedRect(frame, it.x + it.dx + it.spread, it.y + it.dy + it.spread, it.w - 2 * it.spread, it.h - 2 * it.spread, r);
            if (ComPtr<ID2D1PathGeometry> g = frame.finish())
                context_->FillGeometry(g.Get(), brush(it.color));
        } else {
            // The frame around the hole, blurred, in a picture as large as the box and the blur, moved by the offset.
            const float margin = std::ceil(sigma * 3) + std::max(std::abs(it.dx), std::abs(it.dy));
            float hole[4];
            std::copy(r, r + 4, hole);
            ID2D1Bitmap1* picture = blurredBox(it.w, it.h, hole, sigma, margin, it.spread, it.spread, true, scale);
            maskWith(picture, it.x + it.dx - margin, it.y + it.dy - margin, it.w + 2 * margin, it.h + 2 * margin, it.color);
        }
        restore();
    }

    /// Fills x, y, w, h with the color where the picture has alpha.
    void maskWith(ID2D1Bitmap1* picture, float x, float y, float w, float h, RGBA color)
    {
        if (!picture)
            return;
        const D2D1_ANTIALIAS_MODE mode = context_->GetAntialiasMode();
        context_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        context_->FillOpacityMask(picture, brush(color), D2D1::RectF(x, y, x + w, y + h), nullptr);
        context_->SetAntialiasMode(mode);
    }

    void drawLine(const DisplayItem& it)
    {
        const float thick = std::max(1.f, it.h);
        switch (it.lineStyle) {
        case LineStyle::Solid: context_->FillRectangle(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + thick), brush(it.color)); break;
        case LineStyle::Double:
            context_->FillRectangle(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + thick), brush(it.color));
            context_->FillRectangle(D2D1::RectF(it.x, it.y + thick * 2, it.x + it.w, it.y + thick * 3), brush(it.color));
            break;
        case LineStyle::Dotted:
        case LineStyle::Dashed: {
            const float pattern[] = {it.lineStyle == LineStyle::Dotted ? 1.f : 3.f, it.lineStyle == LineStyle::Dotted ? 1.f : 2.f};
            ID2D1StrokeStyle* style = strokeStyle(D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, pattern, 2, 0, D2D1_CAP_STYLE_FLAT);
            context_->DrawLine(D2D1::Point2F(it.x, it.y + thick / 2), D2D1::Point2F(it.x + it.w, it.y + thick / 2), brush(it.color), thick, style);
            break;
        }
        case LineStyle::Wavy: {
            const float amp = thick * 1.5f, step = thick * 3;
            PathBuilder path;
            path.moveTo(it.x, it.y + amp);
            for (float x = it.x; x < it.x + it.w; x += step * 2) {
                path.quadTo(x + step / 2, it.y - amp, x + step, it.y + amp);
                path.quadTo(x + step * 1.5f, it.y + amp * 3, x + step * 2, it.y + amp);
            }
            if (ComPtr<ID2D1PathGeometry> g = path.finish())
                context_->DrawGeometry(g.Get(), brush(it.color), thick);
            break;
        }
        }
    }

    // -------------------------------------------------------------------------------- pictures in pictures ---

    /// Draws the items [begin, end) into a picture of the device pixels `area`, with the transform of the context.
    ComPtr<ID2D1Bitmap1> picture(const DisplayItem* items, std::size_t begin, std::size_t end, const D2D1_RECT_F& area, float shrink,
                                 D2D1_COLOR_F background)
    {
        const UINT32 pw = UINT32(std::ceil((area.right - area.left) * shrink)), ph = UINT32(std::ceil((area.bottom - area.top) * shrink));
        ID2D1DeviceContext* scratch = scratchContext(depth_ + 1);
        ComPtr<ID2D1Bitmap1> target = createTarget(scratch, pw, ph);
        if (!target)
            return nullptr;
        const D2D1_MATRIX_3X2_F m = transform();
        scratch->SetTarget(target.Get());
        scratch->BeginDraw();
        scratch->Clear(background);
        scratch->SetTransform(Matrix::ReinterpretBaseType(&m)[0] * Matrix::Translation(-area.left, -area.top) * Matrix::Scale(shrink, shrink));
        DrawOptions inner;
        inner.clip = D2D1::RectF(0, 0, float(pw), float(ph));
        Renderer(scratch, list_, inner, depth_ + 1).draw(items, begin, end);
        scratch->SetTransform(Matrix::Identity());
        const HRESULT hr = scratch->EndDraw();
        scratch->SetTarget(nullptr);
        return SUCCEEDED(hr) ? target : nullptr;
    }

    /// A Mask group: the items of the mask draw into a picture of the area that shows, in device pixels: gray on black
    /// (the luminance times the alpha), or the alpha alone. That picture is the opacity of a layer for what follows.
    void mask(const DisplayItem& it, const DisplayItem* items, std::size_t begin, std::size_t end)
    {
        if (it.w > 0)
            clipRect(it.x, it.y, it.w, it.h);
        const D2D1_RECT_F device = D2D1::RectF(std::floor(clip_.left), std::floor(clip_.top), std::ceil(clip_.right), std::ceil(clip_.bottom));
        const float pw = device.right - device.left, ph = device.bottom - device.top;
        ComPtr<ID2D1Bitmap1> drawn;
        if (pw >= 1 && ph >= 1 && pw * ph <= 64.f * 1024 * 1024)
            drawn = picture(items, begin, end, device, 1, it.inset ? D2D1::ColorF(0, 0, 0, 0) : D2D1::ColorF(0, 0, 0, 1));
        if (!drawn) {
            clipNothing();
            return;
        }
        ComPtr<ID2D1Image> alpha = drawn;
        if (!it.inset) {
            // The luminance into the alpha.
            ComPtr<ID2D1Effect> matrix;
            if (SUCCEEDED(context_->CreateEffect(CLSID_D2D1ColorMatrix, matrix.GetAddressOf()))) {
                const D2D1_MATRIX_5X4_F m = D2D1::Matrix5x4F(0, 0, 0, 0.2125f, 0, 0, 0, 0.7154f, 0, 0, 0, 0.0721f, 0, 0, 0, 0, 0, 0, 0, 0);
                matrix->SetInput(0, drawn.Get());
                matrix->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);
                matrix->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT);
                matrix->GetOutput(alpha.ReleaseAndGetAddressOf());
            }
        }
        // The brush is in the space of the drawing: its pixels go to the device pixels of the area.
        D2D1_MATRIX_3X2_F inverse = transform();
        if (!D2D1InvertMatrix(&inverse)) {
            clipNothing();
            return;
        }
        ComPtr<ID2D1ImageBrush> opacity;
        const D2D1_IMAGE_BRUSH_PROPERTIES properties{D2D1::RectF(0, 0, pw, ph), D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                     D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR};
        const D2D1_BRUSH_PROPERTIES placement{1, Matrix::Translation(device.left, device.top) * Matrix::ReinterpretBaseType(&inverse)[0]};
        if (FAILED(context_->CreateImageBrush(alpha.Get(), properties, placement, opacity.GetAddressOf()))) {
            clipNothing();
            return;
        }
        pushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, Matrix::Identity(), 1, opacity.Get()));
    }

#if WEBKIT_WITH_TRANSFORMS_3D
    /// A Transform with a perspective: the items draw into a flat picture, and Direct2D draws the picture with its slant.
    void perspective(const DisplayItem& it, const DisplayItem* items, std::size_t begin, std::size_t end)
    {
        const D2D1_MATRIX_3X2_F now = transform();
        PlaneBounds part, shown;
        if (!perspectiveBounds(it, PlaneBounds{it.x, it.y, it.x + it.w, it.y + it.h}, part, shown))
            return;
        const D2D1_RECT_F device = intersect(clip_, transformedBounds(D2D1::RectF(shown.l, shown.t, shown.r, shown.b), now));
        if (device.right <= device.left || device.bottom <= device.top)
            return;
        // The pixels of the picture for a px: as many as the largest place of it has.
        float scale = 0;
        for (const float x : {part.l, (part.l + part.r) / 2, part.r})
            for (const float y : {part.t, (part.t + part.b) / 2, part.b}) {
                const float w = it.p[0] * x + it.p[1] * y + it.p[2];
                if (w > 1 / 64.f)
                    scale = std::max(scale, std::sqrt(std::max(it.m[0] * it.m[0] + it.m[1] * it.m[1], it.m[2] * it.m[2] + it.m[3] * it.m[3])) / w);
            }
        scale = std::clamp(scale * scaleOf(now), 0.01f, 4 * std::max(1.f, scaleOf(now)));
        // (With an empty edge of 1 pixel: the picture then has smooth sides.)
        const float w = part.r - part.l, h = part.b - part.t;
        while (scale * w > 4096 || scale * h > 4096 || scale * scale * w * h > 8e6f)
            scale /= 2;
        const D2D1_RECT_F area = D2D1::RectF(part.l - 1 / scale, part.t - 1 / scale, part.r + 1 / scale, part.b + 1 / scale);
        const UINT32 pw = UINT32(std::ceil((area.right - area.left) * scale)), ph = UINT32(std::ceil((area.bottom - area.top) * scale));
        ID2D1DeviceContext* scratch = scratchContext(depth_ + 1);
        ComPtr<ID2D1Bitmap1> target = createTarget(scratch, pw, ph);
        if (!target)
            return;
        scratch->SetTarget(target.Get());
        scratch->BeginDraw();
        scratch->Clear(D2D1::ColorF(0, 0, 0, 0));
        scratch->SetTransform(Matrix::Translation(-area.left, -area.top) * Matrix::Scale(scale, scale));
        DrawOptions inner;
        inner.clip = D2D1::RectF(0, 0, float(pw), float(ph));
        Renderer(scratch, list_, inner, depth_ + 1).draw(items, begin, end);
        scratch->SetTransform(Matrix::Identity());
        const HRESULT hr = scratch->EndDraw();
        scratch->SetTarget(nullptr);
        if (FAILED(hr))
            return;
        const D2D1_RECT_F to = D2D1::RectF(area.left, area.top, area.left + float(pw) / scale, area.top + float(ph) / scale);
        const D2D1_MATRIX_4X4_F m = D2D1::Matrix4x4F(it.m[0], it.m[1], 0, it.p[0], it.m[2], it.m[3], 0, it.p[1], 0, 0, 1, 0, it.m[4], it.m[5], 0, it.p[2]);
        context_->DrawBitmap(target.Get(), &to, 1, D2D1_INTERPOLATION_MODE_ANISOTROPIC, nullptr, &m);
    }
#endif

    /// A Filter group: the items begin ... end draw into a picture of the filter's area in device pixels (the part that
    /// can show, and what the filter can bring into it); the filter runs on the picture; the picture goes to the target.
    void filter(const DisplayItem& it, const DisplayItem* items, std::size_t begin, std::size_t end)
    {
        if (it.index >= list_.filters.size()) {
            draw(items, begin, end);
            return;
        }
        const D2D1_MATRIX_3X2_F m = transform();
        const float reach = std::ceil(it.spread * scaleOf(m)) + 1;
        const D2D1_RECT_F wanted = intersect(transformedBounds(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), m),
                                             D2D1::RectF(clip_.left - reach, clip_.top - reach, clip_.right + reach, clip_.bottom + reach));
        const D2D1_RECT_F device = D2D1::RectF(std::floor(wanted.left), std::floor(wanted.top), std::ceil(wanted.right), std::ceil(wanted.bottom));
        const float dw = device.right - device.left, dh = device.bottom - device.top;
        if (dw < 1 || dh < 1)
            return;
        // (At most 4 million pixels: a larger area has a picture with fewer pixels.)
        float shrink = 1;
        while (dw * dh * shrink * shrink > 4e6f)
            shrink /= 2;
        // The group, clipped to the area of the filter.
        save();
        clipRect(it.x, it.y, it.w, it.h);
        const DisplayFilter& f = list_.filters[it.index];
        ComPtr<ID2D1Bitmap1> drawn;
        {
            // (Without the clip of the area: the picture is made in the space of the drawing, and clipped when drawn.)
            Saved& s = stack_.back();
            const D2D1_RECT_F keep = clip_;
            clip_ = s.clip;
            drawn = picture(items, begin, end, device, shrink, D2D1::ColorF(0, 0, 0, 0));
            clip_ = keep;
        }
        runOnPicture(f, drawn.Get(), device, shrink, m);
        restore();
    }

    /// Runs the filter on the picture of the device pixels `device`, and draws the result there.
    void runOnPicture(const DisplayFilter& f, ID2D1Bitmap1* drawn, const D2D1_RECT_F& device, float shrink, const D2D1_MATRIX_3X2_F& m)
    {
        const UINT32 pw = UINT32(std::ceil((device.right - device.left) * shrink)), ph = UINT32(std::ceil((device.bottom - device.top) * shrink));
        std::vector<std::uint8_t> bgra(std::size_t(pw) * ph * 4);
        if (!drawn || !readPixels(scratchContext(depth_ + 1), drawn, 0, 0, pw, ph, bgra.data()))
            return;
        // Float pixels, premultiplied RGBA, in the color space of the filter (linear RGB, or sRGB).
        static float toLinear[256];
        static bool ready = false;
        if (!ready) {
            for (int i = 0; i < 256; ++i) {
                const float c = float(i) / 255;
                toLinear[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
            }
            ready = true;
        }
        std::vector<float> pixels(bgra.size());
        for (std::size_t i = 0; i < bgra.size(); i += 4) {
            const float a = bgra[i + 3] / 255.f;
            pixels[i + 3] = a;
            for (int k = 0; k < 3; ++k) {
                const std::uint8_t c = bgra[i + 2 - std::size_t(k)];
                if (!f.linear || a == 0) {
                    pixels[i + std::size_t(k)] = c / 255.f;
                } else {
                    const int straight = std::min(255, int(std::lround(c / a)));
                    pixels[i + std::size_t(k)] = toLinear[straight] * a;
                }
            }
        }
        const float fm[6] = {shrink * m._11, shrink * m._12, shrink * m._21, shrink * m._22, shrink * (m._31 - device.left), shrink * (m._32 - device.top)};
        runFilter(f, pixels.data(), int(pw), int(ph), fm);
        for (std::size_t i = 0; i < bgra.size(); i += 4) {
            const float a = std::clamp(pixels[i + 3], 0.f, 1.f);
            bgra[i + 3] = std::uint8_t(a * 255 + 0.5f);
            for (int k = 0; k < 3; ++k) {
                float c = std::clamp(pixels[i + std::size_t(k)], 0.f, a);
                if (f.linear && a > 0) {
                    const float straight = c / a;
                    c = (straight <= 0.0031308f ? straight * 12.92f : 1.055f * std::pow(straight, 1 / 2.4f) - 0.055f) * a;
                }
                bgra[i + 2 - std::size_t(k)] = std::uint8_t(std::clamp(c, 0.f, 1.f) * 255 + 0.5f);
            }
        }
        ComPtr<ID2D1Bitmap1> result;
        const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_NONE, nullptr};
        if (SUCCEEDED(context_->CreateBitmap(D2D1::SizeU(pw, ph), bgra.data(), pw * 4, properties, result.GetAddressOf()))) {
            context_->SetTransform(Matrix::Identity());
            context_->DrawBitmap(result.Get(), D2D1::RectF(device.left, device.top, device.left + float(pw) / shrink, device.top + float(ph) / shrink), 1,
                                 D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
            context_->SetTransform(m);
        }
    }

#if WEBKIT_WITH_FILTERS
    /// The items before `at` draw again into a picture of the box (they cannot be read back: open layers hold them);
    /// the filter runs on it. A backdrop under a backdrop is drawn too, to a depth of 3.
    void backdrop(const DisplayItem& it, const DisplayItem* items, std::size_t at)
    {
        if (it.index >= list_.filters.size() || depth_ >= 3)
            return;
        const D2D1_MATRIX_3X2_F m = transform();
        const D2D1_RECT_F shown = intersect(transformedBounds(D2D1::RectF(it.x, it.y, it.x + it.w, it.y + it.h), m), clip_);
        if (shown.right - shown.left < 1 || shown.bottom - shown.top < 1)
            return;
        const float reach = std::ceil(it.spread * scaleOf(m)) + 1;
        const D2D1_RECT_F area = intersect(D2D1::RectF(std::floor(shown.left - reach), std::floor(shown.top - reach), std::ceil(shown.right + reach),
                                                       std::ceil(shown.bottom + reach)), D2D1::RectF(0, 0, list_.width * scaleOf(rootTransform_) + reach, 1e6f));
        // (A strong blur needs few pixels.)
        float shrink = reach > 48 ? 0.25f : reach > 24 ? 0.5f : 1;
        while ((area.right - area.left) * (area.bottom - area.top) * shrink * shrink > 4e6f)
            shrink /= 2;
        const RGBA under = rootBegin_ == 0 ? list_.background : RGBA{0, 0, 0, 0};
        save();
        clipRounded(it.x, it.y, it.w, it.h, it.radii);
        context_->SetTransform(rootTransform_);
        const float a = under.a / 255.f;
        const ComPtr<ID2D1Bitmap1> drawn = picture(items, rootBegin_, at, area, shrink, D2D1::ColorF(under.r / 255.f, under.g / 255.f, under.b / 255.f, a));
        context_->SetTransform(m);
        runOnPicture(list_.filters[it.index], drawn.Get(), area, shrink, m);
        restore();
    }
#endif

    ID2D1DeviceContext* context_;
    const DisplayList& list_;
    const DrawOptions& options_;
    std::size_t depth_;
#if WEBKIT_WITH_FILTERS
    bool rooted_ = false;  ///< the first draw() set where this renderer starts:
    std::size_t rootBegin_ = 0;
    D2D1_MATRIX_3X2_F rootTransform_{};
#endif
    ComPtr<ID2D1SolidColorBrush> brush_;
    std::vector<Saved> stack_;
    D2D1_RECT_F clip_{};  ///< the bounds of the clip in device pixels
    int layers_ = 0;
    D2D1_TEXT_ANTIALIAS_MODE textMode_ = D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE;
};

}  // namespace

void drawDisplayItems(ID2D1DeviceContext* context, const DisplayList& list, const std::vector<DisplayItem>& items, const DrawOptions& options)
{
    const D2D1_MATRIX_3X2_F m = [&] {
        D2D1_MATRIX_3X2_F t;
        context->GetTransform(&t);
        return t;
    }();
    Renderer renderer(context, list, options, 0);
    ComPtr<ID2D1SolidColorBrush> background;
    context->CreateSolidColorBrush(colorOf(list.background), background.GetAddressOf());
    if (background)
        context->FillRectangle(D2D1::RectF(0, 0, std::max(list.width, 1.f), std::max(list.height, 1.f)), background.Get());
    context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderer.draw(items.data(), 0, items.size());
    context->SetTransform(m);
}

void drawDisplayList(ID2D1DeviceContext* context, const DisplayList& list, const DrawOptions& options)
{
    drawDisplayItems(context, list, list.items, options);
}

bool readPixels(ID2D1DeviceContext* context, ID2D1Bitmap1* bitmap, UINT32 x, UINT32 y, UINT32 w, UINT32 h, std::uint8_t* bgra)
{
    if (!context || !bitmap || w == 0 || h == 0)
        return false;
    ComPtr<ID2D1Bitmap1> staging;
    const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96,
                                             D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, nullptr};
    if (FAILED(context->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, properties, staging.GetAddressOf())))
        return false;
    const D2D1_POINT_2U at{0, 0};
    const D2D1_RECT_U from{x, y, x + w, y + h};
    if (FAILED(staging->CopyFromBitmap(&at, bitmap, &from)))
        return false;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &mapped)))
        return false;
    for (UINT32 row = 0; row < h; ++row)
        std::memcpy(bgra + std::size_t(row) * w * 4, mapped.bits + std::size_t(row) * mapped.pitch, std::size_t(w) * 4);
    staging->Unmap();
    return true;
}

}  // namespace webkit::platform::win
