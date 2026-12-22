// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebView::exportPDF for Windows. Direct2D records the drawing of each page (draw_windows.cpp, as for the view) in a
// command list, and plays it into PdfSink, which writes the PDF operators. Text and shapes stay vectors. The glyphs
// are Type 3 fonts, made from their outlines: this works for each kind of font (also variable and web fonts), and the
// file has only the glyphs that the page uses.

#include "platform/windows/win.hpp"
#include "webkit/webkit.hpp"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>

namespace webkit::platform::win {

namespace {

using Matrix = D2D1::Matrix3x2F;

/// The device pixels of a CSS px in the recording: the resolution of images, blurs and filters.
constexpr float kPixelsPerPx = 2;

std::string number(double v)
{
    char text[40];
    int n = std::snprintf(text, sizeof text, "%.4f", std::isfinite(v) ? v : 0.0);
    while (n > 0 && text[n - 1] == '0')
        --n;
    if (n > 0 && text[n - 1] == '.')
        --n;
    text[n] = 0;
    return std::strcmp(text, "-0") == 0 ? "0" : text;
}

std::string numbers(std::initializer_list<double> list)
{
    std::string out;
    for (double v : list)
        out += number(v) + ' ';
    return out;
}

Matrix matrix(const D2D1_MATRIX_3X2_F& m) { return Matrix(m._11, m._12, m._21, m._22, m._31, m._32); }
std::string matrixText(const D2D1_MATRIX_3X2_F& m) { return numbers({m._11, m._12, m._21, m._22, m._31, m._32}); }

/// A rectangle of an image (its first row is at the top): from the unit square of PDF, where y goes up.
Matrix imagePlace(const D2D1_RECT_F& r) { return Matrix(r.right - r.left, 0, 0, r.top - r.bottom, r.left, r.bottom); }

// ------------------------------------------------------------------------------------------------- file ---

/// The objects of the file.
class PdfFile
{
public:
    int reserve()
    {
        objects_.emplace_back();
        return int(objects_.size());
    }
    void set(int id, std::string body) { objects_[std::size_t(id) - 1] = std::move(body); }
    int add(std::string body)
    {
        const int id = reserve();
        set(id, std::move(body));
        return id;
    }
    static std::string deflated(const std::string& data)
    {
        uLongf size = compressBound(uLong(data.size()));
        std::string out(size, '\0');
        if (compress2(reinterpret_cast<Bytef*>(out.data()), &size, reinterpret_cast<const Bytef*>(data.data()), uLong(data.size()), 6) != Z_OK)
            return {};
        out.resize(size);
        return out;
    }
    /// A stream with its data as it is; "dict" names the filter.
    int addRaw(const std::string& dict, const std::string& data)
    {
        return add("<<" + dict + "/Length " + std::to_string(data.size()) + ">>\nstream\n" + data + "\nendstream");
    }
    int addStream(const std::string& dict, const std::string& data) { return addRaw(dict + "/Filter/FlateDecode", deflated(data)); }

    std::string finish(int root) const
    {
        std::string out = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
        std::vector<std::size_t> at;
        for (std::size_t i = 0; i < objects_.size(); ++i) {
            at.push_back(out.size());
            out += std::to_string(i + 1) + " 0 obj\n" + objects_[i] + "\nendobj\n";
        }
        const std::size_t table = out.size();
        const std::string count = std::to_string(objects_.size() + 1);
        out += "xref\n0 " + count + "\n0000000000 65535 f \n";
        for (std::size_t offset : at) {
            char line[32];
            std::snprintf(line, sizeof line, "%010zu 00000 n \n", offset);
            out += line;
        }
        out += "trailer\n<</Size " + count + "/Root " + std::to_string(root) + " 0 R>>\nstartxref\n" + std::to_string(table) + "\n%%EOF\n";
        return out;
    }

private:
    std::vector<std::string> objects_;
};

std::string ref(int id) { return std::to_string(id) + " 0 R"; }

// ------------------------------------------------------------------------------------------------ paths ---

/// Writes a geometry as PDF path operators.
class PathSink final : public IDWriteGeometrySink
{
public:
    explicit PathSink(bool flip = false) : y_(flip ? -1.f : 1.f) {}
    std::string ops;
    bool evenOdd = false;
    D2D1_RECT_F bounds{1e9f, 1e9f, -1e9f, -1e9f};

    std::string clip() const { return ops.empty() ? "0 0 0 0 re W n\n" : ops + (evenOdd ? "W* n\n" : "W n\n"); }
    std::string fill() const { return ops.empty() ? "" : ops + (evenOdd ? "f*\n" : "f\n"); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE mode) override { evenOdd = mode == D2D1_FILL_MODE_ALTERNATE; }
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F p, D2D1_FIGURE_BEGIN) override
    {
        point(p);
        ops += "m\n";
    }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* p, UINT32 n) override
    {
        for (UINT32 i = 0; i < n; ++i) {
            point(p[i]);
            ops += "l\n";
        }
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* b, UINT32 n) override
    {
        for (UINT32 i = 0; i < n; ++i) {
            point(b[i].point1);
            point(b[i].point2);
            point(b[i].point3);
            ops += "c\n";
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END) override { ops += "h\n"; }
    HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }

private:
    void point(D2D1_POINT_2F p)
    {
        p.y *= y_;
        bounds.left = std::min(bounds.left, p.x), bounds.top = std::min(bounds.top, p.y);
        bounds.right = std::max(bounds.right, p.x), bounds.bottom = std::max(bounds.bottom, p.y);
        ops += numbers({p.x, p.y});
    }
    float y_;
};

