// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The 2D canvas on Direct2D: the pixels are a bitmap on the GPU (premultiplied BGRA). The canvas keeps one drawing
// open (BeginDraw) for all its operations, and ends it only when the pixels are read, written or shown. A plain drawing
// (source-over, no shadow) goes to the bitmap at once; another composite operation, or a shadow, draws the shape into
// a second bitmap first, then puts that on the canvas with the operation.

#include "platform/windows/win.hpp"

#include <d2d1_1helper.h>
#include <d2d1effects.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace webkit::platform::win {

namespace {

using Matrix = D2D1::Matrix3x2F;

D2D1_MATRIX_3X2_F matrixOf(const Matrix2D& m) { return D2D1_MATRIX_3X2_F{m.a, m.b, m.c, m.d, m.e, m.f}; }

D2D1_COLOR_F colorOf(CanvasColor c) { return D2D1_COLOR_F{c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f}; }

const D2D1_BITMAP_PROPERTIES1 kTarget{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
const D2D1_BITMAP_PROPERTIES1 kPlain{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_NONE, nullptr};

/// The path of the canvas as a geometry.
ComPtr<ID2D1PathGeometry> geometryOf(const CanvasPath& p, bool evenOdd)
{
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(graphics().factory->CreatePathGeometry(path.GetAddressOf())) || FAILED(path->Open(sink.GetAddressOf())))
        return nullptr;
    sink->SetFillMode(evenOdd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
    const float* pt = p.points.data();
    const std::size_t n = p.points.size();
    std::size_t k = 0;
    bool open = false;
    float x = 0, y = 0, startX = 0, startY = 0;
    auto begin = [&] {
        if (!open) {
            sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
            open = true;
            startX = x, startY = y;
        }
    };
    for (std::uint8_t verb : p.verbs) {
        const std::size_t need = verb == CanvasPath::Close ? 0 : verb == CanvasPath::Quad ? 4 : verb == CanvasPath::Cubic ? 6 : 2;
        if (k + need > n)
            break;
        switch (verb) {
        case CanvasPath::Move:
            if (open)
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            open = false;
            x = pt[k], y = pt[k + 1];
            begin();
            break;
        case CanvasPath::Line:
            begin();
            sink->AddLine(D2D1::Point2F(pt[k], pt[k + 1]));
            x = pt[k], y = pt[k + 1];
            break;
        case CanvasPath::Quad:
            begin();
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(pt[k], pt[k + 1]), D2D1::Point2F(pt[k + 2], pt[k + 3])));
            x = pt[k + 2], y = pt[k + 3];
            break;
        case CanvasPath::Cubic:
            begin();
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(pt[k], pt[k + 1]), D2D1::Point2F(pt[k + 2], pt[k + 3]),
                                                D2D1::Point2F(pt[k + 4], pt[k + 5])));
            x = pt[k + 4], y = pt[k + 5];
            break;
        case CanvasPath::Close:
            if (open) {
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
                x = startX, y = startY;
            }
            break;
        }
        k += need;
    }
    if (open)
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close()))
        return nullptr;
    return path;
}

/// The Direct2D composite mode of a Porter-Duff operation; false for the blend modes (multiply ... luminosity).
bool compositeMode(std::uint8_t op, D2D1_COMPOSITE_MODE& mode)
{
    static const D2D1_COMPOSITE_MODE kModes[] = {
        D2D1_COMPOSITE_MODE_SOURCE_OVER,      D2D1_COMPOSITE_MODE_SOURCE_IN,      D2D1_COMPOSITE_MODE_SOURCE_OUT,
        D2D1_COMPOSITE_MODE_SOURCE_ATOP,      D2D1_COMPOSITE_MODE_DESTINATION_OVER, D2D1_COMPOSITE_MODE_DESTINATION_IN,
        D2D1_COMPOSITE_MODE_DESTINATION_OUT,  D2D1_COMPOSITE_MODE_DESTINATION_ATOP, D2D1_COMPOSITE_MODE_PLUS,
        D2D1_COMPOSITE_MODE_SOURCE_COPY,      D2D1_COMPOSITE_MODE_XOR};
    if (op >= std::size(kModes))
        return false;
    mode = kModes[op];
    return true;
}

D2D1_BLEND_MODE blendMode(std::uint8_t op)
{
    // From "multiply" (11) on, in the order of kCanvasComposites.
    static const D2D1_BLEND_MODE kModes[] = {
        D2D1_BLEND_MODE_MULTIPLY,    D2D1_BLEND_MODE_SCREEN,     D2D1_BLEND_MODE_OVERLAY,    D2D1_BLEND_MODE_DARKEN,
        D2D1_BLEND_MODE_LIGHTEN,     D2D1_BLEND_MODE_COLOR_DODGE, D2D1_BLEND_MODE_COLOR_BURN, D2D1_BLEND_MODE_HARD_LIGHT,
        D2D1_BLEND_MODE_SOFT_LIGHT,  D2D1_BLEND_MODE_DIFFERENCE, D2D1_BLEND_MODE_EXCLUSION,  D2D1_BLEND_MODE_HUE,
        D2D1_BLEND_MODE_SATURATION, D2D1_BLEND_MODE_COLOR,      D2D1_BLEND_MODE_LUMINOSITY};
    const std::size_t i = op >= 11 ? std::size_t(op - 11) : 0;
    return i < std::size(kModes) ? kModes[i] : D2D1_BLEND_MODE_MULTIPLY;
}

class WinCanvas final : public Canvas
{
public:
    WinCanvas(int w, int h)
    {
        width = w;
        height = h;
        make();
    }
    ~WinCanvas() override { end(); }

    bool ok() const { return target_ != nullptr; }

    void fill(const CanvasPath& path, bool evenOdd, const CanvasPaint& paint, const CanvasState& state) override
    {
        ComPtr<ID2D1PathGeometry> g = geometryOf(path, evenOdd);
        if (!g)
            return;
        draw(state, [&](ID2D1DeviceContext* dc) { fillGeometry(dc, g.Get(), paint, state.alpha); });
    }

    void stroke(const CanvasPath& path, const CanvasStroke& stroke, const CanvasPaint& paint, const CanvasState& state) override
    {
        ComPtr<ID2D1PathGeometry> g = geometryOf(path, false);
        if (!g || stroke.width <= 0)
            return;
        draw(state, [&](ID2D1DeviceContext* dc) { strokeGeometry(dc, g.Get(), stroke, paint, state.alpha); });
    }

    void clear(float x, float y, float w, float h, const Matrix2D& transform) override
    {
        if (!begin())
            return;
        context_->SetTransform(matrixOf(transform));
        context_->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
        brush_->SetColor(D2D1::ColorF(0, 0, 0, 0));
        brush_->SetOpacity(1);
        context_->FillRectangle(D2D1::RectF(x, y, x + w, y + h), brush_.Get());
        context_->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        context_->SetTransform(Matrix::Identity());
        dirty_ = true;
    }