// ------------------------------------------------------------------------------------------------ fonts ---

/// The glyphs of a font face that the pages use: a Type 3 font for each 256 of them.
struct Face
{
    ComPtr<IDWriteFontFace> face;
    float unitsPerEm = 1000;
    std::vector<int> fonts;                      ///< the objects of the fonts, one for each 256 glyphs
    std::vector<UINT16> glyphs;                  ///< in the order of their codes
    std::unordered_map<UINT16, std::size_t> codes;
    std::vector<float> widths;                   ///< in 1/1000 em
};

// ------------------------------------------------------------------------------------------------- sink ---

class PdfSink final : public ID2D1CommandSink
{
public:
    explicit PdfSink(PdfFile& file) : file_(file), resources_(file.reserve()), context_(graphics().createContext()) {}

    /// A page of the recording, as a form of the size w x h.
    int page(ID2D1CommandList* list, float w, float h)
    {
        box_ = "[0 0 " + number(w) + ' ' + number(h) + "]";
        ops_.clear();
        layers_.clear();
        transform_ = Matrix::Identity();
        if (FAILED(list->Stream(this)))
            return 0;
        return form(ops_, "");
    }

    int resources() const { return resources_; }

    /// Writes the fonts and the list of the resources.
    void finish()
    {
        for (const auto& face : faces_)
            writeFonts(*face);
        std::string fonts;
        for (const auto& face : faces_)
            for (int id : face->fonts)
                fonts += "/F" + std::to_string(id) + ' ' + ref(id);
        auto names = [](char letter, const std::set<int>& ids) {
            std::string out;
            for (int id : ids)
                out += std::string("/") + letter + std::to_string(id) + ' ' + ref(id);
            return out;
        };
        file_.set(resources_, "<</Font<<" + fonts + ">>/XObject<<" + names('X', objects_) + ">>/ExtGState<<" + names('G', states_) + ">>/Shading<<" +
                                  names('S', shadings_) + ">>/Pattern<<" + names('P', patterns_) + ">>>>");
    }