    void clip(const CanvasPath& path, bool evenOdd, const Matrix2D& transform) override
    {
        if (!target_)
            return;
        const D2D1_MATRIX_3X2_F m = matrixOf(transform);
        ComPtr<ID2D1Geometry> g;
        if (m._11 * m._22 - m._12 * m._21 == 0) {
            // (No area: nothing shows.)
            ComPtr<ID2D1RectangleGeometry> none;
            graphics().factory->CreateRectangleGeometry(D2D1::RectF(0, 0, 0, 0), none.GetAddressOf());
            g = none;
        } else if (ComPtr<ID2D1PathGeometry> p = geometryOf(path, evenOdd)) {
            ComPtr<ID2D1TransformedGeometry> moved;
            graphics().factory->CreateTransformedGeometry(p.Get(), m, moved.GetAddressOf());
            g = moved;
        }
        if (!g)
            return;
        levels_.back().push_back(g);
        if (open_)
            context_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g.Get()), nullptr);
    }

    void save() override { levels_.emplace_back(); }

    void restore() override
    {
        if (levels_.size() <= 1)
            return;
        if (open_)
            for (std::size_t i = 0; i < levels_.back().size(); ++i)
                context_->PopLayer();
        levels_.pop_back();
    }

    void text(std::string_view utf8, Font& font, float x, float y, const CanvasStroke* stroke, const CanvasPaint& paint,
              const CanvasState& state) override
    {
        auto* win = dynamic_cast<WinFont*>(&font);
        std::shared_ptr<const Line> line = win ? win->line(utf8, 0) : nullptr;
        if (!line)
            return;
        if (!stroke && paint.kind == CanvasPaint::Kind::Color) {
            // DirectWrite draws it: color glyphs (emoji) as well.
            draw(state, [&](ID2D1DeviceContext* dc) {
                ComPtr<ID2D1SolidColorBrush> b;
                dc->CreateSolidColorBrush(colorOf(paint.color), D2D1::BrushProperties(state.alpha), b.GetAddressOf());
                if (!b)
                    return;
                for (const GlyphRun& run : line->runs) {
                    if (run.layerCount == 0) {
                        drawRun(dc, run, x, y, b.Get());
                        continue;
                    }
                    for (std::uint32_t i = run.layerBegin; i < run.layerBegin + run.layerCount; ++i) {
                        const GlyphRun::Layer& layer = line->layers[i];
                        D2D1_COLOR_F c = layer.textColor ? colorOf(paint.color) : layer.color;
                        if (!layer.textColor)
                            c.a *= paint.color.a / 255.f;
                        b->SetColor(c);
                        drawRun(dc, line->colorRuns[layer.run], x, y, b.Get());
                    }
                    b->SetColor(colorOf(paint.color));
                }
            });
            return;
        }
        // The outlines of the glyphs, as a geometry to stroke or to fill with a gradient or a pattern.
        ComPtr<ID2D1PathGeometry> outlines;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(graphics().factory->CreatePathGeometry(outlines.GetAddressOf())) || FAILED(outlines->Open(sink.GetAddressOf())))
            return;
        std::vector<ComPtr<ID2D1PathGeometry>> parts;
        for (const GlyphRun& run : line->runs) {
            ComPtr<ID2D1PathGeometry> part;
            ComPtr<ID2D1GeometrySink> partSink;
            if (FAILED(graphics().factory->CreatePathGeometry(part.GetAddressOf())) || FAILED(part->Open(partSink.GetAddressOf())))
                continue;
            run.face->GetGlyphRunOutline(run.size, run.glyphs.data(), run.advances.empty() ? nullptr : run.advances.data(),
                                         run.offsets.empty() ? nullptr : run.offsets.data(), UINT32(run.glyphs.size()), run.sideways,
                                         run.bidiLevel % 2, partSink.Get());
            partSink->Close();
            // (The outline is about the origin of the run.)
            part->Outline(Matrix::Translation(x + run.x, y + run.y), sink.Get());
        }
        sink->Close();
        draw(state, [&](ID2D1DeviceContext* dc) {
            if (stroke)
                strokeGeometry(dc, outlines.Get(), *stroke, paint, state.alpha);
            else
                fillGeometry(dc, outlines.Get(), paint, state.alpha);
        });
    }

    void image(const Image& image, float sx, float sy, float sw, float sh, float dx, float dy, float dw, float dh, const CanvasState& state) override
    {
        auto* win = dynamic_cast<const WinImage*>(&image);
        if (!win || sw <= 0 || sh <= 0 || dw == 0 || dh == 0)
            return;
        ID2D1Bitmap1* bitmap = const_cast<WinImage*>(win)->bitmap();
        if (!bitmap)
            return;
        if (dw < 0)
            dx += dw, dw = -dw;
        if (dh < 0)
            dy += dh, dh = -dh;
        const D2D1_RECT_F source = D2D1::RectF(sx, sy, sx + sw, sy + sh);
        draw(state, [&](ID2D1DeviceContext* dc) {
            dc->DrawBitmap(bitmap, D2D1::RectF(dx, dy, dx + dw, dy + dh), std::clamp(state.alpha, 0.f, 1.f),
                           state.smoothing ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &source, nullptr);
        });
    }

    void read(int x, int y, int w, int h, std::uint8_t* rgba) override
    {
        std::fill(rgba, rgba + std::size_t(w) * std::size_t(h) * 4, std::uint8_t(0));
        if (!end())
            return;
        // The part inside the canvas.
        const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = std::min(x + w, width), y1 = std::min(y + h, height);
        if (x0 >= x1 || y0 >= y1)
            return;
        const int pw = x1 - x0, ph = y1 - y0;
        std::vector<std::uint8_t> bgra(std::size_t(pw) * std::size_t(ph) * 4);
        if (!readPixels(context_.Get(), target_.Get(), UINT32(x0), UINT32(y0), UINT32(pw), UINT32(ph), bgra.data()))
            return;
        for (int row = 0; row < ph; ++row)
            for (int col = 0; col < pw; ++col) {
                const std::uint8_t* p = &bgra[(std::size_t(row) * std::size_t(pw) + std::size_t(col)) * 4];
                std::uint8_t* q = rgba + (std::size_t(row + y0 - y) * std::size_t(w) + std::size_t(col + x0 - x)) * 4;
                const unsigned a = p[3];
                q[3] = std::uint8_t(a);
                for (int k = 0; k < 3; ++k) {
                    const unsigned c = p[2 - k];
                    q[k] = a == 255 ? std::uint8_t(c) : a == 0 ? 0 : std::uint8_t(std::min(255u, (c * 255u + a / 2) / a));
                }
            }
    }

    void write(int x, int y, int w, int h, const std::uint8_t* rgba) override
    {
        if (!end())
            return;
        const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = std::min(x + w, width), y1 = std::min(y + h, height);
        if (x0 >= x1 || y0 >= y1)
            return;
        const int pw = x1 - x0, ph = y1 - y0;
        std::vector<std::uint8_t> bgra(std::size_t(pw) * std::size_t(ph) * 4);
        for (int row = 0; row < ph; ++row)
            for (int col = 0; col < pw; ++col) {
                const std::uint8_t* q = rgba + (std::size_t(row + y0 - y) * std::size_t(w) + std::size_t(col + x0 - x)) * 4;
                std::uint8_t* p = &bgra[(std::size_t(row) * std::size_t(pw) + std::size_t(col)) * 4];
                const unsigned a = q[3];
                p[3] = std::uint8_t(a);
                for (int k = 0; k < 3; ++k)
                    p[2 - k] = std::uint8_t((q[k] * a + 127) / 255);
            }
        const D2D1_RECT_U area{UINT32(x0), UINT32(y0), UINT32(x1), UINT32(y1)};
        target_->CopyFromMemory(&area, bgra.data(), UINT32(pw) * 4);
        dirty_ = true;
    }

    std::shared_ptr<Image> snapshot() override
    {
        if (snapshot_ && !dirty_ && generation_ == graphics().generation)
            return snapshot_;
        if (!end())
            return nullptr;
        // A copy of the pixels: the canvas may change them (write) while the image is still drawn.
        ComPtr<ID2D1Bitmap1> copy;
        if (FAILED(context_->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), nullptr, 0, kPlain, copy.GetAddressOf())) ||
            FAILED(copy->CopyFromBitmap(nullptr, target_.Get(), nullptr)))
            return nullptr;
        snapshot_ = std::make_shared<WinImage>(width, height, copy);
        dirty_ = false;
        return snapshot_;
    }