    // --- ID2D1CommandSink

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id != __uuidof(IUnknown) && id != __uuidof(ID2D1CommandSink)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<ID2D1CommandSink*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // (it lives as long as the export)
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE BeginDraw() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndDraw() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetAntialiasMode(D2D1_ANTIALIAS_MODE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTags(D2D1_TAG, D2D1_TAG) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTextRenderingParams(IDWriteRenderingParams*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetUnitMode(D2D1_UNIT_MODE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTransform(const D2D1_MATRIX_3X2_F* m) override
    {
        transform_ = matrix(*m);
        return S_OK;
    }
    // (The renderer does not make these.)
    HRESULT STDMETHODCALLTYPE Clear(const D2D1_COLOR_F*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawImage(ID2D1Image*, const D2D1_POINT_2F*, const D2D1_RECT_F*, D2D1_INTERPOLATION_MODE, D2D1_COMPOSITE_MODE) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGdiMetafile(ID2D1GdiMetafile*, const D2D1_POINT_2F*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FillMesh(ID2D1Mesh*, ID2D1Brush*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(D2D1_POINT_2F at, const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*, ID2D1Brush* brush,
                                           DWRITE_MEASURING_MODE) override
    {
        ComPtr<ID2D1SolidColorBrush> solid;
        if (!run->glyphCount || run->fontEmSize <= 0 || FAILED(brush->QueryInterface(IID_PPV_ARGS(solid.GetAddressOf()))))
            return S_OK;
        Face& face = faceOf(run->fontFace);
        const float size = run->fontEmSize;
        const bool rightToLeft = (run->bidiLevel & 1) != 0;
        std::string text = "BT\n";
        int font = 0;
        float x = at.x;     // the origin of the glyph
        bool open = false;  // a TJ array is open: its next glyph is at "pen"
        float pen = 0;
        auto close = [&] {
            if (open)
                text += "] TJ\n";
            open = false;
        };
        for (UINT32 i = 0; i < run->glyphCount; ++i) {
            const std::size_t code = codeOf(face, run->glyphIndices[i], run->isSideways != FALSE);
            const float width = face.widths[code] * size / 1000, advance = run->glyphAdvances ? run->glyphAdvances[i] : width;
            const DWRITE_GLYPH_OFFSET offset = run->glyphOffsets ? run->glyphOffsets[i] : DWRITE_GLYPH_OFFSET{};
            if (rightToLeft)
                x -= advance;
            const float gx = x + (rightToLeft ? -offset.advanceOffset : offset.advanceOffset), gy = at.y - offset.ascenderOffset;
            const int id = face.fonts[code / 256];
            if (id != font) {
                close();
                text += "/F" + std::to_string(id) + ' ' + number(size) + " Tf\n";
                font = id;
            }
            if (rightToLeft || gy != at.y)
                close();
            if (!open) {
                text += matrixText(Matrix(1, 0, 0, -1, gx, gy) * transform_) + "Tm\n[";
                open = true;
            } else if (std::abs(gx - pen) > size / 2000) {
                text += number((pen - gx) * 1000 / size);
            }
            char hex[8];
            std::snprintf(hex, sizeof hex, "<%02X>", unsigned(code % 256));
            text += hex;
            pen = gx + width;
            if (gy != at.y)
                close();
            if (!rightToLeft)
                x += advance;
        }
        close();
        withColor(solid.Get(), text + "ET\n");
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawLine(D2D1_POINT_2F a, D2D1_POINT_2F b, ID2D1Brush* brush, FLOAT width, ID2D1StrokeStyle* style) override
    {
        ComPtr<ID2D1PathGeometry> line;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(graphics().factory->CreatePathGeometry(line.GetAddressOf())) || FAILED(line->Open(sink.GetAddressOf())))
            return S_OK;
        sink->BeginFigure(a, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(b);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        return DrawGeometry(line.Get(), brush, width, style);
    }
    HRESULT STDMETHODCALLTYPE DrawGeometry(ID2D1Geometry* g, ID2D1Brush* brush, FLOAT width, ID2D1StrokeStyle* style) override
    {
        PathSink path;
        const Matrix m = transform_;
        g->Widen(width, style, &m, 0.05f, &path);
        fill(path, brush);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawRectangle(const D2D1_RECT_F* r, ID2D1Brush* brush, FLOAT width, ID2D1StrokeStyle* style) override
    {
        ComPtr<ID2D1RectangleGeometry> g;
        graphics().factory->CreateRectangleGeometry(*r, g.GetAddressOf());
        return g ? DrawGeometry(g.Get(), brush, width, style) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE FillGeometry(ID2D1Geometry* g, ID2D1Brush* brush, ID2D1Brush*) override
    {
        fill(pathOf(g, transform_), brush);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FillRectangle(const D2D1_RECT_F* r, ID2D1Brush* brush) override
    {
        fill(pathOf(*r), brush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawBitmap(ID2D1Bitmap* bitmap, const D2D1_RECT_F* to, FLOAT opacity, D2D1_INTERPOLATION_MODE, const D2D1_RECT_F* from,
                                         const D2D1_MATRIX_4X4_F*) override
    {
        const D2D1_SIZE_F size = bitmap->GetSize();
        const D2D1_RECT_F place = to ? *to : D2D1::RectF(0, 0, size.width, size.height);
        const int image = imageOf(bitmap, false);
        if (!image)
            return S_OK;
        std::string ops = "q\n" + alpha(opacity);
        D2D1_RECT_F all = place;
        if (from && from->right > from->left && from->bottom > from->top) {
            ops += pathOf(place).clip();
            const float sx = (place.right - place.left) / (from->right - from->left), sy = (place.bottom - place.top) / (from->bottom - from->top);
            all = D2D1::RectF(place.left - from->left * sx, place.top - from->top * sy, place.left + (size.width - from->left) * sx,
                              place.top + (size.height - from->top) * sy);
        }
        ops_ += ops + matrixText(imagePlace(all) * transform_) + "cm /X" + std::to_string(image) + " Do Q\n";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FillOpacityMask(ID2D1Bitmap* bitmap, ID2D1Brush* brush, const D2D1_RECT_F* to, const D2D1_RECT_F*) override
    {
        ComPtr<ID2D1SolidColorBrush> solid;
        const int mask = imageOf(bitmap, true);
        if (!mask || !to || FAILED(brush->QueryInterface(IID_PPV_ARGS(solid.GetAddressOf()))))
            return S_OK;
        // One pixel of the color, with the mask as its alpha.
        const D2D1_COLOR_F c = solid->GetColor();
        const char pixel[] = {char(std::uint8_t(c.r * 255 + 0.5f)), char(std::uint8_t(c.g * 255 + 0.5f)), char(std::uint8_t(c.b * 255 + 0.5f))};
        const int image = file_.addStream("/Type/XObject/Subtype/Image/Width 1/Height 1/ColorSpace/DeviceRGB/BitsPerComponent 8/SMask " + ref(mask),
                                          std::string(pixel, 3));
        objects_.insert(image);
        ops_ += "q\n" + alpha(c.a * solid->GetOpacity()) + matrixText(imagePlace(*to) * transform_) + "cm /X" + std::to_string(image) + " Do Q\n";
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PushAxisAlignedClip(const D2D1_RECT_F* r, D2D1_ANTIALIAS_MODE) override
    {
        ops_ += "q\n" + pathOf(*r).clip();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PopAxisAlignedClip() override
    {
        ops_ += "Q\n";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PushLayer(const D2D1_LAYER_PARAMETERS1* p, ID2D1Layer*) override
    {
        ops_ += "q\n";
        if (p->contentBounds.left > -1e6f && p->contentBounds.right < 1e6f)
            ops_ += pathOf(p->contentBounds).clip();
        if (p->geometricMask)
            ops_ += pathOf(p->geometricMask, matrix(p->maskTransform) * transform_).clip();
        Layer layer;
        ComPtr<ID2D1ImageBrush> mask;
        if (p->opacityBrush && SUCCEEDED(p->opacityBrush->QueryInterface(IID_PPV_ARGS(mask.GetAddressOf()))))
            layer.state = softMask(mask.Get());
        layer.state += alpha(p->opacity);
        layer.group = !layer.state.empty();
        // (The content of a group goes into its own form.)
        if (layer.group)
            layer.before.swap(ops_);
        layers_.push_back(std::move(layer));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PopLayer() override
    {
        if (layers_.empty())
            return S_OK;
        const Layer layer = std::move(layers_.back());
        layers_.pop_back();
        if (layer.group) {
            const int group = form(ops_, "/Group<</S/Transparency/CS/DeviceRGB/I true>>");
            ops_ = layer.before + layer.state + "/X" + std::to_string(group) + " Do\n";
        }
        ops_ += "Q\n";
        return S_OK;
    }

private:
    struct Layer
    {
        bool group = false;
        std::string before;  ///< the operators before the group
        std::string state;   ///< the opacity and the mask of the group
    };

    int form(const std::string& ops, const std::string& more)
    {
        const int id = file_.addStream("/Type/XObject/Subtype/Form/BBox " + box_ + "/Resources " + ref(resources_) + more, ops);
        objects_.insert(id);
        return id;
    }

    static PathSink pathOf(ID2D1Geometry* g, const D2D1_MATRIX_3X2_F& m)
    {
        PathSink path;
        g->Simplify(D2D1_GEOMETRY_SIMPLIFICATION_OPTION_CUBICS_AND_LINES, &m, 0.05f, &path);
        return path;
    }
    PathSink pathOf(const D2D1_RECT_F& r) const
    {
        PathSink path;
        const D2D1_POINT_2F corners[] = {transform_.TransformPoint({r.left, r.top}), transform_.TransformPoint({r.right, r.top}),
                                         transform_.TransformPoint({r.right, r.bottom}), transform_.TransformPoint({r.left, r.bottom})};
        path.BeginFigure(corners[0], D2D1_FIGURE_BEGIN_FILLED);
        path.AddLines(corners + 1, 3);
        path.EndFigure(D2D1_FIGURE_END_CLOSED);
        return path;
    }

    // --- the colors

    std::string state(const std::string& dict)
    {
        int& id = stateIds_[dict];
        if (!id)
            states_.insert(id = file_.add("<<" + dict + ">>"));
        return "/G" + std::to_string(id) + " gs\n";
    }
    std::string alpha(float a) { return a >= 1 ? std::string() : state("/ca " + number(std::max(a, 0.f)) + "/CA " + number(std::max(a, 0.f))); }

    /// Operators that paint with a color.
    void withColor(ID2D1SolidColorBrush* brush, const std::string& ops)
    {
        const D2D1_COLOR_F c = brush->GetColor();
        const std::string opacity = alpha(c.a * brush->GetOpacity()), color = numbers({c.r, c.g, c.b}) + "rg\n";
        ops_ += opacity.empty() ? color + ops : "q\n" + opacity + color + ops + "Q\n";
    }

    void fill(const PathSink& path, ID2D1Brush* brush)
    {
        if (path.ops.empty())
            return;
        ComPtr<ID2D1SolidColorBrush> solid;
        ComPtr<ID2D1LinearGradientBrush> linear;
        ComPtr<ID2D1RadialGradientBrush> radial;
        ComPtr<ID2D1BitmapBrush> tiles;
        D2D1_MATRIX_3X2_F own;
        brush->GetTransform(&own);
        if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(solid.GetAddressOf())))) {
            withColor(solid.Get(), path.fill());
        } else if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(linear.GetAddressOf())))) {
            const D2D1_POINT_2F a = linear->GetStartPoint(), b = linear->GetEndPoint();
            ComPtr<ID2D1GradientStopCollection> stops;
            linear->GetGradientStopCollection(stops.GetAddressOf());
            gradient(path, "/ShadingType 2/Coords[" + numbers({a.x, a.y, b.x, b.y}) + "]", stops.Get(), brush->GetOpacity(), matrix(own) * transform_);
        } else if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(radial.GetAddressOf())))) {
            // (A circle of radius 1, and a matrix that makes it the ellipse.)
            const D2D1_POINT_2F c = radial->GetCenter(), o = radial->GetGradientOriginOffset();
            const float rx = radial->GetRadiusX(), ry = radial->GetRadiusY();
            ComPtr<ID2D1GradientStopCollection> stops;
            radial->GetGradientStopCollection(stops.GetAddressOf());
            gradient(path, "/ShadingType 3/Coords[" + numbers({o.x / rx, o.y / ry, 0, 0, 0, 1}) + "]", stops.Get(), brush->GetOpacity(),
                     Matrix(rx, 0, 0, ry, c.x, c.y) * matrix(own) * transform_);
        } else if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(tiles.GetAddressOf())))) {
            ComPtr<ID2D1Bitmap> bitmap;
            tiles->GetBitmap(bitmap.GetAddressOf());
            const int image = bitmap ? imageOf(bitmap.Get(), false) : 0;
            if (!image)
                return;
            const D2D1_SIZE_F size = bitmap->GetSize();
            const std::string w = number(size.width), h = number(size.height);
            const int pattern = file_.addStream("/Type/Pattern/PatternType 1/PaintType 1/TilingType 1/BBox[0 0 " + w + ' ' + h + "]/XStep " + w + "/YStep " +
                                                    h + "/Matrix[" + matrixText(matrix(own) * transform_) + "]/Resources " + ref(resources_),
                                                matrixText(imagePlace(D2D1::RectF(0, 0, size.width, size.height))) + "cm /X" + std::to_string(image) + " Do");
            patterns_.insert(pattern);
            ops_ += "q\n" + alpha(brush->GetOpacity()) + "/Pattern cs /P" + std::to_string(pattern) + " scn\n" + path.fill() + "Q\n";
        }
    }

    /// Paints a gradient in the path. The colors between two stops are premultiplied, as in Direct2D: between two
    /// different alphas, more stops come near to that.
    void gradient(const PathSink& path, const std::string& shape, ID2D1GradientStopCollection* collection, float opacity, const Matrix& m)
    {
        if (!collection || collection->GetGradientStopCount() == 0)
            return;
        std::vector<D2D1_GRADIENT_STOP> given(collection->GetGradientStopCount()), stops;
        ComPtr<ID2D1GradientStopCollection1> one;
        if (SUCCEEDED(collection->QueryInterface(IID_PPV_ARGS(one.GetAddressOf()))))
            one->GetGradientStops1(given.data(), UINT32(given.size()));
        else
            collection->GetGradientStops(given.data(), UINT32(given.size()));
        for (const D2D1_GRADIENT_STOP& s : given) {
            if (!stops.empty() && stops.back().color.a != s.color.a && s.position > stops.back().position) {
                const D2D1_GRADIENT_STOP a = stops.back();
                // (A clear stop has the color next to it.)
                if (a.color.a == 0)
                    stops.push_back({a.position, {s.color.r, s.color.g, s.color.b, 0}});
                constexpr int kParts = 8;
                for (int i = 1; i < kParts; ++i) {
                    const float f = float(i) / kParts, alpha = a.color.a * (1 - f) + s.color.a * f;
                    auto mix = [&](float c0, float c1) { return (c0 * a.color.a * (1 - f) + c1 * s.color.a * f) / alpha; };
                    stops.push_back({a.position + (s.position - a.position) * f,
                                     {mix(a.color.r, s.color.r), mix(a.color.g, s.color.g), mix(a.color.b, s.color.b), alpha}});
                }
                if (s.color.a == 0)
                    stops.push_back({s.position, {a.color.r, a.color.g, a.color.b, 0}});
            }
            stops.push_back(s);
        }
        const bool clear = std::any_of(stops.begin(), stops.end(), [](const D2D1_GRADIENT_STOP& s) { return s.color.a < 1; });
        std::string mask;
        if (clear) {
            const std::string grays = "q " + matrixText(m) + "cm /S" + std::to_string(shading(shape, stops, true)) + " sh Q";
            mask = state("/SMask<</S/Luminosity/G " + ref(form(grays, "/Group<</S/Transparency/CS/DeviceGray>>")) + ">>");
        }
        ops_ += "q\n" + path.clip() + alpha(opacity) + mask + matrixText(m) + "cm /S" + std::to_string(shading(shape, stops, false)) + " sh Q\n";
    }

    int shading(const std::string& shape, const std::vector<D2D1_GRADIENT_STOP>& stops, bool grays)
    {
        auto color = [&](const D2D1_COLOR_F& c) { return "[" + (grays ? number(c.a) : numbers({c.r, c.g, c.b})) + "]"; };
        std::string parts, bounds, encode;
        float at = 0;
        auto part = [&](const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float to) {
            if (to <= at)
                return;  // (two stops at one place: a hard edge)
            if (!parts.empty())
                bounds += number(at) + ' ';
            parts += "<</FunctionType 2/Domain[0 1]/N 1/C0" + color(a) + "/C1" + color(b) + ">>";
            encode += "0 1 ";
            at = to;
        };
        part(stops.front().color, stops.front().color, std::min(stops.front().position, 1.f));
        for (std::size_t i = 1; i < stops.size() && stops[i - 1].position < 1; ++i)
            part(stops[i - 1].color, stops[i].color, std::min(stops[i].position, 1.f));
        part(stops.back().color, stops.back().color, 1);
        const int id = file_.add("<<" + shape + "/ColorSpace/Device" + (grays ? "Gray" : "RGB") +
                                 "/Extend[true true]/Function<</FunctionType 3/Domain[0 1]/Functions[" + parts + "]/Bounds[" + bounds + "]/Encode[" + encode +
                                 "]>>>>");
        shadings_.insert(id);
        return id;
    }

    /// The mask of a layer: the alpha of the image of the brush.
    std::string softMask(ID2D1ImageBrush* brush)
    {
        ComPtr<ID2D1Image> image;
        brush->GetImage(image.GetAddressOf());
        D2D1_RECT_F source;
        brush->GetSourceRectangle(&source);
        const UINT32 w = UINT32(std::ceil(source.right - source.left)), h = UINT32(std::ceil(source.bottom - source.top));
        const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
        ComPtr<ID2D1Bitmap1> picture;
        if (!image || !w || !h || FAILED(context_->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, properties, picture.GetAddressOf())))
            return {};
        context_->SetTarget(picture.Get());
        context_->BeginDraw();
        context_->Clear(D2D1::ColorF(0, 0, 0, 0));
        context_->DrawImage(image.Get(), nullptr, &source, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
        context_->EndDraw();
        context_->SetTarget(nullptr);
        const int id = imageOf(picture.Get(), true);
        if (!id)
            return {};
        D2D1_MATRIX_3X2_F own;
        brush->GetTransform(&own);
        const std::string ops = matrixText(imagePlace(D2D1::RectF(0, 0, float(w), float(h))) * matrix(own) * transform_) + "cm /X" + std::to_string(id) + " Do";
        return state("/SMask<</S/Luminosity/G " + ref(form(ops, "/Group<</S/Transparency/CS/DeviceGray>>")) + ">>");
    }

    // --- the images

    /// The image of a bitmap; "alphaOnly": a gray image of its alpha. 0 when it cannot be read.
    int imageOf(ID2D1Bitmap* bitmap, bool alphaOnly)
    {
        int& id = images_[{bitmap, alphaOnly}];
        if (id)
            return id;
        kept_.emplace_back(bitmap);
        ComPtr<ID2D1Bitmap1> one;
        const D2D1_SIZE_U size = bitmap->GetPixelSize();
        const std::size_t count = std::size_t(size.width) * size.height;
        std::vector<std::uint8_t> bgra(count * 4);
        if (bitmap->GetPixelFormat().format != DXGI_FORMAT_B8G8R8A8_UNORM || FAILED(bitmap->QueryInterface(IID_PPV_ARGS(one.GetAddressOf()))) ||
            !readPixels(context_.Get(), one.Get(), 0, 0, size.width, size.height, bgra.data()))
            return 0;
        const bool opaque = bitmap->GetPixelFormat().alphaMode == D2D1_ALPHA_MODE_IGNORE;
        std::string rgb, alphas(count, '\xff');
        bool clear = false;
        for (std::size_t i = 0; i < count && !opaque; ++i) {
            alphas[i] = char(bgra[i * 4 + 3]);
            clear = clear || bgra[i * 4 + 3] != 255;
        }
        const std::string dict = "/Type/XObject/Subtype/Image/Width " + std::to_string(size.width) + "/Height " + std::to_string(size.height) +
                                 "/BitsPerComponent 8/ColorSpace/Device";
        const int mask = clear || alphaOnly ? file_.addStream(dict + "Gray", alphas) : 0;
        if (alphaOnly) {
            id = mask;
        } else {
            rgb.resize(count * 3);
            for (std::size_t i = 0; i < count; ++i)
                for (int k = 0; k < 3; ++k) {
                    const unsigned c = bgra[i * 4 + 2 - std::size_t(k)], a = std::uint8_t(alphas[i]);
                    rgb[i * 3 + std::size_t(k)] = char(a == 0 ? 0 : std::min(255u, (c * 255 + a / 2) / a));
                }
            std::string data = PdfFile::deflated(rgb), filter = "/Filter/FlateDecode";
            // (A photo is much smaller as a JPEG.)
            if (data.size() > 64 * 1024)
                if (std::string photo = jpeg(rgb, size.width, size.height); !photo.empty() && photo.size() < data.size() / 2) {
                    data = std::move(photo);
                    filter = "/Filter/DCTDecode";
                }
            id = file_.addRaw(dict + "RGB" + (mask ? "/SMask " + ref(mask) : "") + filter, data);
        }
        objects_.insert(id);
        return id;
    }

    static std::string jpeg(std::string rgb, UINT32 w, UINT32 h)
    {
        for (std::size_t i = 0; i + 2 < rgb.size(); i += 3)
            std::swap(rgb[i], rgb[i + 2]);  // (BGR)
        ComPtr<IStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> options;
        PROPBAG2 name{};
        name.pstrName = const_cast<wchar_t*>(L"ImageQuality");
        VARIANT quality{};
        quality.vt = VT_R4;
        quality.fltVal = 0.9f;
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        IWICImagingFactory* wic = graphics().wic.Get();
        if (!wic || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf())) ||
            FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.GetAddressOf())) ||
            FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(frame.GetAddressOf(), options.GetAddressOf())) ||
            FAILED(options->Write(1, &name, &quality)) || FAILED(frame->Initialize(options.Get())) || FAILED(frame->SetSize(w, h)) ||
            FAILED(frame->SetPixelFormat(&format)) || format != GUID_WICPixelFormat24bppBGR ||
            FAILED(frame->WritePixels(h, w * 3, UINT(rgb.size()), reinterpret_cast<BYTE*>(rgb.data()))) || FAILED(frame->Commit()) ||
            FAILED(encoder->Commit()))
            return {};
        STATSTG stat{};
        HGLOBAL memory = nullptr;
        if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(stream.Get(), &memory)))
            return {};
        std::string out(static_cast<const char*>(GlobalLock(memory)), std::size_t(stat.cbSize.QuadPart));
        GlobalUnlock(memory);
        return out;
    }

    // --- the fonts

    Face& faceOf(IDWriteFontFace* face)
    {
        for (const auto& known : faces_)
            if (known->face.Get() == face)
                return *known;
        auto made = std::make_unique<Face>();
        made->face = face;
        DWRITE_FONT_METRICS metrics;
        face->GetMetrics(&metrics);
        made->unitsPerEm = float(std::max<UINT16>(metrics.designUnitsPerEm, 1));
        faces_.push_back(std::move(made));
        return *faces_.back();
    }

    std::size_t codeOf(Face& face, UINT16 glyph, bool sideways)
    {
        const auto [found, added] = face.codes.emplace(glyph, face.glyphs.size());
        if (added) {
            if (face.glyphs.size() % 256 == 0)
                face.fonts.push_back(file_.reserve());
            face.glyphs.push_back(glyph);
            DWRITE_GLYPH_METRICS metrics{};
            face.face->GetDesignGlyphMetrics(&glyph, 1, &metrics, sideways);
            face.widths.push_back(float(sideways ? metrics.advanceHeight : metrics.advanceWidth) * 1000 / face.unitsPerEm);
        }
        return found->second;
    }

    void writeFonts(const Face& face)
    {
        const std::unordered_map<UINT16, UINT32> characters = charactersOf(face);
        for (std::size_t f = 0; f < face.fonts.size(); ++f) {
            const std::size_t begin = f * 256, end = std::min(begin + 256, face.glyphs.size());
            std::string procs, names, widths, unicode;
            for (std::size_t i = begin; i < end; ++i) {
                PathSink outline(true);
                face.face->GetGlyphRunOutline(1000, &face.glyphs[i], nullptr, nullptr, 1, FALSE, FALSE, &outline);
                const D2D1_RECT_F b = outline.ops.empty() ? D2D1_RECT_F{} : outline.bounds;
                const std::string name = "/g" + std::to_string(i - begin);
                procs += name + ' ' + ref(file_.addStream("", numbers({face.widths[i], 0, b.left, b.top, b.right, b.bottom}) + "d1\n" + outline.fill()));
                names += name;
                widths += number(face.widths[i]) + ' ';
                if (const auto found = characters.find(face.glyphs[i]); found != characters.end()) {
                    char line[40];
                    const UINT32 c = found->second;
                    if (c < 0x10000)
                        std::snprintf(line, sizeof line, "<%02X> <%04X>\n", unsigned(i - begin), c);
                    else
                        std::snprintf(line, sizeof line, "<%02X> <%04X%04X>\n", unsigned(i - begin), 0xD800 + ((c - 0x10000) >> 10), 0xDC00 + (c & 0x3FF));
                    unicode += "1 beginbfchar\n" + std::string(line) + "endbfchar\n";
                }
            }
            const int map = file_.addStream("", "/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /U def /CMapType 2 def\n"
                                                "1 begincodespacerange <00> <FF> endcodespacerange\n" + unicode + "endcmap end end");
            file_.set(face.fonts[f], "<</Type/Font/Subtype/Type3/FontBBox[0 0 0 0]/FontMatrix[0.001 0 0 0.001 0 0]/CharProcs<<" + procs +
                                         ">>/Encoding<</Type/Encoding/Differences[0" + names + "]>>/FirstChar 0/LastChar " + std::to_string(end - begin - 1) +
                                         "/Widths[" + widths + "]/Resources<<>>/ToUnicode " + ref(map) + ">>");
        }
    }

    /// The character of each glyph that the pages use, so that the text of the PDF can be copied and found.
    static std::unordered_map<UINT16, UINT32> charactersOf(const Face& face)
    {
        std::unordered_map<UINT16, UINT32> out;
        ComPtr<IDWriteFontFace1> one;
        UINT32 count = 0;
        if (FAILED(face.face.As(&one)))
            return out;
        one->GetUnicodeRanges(0, nullptr, &count);
        std::vector<DWRITE_UNICODE_RANGE> ranges(count);
        if (FAILED(one->GetUnicodeRanges(count, ranges.data(), &count)))
            return out;
        std::vector<UINT32> characters;
        std::vector<UINT16> glyphs;
        for (const DWRITE_UNICODE_RANGE& r : ranges) {
            characters.clear();
            for (UINT32 c = r.first; c <= r.last; ++c)
                characters.push_back(c);
            glyphs.resize(characters.size());
            if (FAILED(face.face->GetGlyphIndices(characters.data(), UINT32(characters.size()), glyphs.data())))
                continue;
            for (std::size_t i = 0; i < glyphs.size(); ++i)
                if (glyphs[i] && face.codes.count(glyphs[i]))
                    out.emplace(glyphs[i], characters[i]);
        }
        return out;
    }

    PdfFile& file_;
    int resources_;  ///< one list of resources for all the pages
    ComPtr<ID2D1DeviceContext> context_;
    std::string box_, ops_;
    Matrix transform_ = Matrix::Identity();
    std::vector<Layer> layers_;
    std::set<int> objects_, states_, shadings_, patterns_;
    std::map<std::string, int> stateIds_;
    std::map<std::pair<ID2D1Bitmap*, bool>, int> images_;
    std::vector<ComPtr<ID2D1Bitmap>> kept_;  ///< (an address in images_ stays the address of that bitmap)
    std::vector<std::unique_ptr<Face>> faces_;
};

}  // namespace

}  // namespace webkit::platform::win