private:
    void make()
    {
        Graphics& g = graphics();
        generation_ = g.generation;
        target_.Reset();
        context_ = g.createContext();
        if (!context_)
            return;
        if (FAILED(context_->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), nullptr, 0, kTarget, target_.GetAddressOf())))
            return;
        context_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), brush_.GetAddressOf());
        context_->SetTarget(target_.Get());
        context_->BeginDraw();
        context_->Clear(D2D1::ColorF(0, 0, 0, 0));
        context_->EndDraw();
        context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        levels_.assign(1, {});
    }

    /// The drawing is open, with the clips of all saves pushed. False when the canvas has no pixels.
    bool begin()
    {
        if (generation_ != graphics().generation) {
            // (The GPU was lost, and with it the pixels: the canvas starts again, transparent.)
            open_ = false;
            make();
            dirty_ = true;
        }
        if (!target_)
            return false;
        if (open_)
            return true;
        context_->BeginDraw();
        open_ = true;
        for (const auto& level : levels_)
            for (const auto& g : level)
                context_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g.Get()), nullptr);
        return true;
    }

    /// Ends the drawing (the pixels are then in the bitmap). False when the canvas has no pixels.
    bool end()
    {
        if (!target_)
            return false;
        if (!open_)
            return generation_ == graphics().generation;
        for (const auto& level : levels_)
            for (std::size_t i = 0; i < level.size(); ++i)
                context_->PopLayer();
        open_ = false;
        const HRESULT hr = context_->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            graphics().recover();
            return false;
        }
        return SUCCEEDED(hr);
    }

    static void drawRun(ID2D1DeviceContext* dc, const GlyphRun& run, float x, float y, ID2D1Brush* brush)
    {
        const DWRITE_GLYPH_RUN glyphs{run.face.Get(),
                                      run.size,
                                      UINT32(run.glyphs.size()),
                                      run.glyphs.data(),
                                      run.advances.empty() ? nullptr : run.advances.data(),
                                      run.offsets.empty() ? nullptr : run.offsets.data(),
                                      run.sideways,
                                      run.bidiLevel};
        dc->DrawGlyphRun(D2D1::Point2F(x + run.x, y + run.y), &glyphs, brush, DWRITE_MEASURING_MODE_NATURAL);
    }

    /// The paint as a brush of `dc` (with the global alpha). Null when it paints nothing.
    ComPtr<ID2D1Brush> brushOf(ID2D1DeviceContext* dc, const CanvasPaint& paint, float alpha)
    {
        const D2D1_BRUSH_PROPERTIES properties = D2D1::BrushProperties(std::clamp(alpha, 0.f, 1.f));
        ComPtr<ID2D1Brush> out;
        if (paint.kind == CanvasPaint::Kind::Color) {
            ComPtr<ID2D1SolidColorBrush> b;
            dc->CreateSolidColorBrush(colorOf(paint.color), properties, b.GetAddressOf());
            out = b;
            return out;
        }
        if (paint.kind == CanvasPaint::Kind::Pattern) {
            auto* image = dynamic_cast<WinImage*>(paint.image.get());
            ID2D1Bitmap1* bitmap = image ? image->bitmap() : nullptr;
            if (!bitmap)
                return nullptr;
            ComPtr<ID2D1BitmapBrush1> b;
            const D2D1_BITMAP_BRUSH_PROPERTIES1 tiles{paint.repeatX ? D2D1_EXTEND_MODE_WRAP : D2D1_EXTEND_MODE_CLAMP,
                                                      paint.repeatY ? D2D1_EXTEND_MODE_WRAP : D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR};
            dc->CreateBitmapBrush(bitmap, tiles, properties, b.GetAddressOf());
            out = b;
            return out;
        }
        const std::size_t n = std::min(paint.offsets.size(), paint.colors.size());
        if (n == 0)
            return nullptr;
        // (A radial gradient from a circle of a radius: its stops move out to that circle.)
        const bool radial = paint.kind == CanvasPaint::Kind::Radial;
        const float r1 = std::max(paint.r1, 1e-6f), start = radial ? std::clamp(paint.r0 / r1, 0.f, 1.f) : 0;
        std::vector<D2D1_GRADIENT_STOP> stops(n);
        for (std::size_t i = 0; i < n; ++i)
            stops[i] = D2D1_GRADIENT_STOP{start + std::clamp(paint.offsets[i], 0.f, 1.f) * (1 - start), colorOf(paint.colors[i])};
        ComPtr<ID2D1GradientStopCollection1> collection;
        if (FAILED(dc->CreateGradientStopCollection(stops.data(), UINT32(n), D2D1_COLOR_SPACE_SRGB, D2D1_COLOR_SPACE_SRGB,
                                                    D2D1_BUFFER_PRECISION_8BPC_UNORM, D2D1_EXTEND_MODE_CLAMP,
                                                    D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, collection.GetAddressOf())))
            return nullptr;
        if (!radial) {
            if (paint.x0 == paint.x1 && paint.y0 == paint.y1)
                return nullptr;  // no line to follow: nothing is painted
            ComPtr<ID2D1LinearGradientBrush> b;
            dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(paint.x0, paint.y0), D2D1::Point2F(paint.x1, paint.y1)),
                                          properties, collection.Get(), b.GetAddressOf());
            out = b;
            return out;
        }
        ComPtr<ID2D1RadialGradientBrush> b;
        dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(paint.x1, paint.y1),
                                                                          D2D1::Point2F(paint.x0 - paint.x1, paint.y0 - paint.y1), r1, r1),
                                      properties, collection.Get(), b.GetAddressOf());
        out = b;
        return out;
    }

    void fillGeometry(ID2D1DeviceContext* dc, ID2D1Geometry* g, const CanvasPaint& paint, float alpha)
    {
        ComPtr<ID2D1Brush> b = brushOf(dc, paint, alpha);
        if (!b)
            return;
        const bool limited = paint.kind == CanvasPaint::Kind::Pattern && paint.image && (!paint.repeatX || !paint.repeatY);
        if (limited) {
            // A pattern that does not repeat in a direction: nothing beyond the image in that direction.
            const float big = 1e7f, w = float(paint.image->width), h = float(paint.image->height);
            dc->PushAxisAlignedClip(D2D1::RectF(paint.repeatX ? -big : 0, paint.repeatY ? -big : 0, paint.repeatX ? big : w, paint.repeatY ? big : h),
                                    D2D1_ANTIALIAS_MODE_ALIASED);
        }
        dc->FillGeometry(g, b.Get());
        if (limited)
            dc->PopAxisAlignedClip();
    }

    void strokeGeometry(ID2D1DeviceContext* dc, ID2D1Geometry* g, const CanvasStroke& stroke, const CanvasPaint& paint, float alpha)
    {
        ComPtr<ID2D1Brush> b = brushOf(dc, paint, alpha);
        if (!b)
            return;
        static const D2D1_CAP_STYLE caps[] = {D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_SQUARE};
        static const D2D1_LINE_JOIN joins[] = {D2D1_LINE_JOIN_MITER_OR_BEVEL, D2D1_LINE_JOIN_ROUND, D2D1_LINE_JOIN_BEVEL};
        const D2D1_CAP_STYLE cap = caps[std::min<int>(stroke.cap, 2)];
        std::vector<float> dashes;
        for (float d : stroke.dash)
            dashes.push_back(d / stroke.width);
        const D2D1_STROKE_STYLE_PROPERTIES properties{cap, cap, cap, joins[std::min<int>(stroke.join, 2)], stroke.miterLimit,
                                                      dashes.empty() ? D2D1_DASH_STYLE_SOLID : D2D1_DASH_STYLE_CUSTOM, stroke.dashOffset / stroke.width};
        ComPtr<ID2D1StrokeStyle> style;
        graphics().factory->CreateStrokeStyle(properties, dashes.empty() ? nullptr : dashes.data(), UINT32(dashes.size()), style.GetAddressOf());
        dc->DrawGeometry(g, b.Get(), stroke.width, style.Get());
    }

    /// One drawing: `body` draws with a device context in the units of the state's transform.
    template <class F>
    void draw(const CanvasState& s, F&& body)
    {
        if (!begin())
            return;
        dirty_ = true;
        const bool shadowed = s.shadowColor.a && (s.shadowBlur > 0 || s.shadowX != 0 || s.shadowY != 0);
        const D2D1_INTERPOLATION_MODE smooth = s.smoothing ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
        if (s.composite == 0 && !shadowed) {
            context_->SetTransform(matrixOf(s.transform));
            body(context_.Get());
            context_->SetTransform(Matrix::Identity());
            return;
        }
        // The shape alone, in a picture of the canvas's size.
        if (!layer_ || layerGeneration_ != graphics().generation) {
            layer_.Reset();
            layerContext_ = graphics().createContext();
            layerGeneration_ = graphics().generation;
            if (!layerContext_ ||
                FAILED(layerContext_->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), nullptr, 0, kTarget, layer_.GetAddressOf())))
                return;
            layerContext_->SetTarget(layer_.Get());
            layerContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        layerContext_->BeginDraw();
        layerContext_->Clear(D2D1::ColorF(0, 0, 0, 0));
        layerContext_->SetTransform(matrixOf(s.transform));
        body(layerContext_.Get());
        layerContext_->SetTransform(Matrix::Identity());
        if (FAILED(layerContext_->EndDraw()))
            return;
        D2D1_COMPOSITE_MODE mode = D2D1_COMPOSITE_MODE_SOURCE_OVER;
        const bool porterDuff = compositeMode(s.composite, mode);
        auto put = [&](ID2D1Image* image, D2D1_POINT_2F offset) {
            if (porterDuff) {
                context_->DrawImage(image, &offset, nullptr, smooth, mode);
                return;
            }
            // A blend mode: the picture blends with a copy of the canvas, and the result takes the place of the canvas.
            end();
            ComPtr<ID2D1Bitmap1> below;
            if (FAILED(context_->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), nullptr, 0, kPlain, below.GetAddressOf())) ||
                FAILED(below->CopyFromBitmap(nullptr, target_.Get(), nullptr))) {
                begin();
                return;
            }
            begin();
            ComPtr<ID2D1Effect> move, blend;
            if (FAILED(context_->CreateEffect(CLSID_D2D12DAffineTransform, move.GetAddressOf())) ||
                FAILED(context_->CreateEffect(CLSID_D2D1Blend, blend.GetAddressOf())))
                return;
            move->SetInput(0, image);
            move->SetValue(D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, Matrix::Translation(offset.x, offset.y));
            blend->SetInputEffect(1, move.Get());
            blend->SetInput(0, below.Get());
            blend->SetValue(D2D1_BLEND_PROP_MODE, blendMode(s.composite));
            context_->DrawImage(blend.Get(), nullptr, nullptr, smooth, D2D1_COMPOSITE_MODE_SOURCE_COPY);
        };
        if (shadowed) {
            ComPtr<ID2D1Effect> shadow;
            if (SUCCEEDED(context_->CreateEffect(CLSID_D2D1Shadow, shadow.GetAddressOf()))) {
                shadow->SetInput(0, layer_.Get());
                shadow->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, s.shadowBlur / 2);
                const D2D1_COLOR_F c = colorOf(s.shadowColor);
                shadow->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(c.r, c.g, c.b, c.a));
                ComPtr<ID2D1Image> out;
                shadow->GetOutput(out.GetAddressOf());
                put(out.Get(), D2D1::Point2F(s.shadowX, s.shadowY));
            }
            // (The shape over its shadow: source-over for the shape when the operation is not one that replaces.)
            if (porterDuff && mode != D2D1_COMPOSITE_MODE_SOURCE_OVER) {
                context_->DrawImage(layer_.Get(), nullptr, nullptr, smooth, mode);
                return;
            }
        }
        put(layer_.Get(), D2D1::Point2F(0, 0));
    }

    ComPtr<ID2D1DeviceContext> context_;
    ComPtr<ID2D1Bitmap1> target_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1DeviceContext> layerContext_;
    ComPtr<ID2D1Bitmap1> layer_;
    std::uint64_t generation_ = 0, layerGeneration_ = 0;
    std::vector<std::vector<ComPtr<ID2D1Geometry>>> levels_;  ///< the clips of each save, the first one without a save
    std::shared_ptr<Image> snapshot_;
    bool open_ = false;
    bool dirty_ = true;
};

}  // namespace

std::unique_ptr<Canvas> createCanvas(int width, int height)
{
    // Up to 16 million pixels (64 MB), and the largest bitmap of the device: a larger canvas gets no pixels.
    if (width <= 0 || height <= 0 || std::int64_t(width) * height > (std::int64_t(1) << 24))
        return nullptr;
    ComPtr<ID2D1DeviceContext> probe = graphics().createContext();
    if (!probe || UINT32(std::max(width, height)) > probe->GetMaximumBitmapSize())
        return nullptr;
    auto canvas = std::make_unique<WinCanvas>(width, height);
    if (!canvas->ok())
        return nullptr;
    return canvas;
}

}  // namespace webkit::platform::win