namespace webkit {

using namespace platform::win;

bool WebView::exportPDF(const std::string& path, float pageWidth, float pageHeight, float margin)
{
    const std::string data = exportPDFData(pageWidth, pageHeight, margin);
    if (data.empty())
        return false;
    std::FILE* file = _wfopen(widen(path).c_str(), L"wb");
    if (!file)
        return false;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    return std::fclose(file) == 0 && written;
}

std::string WebView::exportPDFData(float pageWidth, float pageHeight, float margin)
{
    const float viewW = width(), viewH = height(), sx = scrollX(), sy = scrollY(), zoom = pageZoom();
    const float cssW = viewW / zoom, boxW = pageWidth - 2 * margin, boxH = pageHeight - 2 * margin;
    ComPtr<ID2D1DeviceContext> context = graphics().createContext();
    if (boxW <= 0 || boxH <= 0 || cssW <= 0 || !context)
        return {};
    // One display list for the whole page: the view as tall as its content (no scrolling; a fixed box shows once, at
    // the top). The page sees a resize, as in a print preview.
    const float cssH = std::max(contentHeight(), viewH / zoom);
    setFrame(viewW, cssH * zoom);
    const DisplayList& list = displayList();
    const float scale = std::min(1.f, boxW / cssW);  // (never larger than on the screen)
    const float pageCss = boxH / scale;              // the CSS px on one page
    const int count = std::max(1, int(std::ceil(cssH / pageCss - 0.001f)));
    PdfFile file;
    PdfSink sink(file);
    const int root = file.reserve(), pages = file.reserve();
    std::string kids;
    bool ok = true;
    std::vector<DisplayItem> items;
    for (int p = 0; p < count && ok; ++p) {
        const float w = cssW * kPixelsPerPx, h = pageCss * kPixelsPerPx, top = float(p) * pageCss;
        ComPtr<ID2D1CommandList> record;
        ok = SUCCEEDED(context->CreateCommandList(record.GetAddressOf()));
        if (!ok)
            break;
        context->SetTarget(record.Get());
        context->BeginDraw();
        context->SetTransform(D2D1::Matrix3x2F(kPixelsPerPx, 0, 0, kPixelsPerPx, 0, -top * kPixelsPerPx));
        DrawOptions options;
        options.clip = D2D1::RectF(0, 0, w, h);
        displayItemsIn(list, DamageRect{0, top, cssW, pageCss}, items);
        drawDisplayItems(context.Get(), list, items, options);
        ok = SUCCEEDED(context->EndDraw());
        context->SetTarget(nullptr);
        const int form = ok && SUCCEEDED(record->Close()) ? sink.page(record.Get(), w, h) : 0;
        ok = form != 0;
        // (Points with y up, from the pixels of the recording with y down.)
        const float s = scale / kPixelsPerPx;
        const int content = file.addStream("", numbers({s, 0, 0, -s, margin, pageHeight - margin}) + "cm /X" + std::to_string(form) + " Do");
        kids += ref(file.add("<</Type/Page/Parent " + ref(pages) + "/MediaBox[0 0 " + number(pageWidth) + ' ' + number(pageHeight) + "]/Resources " +
                             ref(sink.resources()) + "/Contents " + ref(content) + ">>")) + ' ';
    }
    setFrame(viewW, viewH);
    scrollTo(sx, sy);
    if (!ok)
        return {};
    sink.finish();
    file.set(pages, "<</Type/Pages/Kids[" + kids + "]/Count " + std::to_string(count) + ">>");
    file.set(root, "<</Type/Catalog/Pages " + ref(pages) + ">>");
    return file.finish(root);
}

}  // namespace webkit
