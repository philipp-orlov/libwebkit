// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Windows platform: fonts with DirectWrite, images with WIC, drawing with Direct2D on one Direct3D 11 device of
// the process, and the run loop on the thread's messages (a message-only window, and a high-resolution waitable timer:
// the timers of the system have steps of 15.6 ms, and the frames of a page are 16 ms apart).

#include "platform/windows/win.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <thread>

namespace webkit::platform {

namespace win {

// ---------------------------------------------------------------------------------------------- devices ---

Graphics::Graphics()
{
    // (WIC needs COM on the thread. An application that has COM already keeps its own kind of apartment.)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    D2D1_FACTORY_OPTIONS options{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &options, reinterpret_cast<void**>(factory.GetAddressOf()));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()));
    createDevices();
}

void Graphics::createDevices()
{
    d3d.Reset();
    dxgi.Reset();
    device.Reset();
    static const D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                                D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,
                                                D3D_FEATURE_LEVEL_9_1};
    // (No worker threads of the driver: they hold about 20 MB, and pages give them too little work to win time.)
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    const UINT count = UINT(std::size(kLevels));
    // (Video support: Media Foundation decodes video on the device. A device without it still draws.)
    const auto create = [&](D3D_DRIVER_TYPE type) {
        return SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, kLevels, count, D3D11_SDK_VERSION,
                                           d3d.GetAddressOf(), nullptr, nullptr)) ||
               SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, flags, kLevels, count, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr));
    };
    // (WEBKIT_WARP: the software rasterizer, for tests that must not depend on the GPU.)
    hardware = !GetEnvironmentVariableW(L"WEBKIT_WARP", nullptr, 0) && create(D3D_DRIVER_TYPE_HARDWARE);
    if (!hardware)
        create(D3D_DRIVER_TYPE_WARP);
    if (!d3d || FAILED(d3d.As(&dxgi)) || !factory)
        return;
    factory->CreateDevice(dxgi.Get(), device.GetAddressOf());
}

ComPtr<ID2D1DeviceContext> Graphics::createContext()
{
    ComPtr<ID2D1DeviceContext> context;
    if (device && SUCCEEDED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context.GetAddressOf())))
        context->SetDpi(96, 96);
    return context;
}

void Graphics::recover()
{
    ++generation;
    createDevices();
}

Graphics& graphics()
{
    static Graphics* g = new Graphics();
    return *g;
}

// --------------------------------------------------------------------------------------------- strings ---

std::wstring widen(std::string_view utf8)
{
    if (utf8.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), nullptr, 0);
    UINT page = CP_UTF8;
    if (n <= 0) {  // (not UTF-8: the bytes as Latin-1)
        page = 28591;
        n = MultiByteToWideChar(page, 0, utf8.data(), int(utf8.size()), nullptr, 0);
    }
    std::wstring out(std::size_t(std::max(n, 0)), L'\0');
    MultiByteToWideChar(page, 0, utf8.data(), int(utf8.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view utf16)
{
    if (utf16.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, utf16.data(), int(utf16.size()), nullptr, 0, nullptr, nullptr);
    std::string out(std::size_t(std::max(n, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, utf16.data(), int(utf16.size()), out.data(), n, nullptr, nullptr);
    return out;
}

namespace {

/// UTF-16 index → UTF-8 byte offset of the same text.
std::size_t utf8Offset(std::string_view utf8, UINT32 utf16)
{
    std::size_t i = 0;
    UINT32 units = 0;
    while (i < utf8.size() && units < utf16) {
        const std::uint8_t c = std::uint8_t(utf8[i]);
        const std::size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        units += len == 4 ? 2 : 1;
        i += len;
    }
    return std::min(i, utf8.size());
}

std::string lower(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return out;
}

/// The families of a font-family list, without quotes.
std::vector<std::string> families(std::string_view list)
{
    std::vector<std::string> out;
    std::string current;
    char quote = 0;
    bool quoted = false;
    // (A generic name in quotes is the name of a font, and no font has such a name: it is left out.)
    auto push = [&] {
        const std::size_t start = current.find_first_not_of(" \t\n");
        const std::string name = lower(start == std::string::npos ? std::string() : current.substr(start));
        if (!(quoted && (name == "serif" || name == "sans-serif" || name == "monospace" || name == "cursive" || name == "fantasy")))
            out.push_back(current);
        current.clear();
        quoted = false;
    };
    for (char c : list) {
        if (quote) {
            if (c == quote)
                quote = 0;
            else
                current += c;
        } else if (c == '"' || c == '\'') {
            quote = c;
            quoted = true;
        } else if (c == ',') {
            push();
        } else {
            current += c;
        }
    }
    push();
    for (std::string& f : out) {
        const std::size_t a = f.find_first_not_of(" \t\n");
        const std::size_t b = f.find_last_not_of(" \t\n");
        f = a == std::string::npos ? std::string() : f.substr(a, b - a + 1);
    }
    out.erase(std::remove(out.begin(), out.end(), std::string()), out.end());
    return out;
}

// --------------------------------------------------------------------------------------- shaped lines ---

/// Takes the glyph runs of a text layout: DirectWrite shapes the text, picks the fallback fonts and orders the runs of
/// both directions; the font keeps only the glyphs.
class RunCollector final : public IDWriteTextRenderer
{
public:
    explicit RunCollector(Line& line, float baseline) : line_(line), baseline_(baseline) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == __uuidof(IUnknown) || id == __uuidof(IDWritePixelSnapping) || id == __uuidof(IDWriteTextRenderer)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override
    {
        *disabled = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override
    {
        *m = DWRITE_MATRIX{1, 0, 0, 1, 0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* ppd) override
    {
        *ppd = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode, const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION* description, IUnknown*) override
    {
        // (A zero-width space has no glyph, and Direct2D refuses to draw a run without glyphs.)
        if (run->glyphCount == 0)
            return S_OK;
        GlyphRun out = copy(*run, x, y - baseline_);
        // Color fonts (emoji): the layers of each glyph, in their colors.
        ComPtr<IDWriteFontFace2> face2;
        if (SUCCEEDED(run->fontFace->QueryInterface(IID_PPV_ARGS(face2.GetAddressOf()))) && face2->IsColorFont()) {
            ComPtr<IDWriteColorGlyphRunEnumerator> layers;
            if (graphics().dwrite->TranslateColorGlyphRun(x, y, run, description, mode, nullptr, 0, layers.GetAddressOf()) == S_OK) {
                out.layerBegin = std::uint32_t(line_.layers.size());
                BOOL more = FALSE;
                while (SUCCEEDED(layers->MoveNext(&more)) && more) {
                    const DWRITE_COLOR_GLYPH_RUN* layer = nullptr;
                    if (FAILED(layers->GetCurrentRun(&layer)))
                        break;
                    GlyphRun::Layer l;
                    l.run = std::uint32_t(line_.colorRuns.size());
                    l.textColor = layer->paletteIndex == 0xFFFF;
                    l.color = D2D1_COLOR_F{layer->runColor.r, layer->runColor.g, layer->runColor.b, layer->runColor.a};
                    line_.colorRuns.push_back(copy(layer->glyphRun, layer->baselineOriginX, layer->baselineOriginY - baseline_));
                    line_.layers.push_back(l);
                }
                out.layerCount = std::uint32_t(line_.layers.size()) - out.layerBegin;
            }
        }
        line_.runs.push_back(std::move(out));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

private:
    static GlyphRun copy(const DWRITE_GLYPH_RUN& run, float x, float y)
    {
        GlyphRun out;
        out.face = run.fontFace;
        out.size = run.fontEmSize;
        out.x = x;
        out.y = y;
        out.bidiLevel = run.bidiLevel;
        out.sideways = run.isSideways != FALSE;
        out.glyphs.assign(run.glyphIndices, run.glyphIndices + run.glyphCount);
        if (run.glyphAdvances)
            out.advances.assign(run.glyphAdvances, run.glyphAdvances + run.glyphCount);
        if (run.glyphOffsets)
            out.offsets.assign(run.glyphOffsets, run.glyphOffsets + run.glyphCount);
        return out;
    }

    Line& line_;
    float baseline_;
};

std::uint32_t tagOf(std::string_view four)
{
    return std::uint32_t(std::uint8_t(four[0])) | (std::uint32_t(std::uint8_t(four[1])) << 8) |
           (std::uint32_t(std::uint8_t(four[2])) << 16) | (std::uint32_t(std::uint8_t(four[3])) << 24);
}

}  // namespace

WinFont::WinFont(FontDescription d, ComPtr<IDWriteTextFormat> format, ComPtr<IDWriteFontFace> face, ComPtr<IDWriteFontFallback> fallback,
                 std::vector<DWRITE_FONT_AXIS_VALUE> axes, bool opticalSize, float size)
    : Font(std::move(d)), format_(std::move(format)), fallback_(std::move(fallback)), axes_(std::move(axes)), opticalSize_(opticalSize),
      size_(size)
{
    // (font-size: 0 gives text no size at all.)
    if (!format_ || !face || description.size <= 0)
        return;
    format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    // The OpenType features ("tag=value"; "@tag=value" are variations, "!opsz" stops the optical size).
    for (std::string_view rest = description.features; !rest.empty();) {
        const std::size_t comma = rest.find(',');
        const std::string_view one = rest.substr(0, comma);
        rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
        if (one.size() < 6 || one[0] == '@' || one[0] == '!' || one[4] != '=')
            continue;
        if (!typography_)
            graphics().dwrite->CreateTypography(typography_.GetAddressOf());
        if (typography_)
            typography_->AddFontFeature(DWRITE_FONT_FEATURE{DWRITE_FONT_FEATURE_TAG(tagOf(one)), UINT32(std::atoi(std::string(one.substr(5)).c_str()))});
    }
    ComPtr<IDWriteTextFormat3> format3;
    if (SUCCEEDED(format_.As(&format3))) {
        if (!axes_.empty())
            format3->SetFontAxisValues(axes_.data(), UINT32(axes_.size()));
        format3->SetAutomaticFontAxes(opticalSize_ ? DWRITE_AUTOMATIC_FONT_AXES_OPTICAL_SIZE : DWRITE_AUTOMATIC_FONT_AXES_NONE);
    }
    // As Chrome has them: each metric a whole number of px.
    DWRITE_FONT_METRICS m{};
    face->GetMetrics(&m);
    const float s = m.designUnitsPerEm ? size_ / float(m.designUnitsPerEm) : 0;
    metrics.ascent = std::round(float(m.ascent) * s);
    metrics.descent = std::round(float(m.descent) * s);
    metrics.lineGap = std::round(float(m.lineGap) * s);
    metrics.xHeight = float(m.xHeight) * s;
    metrics.capHeight = float(m.capHeight) * s;
    // The x-height is the top of the glyph of "x" when the font has one (the value of the font's table can differ).
    const UINT32 x = 'x';
    UINT16 glyph = 0;
    if (SUCCEEDED(face->GetGlyphIndices(&x, 1, &glyph)) && glyph) {
        DWRITE_GLYPH_METRICS gm{};
        if (SUCCEEDED(face->GetDesignGlyphMetrics(&glyph, 1, &gm, FALSE)))
            metrics.xHeight = float(gm.verticalOriginY - gm.topSideBearing) * s;
    }
    metrics.spaceWidth = measure(" ");
    // The character width of text fields: the average width of the OS/2 table and the width of the bounding box of
    // the head table, as in Chrome; the width of "0" for a font without them.
    metrics.avgCharWidth = measure("0");
    const void* data = nullptr;
    UINT32 length = 0;
    void* context = nullptr;
    BOOL exists = FALSE;
    if (SUCCEEDED(face->TryGetFontTable(DWRITE_MAKE_OPENTYPE_TAG('O', 'S', '/', '2'), &data, &length, &context, &exists)) && exists) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        if (length >= 4) {
            const std::int16_t avg = std::int16_t((p[2] << 8) | p[3]);
            if (avg > 0)
                metrics.avgCharWidth = std::round(float(avg) * s);
        }
        face->ReleaseFontTable(context);
        if (SUCCEEDED(face->TryGetFontTable(DWRITE_MAKE_OPENTYPE_TAG('h', 'e', 'a', 'd'), &data, &length, &context, &exists)) && exists) {
            p = static_cast<const std::uint8_t*>(data);
            if (length >= 44) {
                const std::int16_t xMin = std::int16_t((p[36] << 8) | p[37]), xMax = std::int16_t((p[40] << 8) | p[41]);
                metrics.maxCharWidth = std::round(float(xMax - xMin) * s);
            }
            face->ReleaseFontTable(context);
        }
    }
}

ComPtr<IDWriteTextLayout> WinFont::layout(const std::wstring& text, float letterSpacing)
{
    ComPtr<IDWriteTextLayout> made;
    if (FAILED(graphics().dwrite->CreateTextLayout(text.data(), UINT32(text.size()), format_.Get(), 1e7f, 1e7f, made.GetAddressOf())))
        return nullptr;
    const DWRITE_TEXT_RANGE all{0, UINT32(text.size())};
    if (typography_)
        made->SetTypography(typography_.Get(), all);
    if (letterSpacing != 0) {
        ComPtr<IDWriteTextLayout1> one;
        if (SUCCEEDED(made.As(&one)))
            one->SetCharacterSpacing(0, letterSpacing, 0, all);
    }
    if (fallback_) {
        ComPtr<IDWriteTextLayout2> two;
        if (SUCCEEDED(made.As(&two)))
            two->SetFontFallback(fallback_.Get());
    }
    return made;
}

std::shared_ptr<Line> WinFont::makeLine(std::string_view utf8, float letterSpacing)
{
    const std::wstring text = widen(utf8);
    ComPtr<IDWriteTextLayout> l = layout(text, letterSpacing);
    if (!l)
        return nullptr;
    auto out = std::make_shared<Line>();
    DWRITE_TEXT_METRICS tm{};
    l->GetMetrics(&tm);
    out->width = tm.widthIncludingTrailingWhitespace;
    DWRITE_LINE_METRICS lm{};
    UINT32 lines = 0;
    l->GetLineMetrics(&lm, 1, &lines);
    RunCollector collector(*out, lm.baseline);
    l->Draw(nullptr, &collector, 0, 0);
    return out;
}

std::shared_ptr<const Line> WinFont::line(std::string_view utf8, float letterSpacing)
{
    if (!format_ || description.size <= 0)
        return nullptr;
    std::string key(reinterpret_cast<const char*>(&letterSpacing), sizeof letterSpacing);
    key.append(utf8.data(), utf8.size());
    {
        std::lock_guard<std::mutex> lock(linesMutex_);
        auto found = lines_.find(key);
        if (found != lines_.end())
            return found->second;
    }
    std::shared_ptr<const Line> made = makeLine(utf8, letterSpacing);
    if (!made)
        return nullptr;
    std::lock_guard<std::mutex> lock(linesMutex_);
    if (lines_.size() >= kMaxLines)
        lines_.clear();
    lines_.emplace(std::move(key), made);
    return made;
}

float WinFont::measure(std::string_view utf8)
{
    if (utf8.empty())
        return 0;
    auto l = line(utf8, 0);
    return l ? l->width : 0;
}

std::size_t WinFont::offsetForX(std::string_view utf8, float x)
{
    if (!format_ || description.size <= 0 || utf8.empty())
        return 0;
    ComPtr<IDWriteTextLayout> l = layout(widen(utf8), 0);
    if (!l)
        return 0;
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS hit{};
    if (FAILED(l->HitTestPoint(x, 0, &trailing, &inside, &hit)))
        return 0;
    return utf8Offset(utf8, hit.textPosition + (trailing ? hit.length : 0));
}

// ---------------------------------------------------------------------------------------------- images ---

WinImage::WinImage(int w, int h, std::vector<std::uint8_t> pixels, std::shared_ptr<const std::string> file)
    : pixels_(std::move(pixels)), file_(std::move(file))
{
    width = w;
    height = h;
}

WinImage::WinImage(int w, int h, ComPtr<ID2D1Bitmap1> bitmap) : bitmap_(std::move(bitmap)), generation_(graphics().generation)
{
    width = w;
    height = h;
}

ID2D1Bitmap1* WinImage::bitmap()
{
    Graphics& g = graphics();
    if (bitmap_ && generation_ == g.generation)
        return bitmap_.Get();
    bitmap_.Reset();
    scaled_.Reset();
    if (pixels_.empty() && file_) {
        int w = 0, h = 0, frames = 0;
        if (!decodePixels(*file_, w, h, frames, pixels_) || w != width || h != height)
            pixels_.clear();
    }
    if (pixels_.empty() || !g.device)
        return nullptr;
    ComPtr<ID2D1DeviceContext> context = g.createContext();
    const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_NONE, nullptr};
    if (!context || FAILED(context->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), pixels_.data(), UINT32(width) * 4, properties,
                                                 bitmap_.GetAddressOf())))
        return nullptr;
    generation_ = g.generation;
    // (A file can be decoded again: the pixels are on the GPU now.)
    if (file_)
        std::vector<std::uint8_t>().swap(pixels_);
    return bitmap_.Get();
}

ID2D1Bitmap1* WinImage::scaled(UINT32 w, UINT32 h)
{
    ID2D1Bitmap1* source = bitmap();
    if (!source)
        return nullptr;
    if (w == UINT32(width) && h == UINT32(height))
        return source;
    if (scaled_) {
        const D2D1_SIZE_U size = scaled_->GetPixelSize();
        if (size.width == w && size.height == h)
            return scaled_.Get();
    }
    if (w == 0 || h == 0 || std::size_t(w) * h > kMaxScaledPixels)
        return nullptr;
    ComPtr<ID2D1DeviceContext> context = graphics().createContext();
    ComPtr<ID2D1Bitmap1> target;
    const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
    if (!context || FAILED(context->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, properties, target.GetAddressOf())))
        return nullptr;
    context->SetTarget(target.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0, 0, 0, 0));
    context->DrawBitmap(source, D2D1::RectF(0, 0, float(w), float(h)), 1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    if (FAILED(context->EndDraw()))
        return nullptr;
    scaled_ = target;
    return scaled_.Get();
}

bool WinImage::straightPixels(std::vector<std::uint8_t>& rgba) const
{
    int w = 0, h = 0, count = 0;
    return file_ && decodePixels(*file_, w, h, count, rgba, true) && w == width && h == height;
}

/// Turns pixels as the orientation of EXIF (2 to 8) says: the picture of a camera that was held another way.
static void orient(std::vector<std::uint8_t>& pixels, UINT& w, UINT& h, UINT orientation)
{
    const UINT outW = orientation >= 5 ? h : w, outH = orientation >= 5 ? w : h;
    std::vector<std::uint8_t> out(pixels.size());
    for (UINT y = 0; y < outH; ++y)
        for (UINT x = 0; x < outW; ++x) {
            UINT fromX = orientation >= 5 ? y : x, fromY = orientation >= 5 ? x : y;
            if (orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8)
                fromX = w - 1 - fromX;
            if (orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7)
                fromY = h - 1 - fromY;
            std::memcpy(&out[(std::size_t(y) * outW + x) * 4], &pixels[(std::size_t(fromY) * w + fromX) * 4], 4);
        }
    pixels.swap(out);
    w = outW, h = outH;
}

bool decodePixels(const std::string& data, int& width, int& height, int& frames, std::vector<std::uint8_t>& pixels, bool straight)
{
    IWICImagingFactory* wic = graphics().wic.Get();
    if (!wic || data.empty() || data.size() > 0xFFFFFFFFu)
        return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.GetAddressOf())) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(data.data())), DWORD(data.size()))))
        return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())))
        return false;
    UINT count = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrameCount(&count)) || count == 0 || FAILED(decoder->GetFrame(0, frame.GetAddressOf())))
        return false;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.GetAddressOf())) ||
        FAILED(converter->Initialize(frame.Get(), straight ? GUID_WICPixelFormat32bppRGBA : GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(converter->GetSize(&w, &h)) || w == 0 || h == 0 || std::uint64_t(w) * h > (std::uint64_t(1) << 28))
        return false;
    // A GIF frame can be a part of the picture: it goes to its place in the picture's own size.
    UINT left = 0, top = 0, pw = w, ph = h;
    GUID container{};
    if (SUCCEEDED(decoder->GetContainerFormat(&container)) && container == GUID_ContainerFormatGif) {
        auto number = [](IWICMetadataQueryReader* reader, const wchar_t* name, UINT& out) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (reader && SUCCEEDED(reader->GetMetadataByName(name, &v)) && v.vt == VT_UI2)
                out = v.uiVal;
            PropVariantClear(&v);
        };
        ComPtr<IWICMetadataQueryReader> global, local;
        decoder->GetMetadataQueryReader(global.GetAddressOf());
        frame->GetMetadataQueryReader(local.GetAddressOf());
        number(global.Get(), L"/logscrdesc/Width", pw);
        number(global.Get(), L"/logscrdesc/Height", ph);
        number(local.Get(), L"/imgdesc/Left", left);
        number(local.Get(), L"/imgdesc/Top", top);
        if (pw == 0 || ph == 0 || std::uint64_t(pw) * ph > (std::uint64_t(1) << 28))
            pw = w, ph = h, left = top = 0;
    }
    pixels.assign(std::size_t(pw) * ph * 4, 0);
    if (pw == w && ph == h) {
        if (FAILED(converter->CopyPixels(nullptr, w * 4, UINT(pixels.size()), pixels.data())))
            return false;
    } else {
        // (The part inside the picture.)
        const UINT cw = left < pw ? std::min(w, pw - left) : 0, ch = top < ph ? std::min(h, ph - top) : 0;
        if (cw && ch) {
            const WICRect part{0, 0, INT(cw), INT(ch)};
            if (FAILED(converter->CopyPixels(&part, pw * 4, UINT(pixels.size() - (std::size_t(top) * pw + left) * 4),
                                             pixels.data() + (std::size_t(top) * pw + left) * 4)))
                return false;
        }
    }
    ComPtr<IWICMetadataQueryReader> metadata;
    if (SUCCEEDED(frame->GetMetadataQueryReader(metadata.GetAddressOf()))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(metadata->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2 && v.uiVal >= 2 && v.uiVal <= 8)
            orient(pixels, pw, ph, v.uiVal);
        PropVariantClear(&v);
    }
    width = int(pw);
    height = int(ph);
    frames = int(count);
    return true;
}

}  // namespace win

namespace {

using namespace win;

// ----------------------------------------------------------------------------------------------- fonts ---

class WinFonts final : public FontBackend
{
public:
    WinFonts()
    {
        Graphics& g = graphics();
        if (!g.dwrite)
            return;
        g.dwrite->GetSystemFontCollection(system_.GetAddressOf());
        g.dwrite->CreateInMemoryFontFileLoader(loader_.GetAddressOf());
        if (loader_)
            g.dwrite->RegisterFontFileLoader(loader_.Get());
    }

    Font* font(const FontDescription& d) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = d.family + "|" + std::to_string(d.size) + "|" + std::to_string(d.weight) + (d.italic ? "i" : "") + "|" + d.features;
        auto it = cache_.find(key);
        if (it != cache_.end())
            return it->second;
        std::unique_ptr<WinFont> made;
        for (const std::string& family : families(d.family))
            if ((made = create(family, d)))
                break;
        if (!made)
            made = create("Times New Roman", d);
        if (!made)
            made = std::make_unique<WinFont>(d, nullptr, nullptr, nullptr, std::vector<DWRITE_FONT_AXIS_VALUE>(), true, 0.f);
        Font* out = made.get();
        all_.push_back(std::move(made));
        cache_[key] = out;
        return out;
    }

    bool registerFont(const std::string& family, int weight, bool italic, const std::string& data,
                      const std::vector<std::pair<char32_t, char32_t>>& ranges, int weightMax, float sizeAdjust) override
    {
        Graphics& g = graphics();
        if (!g.dwrite || !loader_ || data.size() < 12)
            return false;
        // WOFF and WOFF2: DirectWrite unpacks them.
        std::string unpacked;
        const void* bytes = data.data();
        std::size_t size = data.size();
        const bool woff = data.compare(0, 4, "wOFF") == 0, woff2 = data.compare(0, 4, "wOF2") == 0;
        if (woff || woff2) {
            ComPtr<IDWriteFontFileStream> stream;
            UINT64 length = 0;
            const void* fragment = nullptr;
            void* context = nullptr;
            if (FAILED(g.dwrite->UnpackFontFile(woff ? DWRITE_CONTAINER_TYPE_WOFF : DWRITE_CONTAINER_TYPE_WOFF2, data.data(), UINT32(data.size()),
                                                stream.GetAddressOf())) ||
                FAILED(stream->GetFileSize(&length)) || FAILED(stream->ReadFileFragment(&fragment, 0, length, &context)))
                return false;
            unpacked.assign(static_cast<const char*>(fragment), std::size_t(length));
            stream->ReleaseFileFragment(context);
            bytes = unpacked.data();
            size = unpacked.size();
        }
        ComPtr<IDWriteFontFile> file;
        if (FAILED(loader_->CreateInMemoryFontFileReference(g.dwrite.Get(), bytes, UINT32(size), nullptr, file.GetAddressOf())))
            return false;
        BOOL supported = FALSE;
        DWRITE_FONT_FILE_TYPE fileType{};
        DWRITE_FONT_FACE_TYPE faceType{};
        UINT32 faces = 0;
        if (FAILED(file->Analyze(&supported, &fileType, &faceType, &faces)) || !supported || faces == 0)
            return false;
        ComPtr<IDWriteFontSetBuilder> builder0;
        ComPtr<IDWriteFontSetBuilder1> builder;
        ComPtr<IDWriteFontSet> set;
        ComPtr<IDWriteFontCollection1> collection;
        if (FAILED(g.dwrite->CreateFontSetBuilder(builder0.GetAddressOf())) || FAILED(builder0.As(&builder)) ||
            FAILED(builder->AddFontFile(file.Get())) || FAILED(builder->CreateFontSet(set.GetAddressOf())) ||
            FAILED(g.dwrite->CreateFontCollectionFromFontSet(set.Get(), collection.GetAddressOf())) || collection->GetFontFamilyCount() == 0)
            return false;
        WebFace face;
        face.collection = collection;
        face.family = familyName(collection.Get(), 0);
        face.italic = italic;
        face.sizeAdjust = sizeAdjust;
        bool latin = ranges.empty();
        for (const auto& [first, last] : ranges) {
            latin = latin || (first <= U'a' && U'a' <= last);
            face.ranges.push_back(DWRITE_UNICODE_RANGE{UINT32(first), UINT32(last)});
        }
        face.latin = latin;
        // The weight axis of a variable font: its range, when the rule has no font-weight.
        float low = 0, high = 0;
        face.variable = weightAxis(collection.Get(), low, high);
        if (weightMax < 0 && face.variable) {
            weight = int(low);
            weightMax = int(high);
        }
        face.weight = weight;
        face.weightMax = std::max(weight, weightMax);
        std::lock_guard<std::mutex> lock(mutex_);
        web_[lower(family)].push_back(std::move(face));
        // Lookups made before the font came go again (the fonts stay: display lists may still use them).
        cache_.clear();
        return true;
    }

private:
    struct WebFace
    {
        int weight = 400;
        int weightMax = 400;  ///< more than `weight` for a variable font that has each weight of the range
        bool italic = false;
        bool latin = false;  ///< its unicode-range has the Latin letters (or there is no range)
        bool variable = false;
        float sizeAdjust = 1;
        ComPtr<IDWriteFontCollection1> collection;
        std::wstring family;
        std::vector<DWRITE_UNICODE_RANGE> ranges;
    };

    static std::wstring familyName(IDWriteFontCollection* collection, UINT32 index)
    {
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(collection->GetFontFamily(index, family.GetAddressOf())) || FAILED(family->GetFamilyNames(names.GetAddressOf())))
            return {};
        UINT32 at = 0;
        BOOL found = FALSE;
        if (FAILED(names->FindLocaleName(L"en-us", &at, &found)) || !found)
            at = 0;
        UINT32 length = 0;
        if (FAILED(names->GetStringLength(at, &length)))
            return {};
        std::wstring out(length + 1, L'\0');
        names->GetString(at, out.data(), length + 1);
        out.resize(length);
        return out;
    }

    static bool weightAxis(IDWriteFontCollection1* collection, float& low, float& high)
    {
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteFont> font;
        ComPtr<IDWriteFontFace> face;
        ComPtr<IDWriteFontFace5> face5;
        ComPtr<IDWriteFontResource> resource;
        if (FAILED(collection->GetFontFamily(0, family.GetAddressOf())) || FAILED(family->GetFont(0, font.GetAddressOf())) ||
            FAILED(font->CreateFontFace(face.GetAddressOf())) || FAILED(face.As(&face5)) || !face5->HasVariations() ||
            FAILED(face5->GetFontResource(resource.GetAddressOf())))
            return false;
        const UINT32 count = resource->GetFontAxisCount();
        std::vector<DWRITE_FONT_AXIS_RANGE> axes(count);
        if (count == 0 || FAILED(resource->GetFontAxisRanges(axes.data(), count)))
            return false;
        for (const DWRITE_FONT_AXIS_RANGE& a : axes)
            if (a.axisTag == DWRITE_FONT_AXIS_TAG_WEIGHT) {
                low = a.minValue;
                high = a.maxValue;
                return true;
            }
        return false;
    }

    /// The variations of "@tag=value" in the features.
    static std::vector<DWRITE_FONT_AXIS_VALUE> variations(const std::string& features, bool& opticalSize)
    {
        std::vector<DWRITE_FONT_AXIS_VALUE> out;
        opticalSize = features.find("!opsz") == std::string::npos;
        for (std::string_view rest = features; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view one = rest.substr(0, comma);
            rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
            if (one.size() < 7 || one[0] != '@' || one[5] != '=')
                continue;
            const DWRITE_FONT_AXIS_TAG tag = DWRITE_FONT_AXIS_TAG(tagOf(one.substr(1, 4)));
            // (An optical size of font-variation-settings wins over the automatic one.)
            if (tag == DWRITE_FONT_AXIS_TAG_OPTICAL_SIZE)
                opticalSize = false;
            out.push_back(DWRITE_FONT_AXIS_VALUE{tag, float(std::atof(std::string(one.substr(6)).c_str()))});
        }
        return out;
    }

    std::unique_ptr<WinFont> make(const FontDescription& d, const std::wstring& family, IDWriteFontCollection* collection, int weight,
                                  float size, ComPtr<IDWriteFontFallback> fallback, std::vector<DWRITE_FONT_AXIS_VALUE> axes)
    {
        Graphics& g = graphics();
        const DWRITE_FONT_WEIGHT w = DWRITE_FONT_WEIGHT(std::clamp(weight, 1, 999));
        const DWRITE_FONT_STYLE style = d.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
        UINT32 index = 0;
        BOOL exists = FALSE;
        if (FAILED(collection->FindFamilyName(family.c_str(), &index, &exists)) || !exists)
            return nullptr;
        ComPtr<IDWriteFontFamily> fontFamily;
        ComPtr<IDWriteFont> font;
        ComPtr<IDWriteFontFace> face;
        if (FAILED(collection->GetFontFamily(index, fontFamily.GetAddressOf())) ||
            FAILED(fontFamily->GetFirstMatchingFont(w, DWRITE_FONT_STRETCH_NORMAL, style, font.GetAddressOf())) ||
            FAILED(font->CreateFontFace(face.GetAddressOf())))
            return nullptr;
        ComPtr<IDWriteTextFormat> format;
        if (size > 0 &&
            FAILED(g.dwrite->CreateTextFormat(family.c_str(), collection, w, style, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", format.GetAddressOf())))
            return nullptr;
        bool opticalSize = true;
        std::vector<DWRITE_FONT_AXIS_VALUE> more = variations(d.features, opticalSize);
        axes.insert(axes.end(), more.begin(), more.end());
        return std::make_unique<WinFont>(d, format, face, std::move(fallback), std::move(axes), opticalSize, size);
    }

    std::unique_ptr<WinFont> create(const std::string& name, const FontDescription& d)
    {
        const std::string family = lower(name);
        // Web fonts first: the face of the nearest weight and the same style, for Latin text when the family comes in
        // parts by unicode-range. The other parts of that weight and style give the characters it does not have.
        auto web = web_.find(family);
        if (web != web_.end() && !web->second.empty()) {
            const WebFace* best = nullptr;
            int bestScore = 1 << 30;
            for (const WebFace& f : web->second) {
                const int score = std::abs(std::clamp(d.weight, f.weight, f.weightMax) - d.weight) + (f.italic != d.italic ? 1000 : 0) +
                                  (f.latin ? 0 : 2000);
                if (score < bestScore) {
                    bestScore = score;
                    best = &f;
                }
            }
            ComPtr<IDWriteFontFallback> fallback;
            ComPtr<IDWriteFontFallbackBuilder> builder;
            for (const WebFace& f : web->second) {
                if (&f == best || f.weight != best->weight || f.italic != best->italic)
                    continue;
                if (!builder && FAILED(graphics().dwrite->CreateFontFallbackBuilder(builder.GetAddressOf())))
                    break;
                static const DWRITE_UNICODE_RANGE kAll{0, 0x10FFFF};
                const WCHAR* names[] = {f.family.c_str()};
                builder->AddMapping(f.ranges.empty() ? &kAll : f.ranges.data(), f.ranges.empty() ? 1 : UINT32(f.ranges.size()), names, 1,
                                    f.collection.Get(), nullptr, nullptr, 1);
            }
            if (builder) {
                ComPtr<IDWriteFontFallback> system;
                if (SUCCEEDED(graphics().dwrite->GetSystemFontFallback(system.GetAddressOf())))
                    builder->AddMappings(system.Get());
                builder->CreateFontFallback(fallback.GetAddressOf());
            }
            const int weight = std::clamp(d.weight, best->weight, best->weightMax);
            std::vector<DWRITE_FONT_AXIS_VALUE> axes;
            if (best->variable)
                axes.push_back(DWRITE_FONT_AXIS_VALUE{DWRITE_FONT_AXIS_TAG_WEIGHT, float(weight)});
            // (A face lighter than 600 asked for bold: DirectWrite makes it bold.)
            return make(d, best->family, best->collection.Get(), best->weightMax < 600 ? d.weight : weight, d.size * best->sizeAdjust,
                        fallback, std::move(axes));
        }
        // The names that pages use for the fonts of other systems, as Chrome has them on Windows.
        std::string real = name;
        if (family == "serif" || family == "times" || family == "ui-serif")
            real = "Times New Roman";
        else if (family == "sans-serif" || family == "helvetica")
            real = "Arial";
        else if (family == "monospace" || family == "ui-monospace")
            real = "Consolas";
        else if (family == "courier")
            real = "Courier New";
        else if (family == "cursive")
            real = "Comic Sans MS";
        else if (family == "fantasy")
            real = "Impact";
        else if (family == "system-ui" || family == "-apple-system" || family == "blinkmacsystemfont" || family == "ui-sans-serif" ||
                 family == "ui-rounded")
            real = "Segoe UI";
        if (!system_)
            return nullptr;
        return make(d, widen(real), system_.Get(), d.weight, d.size, nullptr, {});
    }

    std::mutex mutex_;
    ComPtr<IDWriteFontCollection> system_;
    ComPtr<IDWriteInMemoryFontFileLoader> loader_;
    std::unordered_map<std::string, Font*> cache_;
    std::vector<std::unique_ptr<WinFont>> all_;
    std::unordered_map<std::string, std::vector<WebFace>> web_;
};

// ------------------------------------------------------------------------------------------- run loop ---

/// Tasks and timers run from the messages of the thread that made the loop (the main thread): from the application's
/// message loop, also in the modal loops of the system (a window that moves or changes size). A task that runs a
/// modal loop of its own (a dialog for alert()) holds the others until it returns, as a page's script must not run
/// meanwhile.
class WinRunLoop final : public RunLoop
{
public:
    WinRunLoop()
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = &WinRunLoop::proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WebKitRunLoop";
        RegisterClassExW(&wc);
        window_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        SetWindowLongPtrW(window_, GWLP_USERDATA, LONG_PTR(this));
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_)
            timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        // (The thread only turns the signal of the timer into a message: the timers run on the main thread.)
        std::thread([window = window_, timer = timer_] {
            while (WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0)
                PostMessageW(window, kTimersMessage, 0, 0);
        }).detach();
    }

    void post(std::function<void()> task) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
        if (!wakePosted_) {
            wakePosted_ = true;
            PostMessageW(window_, kTasksMessage, 0, 0);
        }
    }

    std::uint64_t addTimer(double milliseconds, std::function<void()> task) override
    {
        const std::uint64_t id = ++nextId_;
        const double due = now() + std::max(0.0, milliseconds);
        auto at = timers_.emplace(due, Timer{id, std::move(task)});
        ids_.emplace(id, at);
        if (at == timers_.begin())
            arm();
        return id;
    }

    void cancelTimer(std::uint64_t id) override
    {
        auto it = ids_.find(id);
        if (it == ids_.end())
            return;
        timers_.erase(it->second);
        ids_.erase(it);
    }

    void run() override
    {
        // (A loop inside a task: the tasks run in it.)
        const bool wasBusy = busy_;
        busy_ = false;
        stopped_ = false;
        MSG msg;
        while (!stopped_) {
            const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
            if (got <= 0) {
                if (got == 0)
                    PostQuitMessage(int(msg.wParam));
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        stopped_ = false;
        busy_ = wasBusy;
    }

    void stop() override
    {
        stopped_ = true;
        PostMessageW(window_, WM_NULL, 0, 0);
    }

    /// A task or a timer runs now (the view does not draw inside one).
    bool busy() const { return busy_; }

private:
    static constexpr UINT kTasksMessage = WM_APP + 1;
    static constexpr UINT kTimersMessage = WM_APP + 2;
    struct Timer
    {
        std::uint64_t id;
        std::function<void()> task;
    };
    using Timers = std::multimap<double, Timer>;

    static double now()
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static LRESULT CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l)
    {
        auto* self = reinterpret_cast<WinRunLoop*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self && (message == kTasksMessage || message == kTimersMessage)) {
            self->drain();
            return 0;
        }
        return DefWindowProcW(window, message, w, l);
    }

    /// Sets the waitable timer to the first timer.
    void arm()
    {
        if (timers_.empty())
            return;
        const double wait = timers_.begin()->first - now();
        if (wait <= 0) {
            PostMessageW(window_, kTimersMessage, 0, 0);
            return;
        }
        LARGE_INTEGER due;
        due.QuadPart = -std::max<LONGLONG>(1, LONGLONG(wait * 10000));  // (relative, in 100 ns)
        SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
    }

    void drain()
    {
        if (busy_) {
            again_ = true;
            return;
        }
        busy_ = true;
        const auto runTasks = [this] {
            std::deque<std::function<void()>> batch;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                batch.swap(tasks_);
                wakePosted_ = false;
            }
            for (auto& task : batch)
                task();
        };
        do {
            again_ = false;
            runTasks();
            // The timers that are due now (not those that the timers add). The tasks that a timer posts run before the
            // next timer, as in the other run loops: a timer that stops the loop comes after them.
            const double t = now();
            while (!timers_.empty() && timers_.begin()->first <= t) {
                auto first = timers_.begin();
                std::function<void()> task = std::move(first->second.task);
                ids_.erase(first->second.id);
                timers_.erase(first);
                task();
                runTasks();
            }
        } while (again_);
        busy_ = false;
        arm();
    }

    HWND window_ = nullptr;
    HANDLE timer_ = nullptr;
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
    bool wakePosted_ = false;
    Timers timers_;
    std::unordered_map<std::uint64_t, Timers::iterator> ids_;
    std::uint64_t nextId_ = 0;
    bool stopped_ = false;
    bool busy_ = false;
    bool again_ = false;
};

// ------------------------------------------------------------------------------------------- platform ---

class WinPlatform final : public Platform
{
public:
    WinPlatform()
    {
        // The formats of the user's region, without the user's own changes to them (as the browsers do).
        auto info = [](LCTYPE type) {
            wchar_t buffer[128] = L"";
            GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, type | LOCALE_NOUSEROVERRIDE, buffer, 128);
            return std::wstring(buffer);
        };
        // The short date ("M/d/yyyy", "dd.MM.yyyy"): the parts dd, MM and yyyy in its order, with its separators.
        const std::wstring date = info(LOCALE_SSHORTDATE);
        std::string format;
        for (std::size_t i = 0; i < date.size();) {
            const wchar_t c = date[i];
            std::size_t n = 1;
            while (i + n < date.size() && date[i + n] == c)
                ++n;
            if (c == L'd')
                format += "dd";
            else if (c == L'M')
                format += "MM";
            else if (c == L'y')
                format += "yyyy";
            else if (c == L'\'')
                ;  // (quotes)
            else
                format += narrow(date.substr(i, n));
            i += n;
        }
        if (format.find("dd") != std::string::npos && format.find("MM") != std::string::npos && format.find("yyyy") != std::string::npos)
            dateFormat.date = format;
        // The short time ("h:mm tt", "HH:mm", "tt h:mm").
        const std::wstring time = info(LOCALE_SSHORTTIME);
        const std::size_t word = time.find(L't');
        dateFormat.hour12 = word != std::wstring::npos && time.find(L'h') != std::wstring::npos;
        if (dateFormat.hour12) {
            dateFormat.am = narrow(info(LOCALE_S1159));
            dateFormat.pm = narrow(info(LOCALE_S2359));
            const std::size_t digits = time.find_first_of(L"hHm");
            dateFormat.wordFirst = word < digits;
            if (dateFormat.wordFirst) {
                std::size_t end = word;
                while (end < time.size() && time[end] == L't')
                    ++end;
                dateFormat.wordSpace = narrow(time.substr(end, digits - end));
            } else {
                const std::size_t last = time.find_last_of(L"hHm");
                dateFormat.wordSpace = narrow(time.substr(last + 1, word - last - 1));
            }
        }
    }

    RunLoop& runLoop() override { return loop_; }
    FontBackend& fonts() override { return fonts_; }

    std::shared_ptr<Image> decodeImage(const std::string& data) override
    {
        int w = 0, h = 0, frames = 1;
        std::vector<std::uint8_t> pixels;
        if (!decodePixels(data, w, h, frames, pixels))
            return nullptr;
        auto out = std::make_shared<WinImage>(w, h, std::move(pixels), std::make_shared<const std::string>(data));
        out->frames = frames;
        return out;
    }

    bool render(const DisplayList& list, int width, int height, float scale, Bitmap& out) override
    {
        if (width <= 0 || height <= 0)
            return false;
        Graphics& g = graphics();
        for (int attempt = 0; attempt < 2; ++attempt) {
            ComPtr<ID2D1DeviceContext> context = g.createContext();
            ComPtr<ID2D1Bitmap1> target;
            const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96,
                                                     D2D1_BITMAP_OPTIONS_TARGET, nullptr};
            if (!context || FAILED(context->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), nullptr, 0, properties, target.GetAddressOf())))
                return false;
            context->SetTarget(target.Get());
            context->BeginDraw();
            context->Clear(D2D1::ColorF(0, 0, 0, 0));
            context->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
            drawDisplayList(context.Get(), list, DrawOptions{});
            const HRESULT hr = context->EndDraw();
            if (hr == D2DERR_RECREATE_TARGET) {
                g.recover();
                continue;
            }
            if (FAILED(hr))
                return false;
            out.width = width;
            out.height = height;
            out.pixels.assign(std::size_t(width) * std::size_t(height) * 4, 0);
            if (!readPixels(context.Get(), target.Get(), 0, 0, UINT32(width), UINT32(height), out.pixels.data()))
                return false;
            // RGBA with straight alpha, as Bitmap has it.
            for (std::size_t i = 0; i < out.pixels.size(); i += 4) {
                std::uint8_t* p = &out.pixels[i];
                std::swap(p[0], p[2]);
                const unsigned a = p[3];
                if (a == 0 || a == 255)
                    continue;
                for (int k = 0; k < 3; ++k)
                    p[k] = std::uint8_t(std::min(255u, (p[k] * 255u + a / 2) / a));
            }
            return true;
        }
        return false;
    }

    bool renderInto(const DisplayList& list, std::uint8_t* pixels, int width, int height, std::size_t stride, float scale,
                    const std::vector<PixelRect>& rects) override
    {
        if (!pixels || width <= 0 || height <= 0 || scale <= 0 || stride < std::size_t(width) * 4)
            return false;
        // The parts go through a bitmap of the device in bands: a bitmap of the whole picture, and its copy that the
        // CPU can read, would hold twice the memory of the picture.
        const int band = std::clamp(kBandPixels / width, 1, height);
        const std::vector<PixelRect> whole{PixelRect{0, 0, width, height}};
        std::vector<DisplayItem> items;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureBand(UINT32(width), UINT32(band)))
                return false;
            HRESULT hr = S_OK;
            for (const PixelRect& r : rects.empty() ? whole : rects) {
                const int left = std::max(0, r.x), top = std::max(0, r.y), right = std::min(width, r.x + r.w), bottom = std::min(height, r.y + r.h);
                for (int y = top; y < bottom && left < right && SUCCEEDED(hr); y += band)
                    hr = drawBand(list, items, D2D1::RectU(UINT32(left), UINT32(y), UINT32(right), UINT32(std::min(bottom, y + band))), scale,
                                  pixels + std::size_t(y) * stride + std::size_t(left) * 4, stride);
            }
            if (SUCCEEDED(hr)) {
                lastRender_ = std::chrono::steady_clock::now();
                if (!bandTimer_)
                    bandTimer_ = loop_.addTimer(kBandIdle, [this] { releaseBand(); });
                return true;
            }
            bandContext_.Reset();
            if (hr != D2DERR_RECREATE_TARGET)
                return false;
            graphics().recover();
        }
        return false;
    }

    std::string genericFamily(std::string_view generic) override
    {
        if (generic == "serif")
            return "Times New Roman";
        if (generic == "monospace")
            return "Consolas";
        if (generic == "cursive")
            return "Comic Sans MS";
        if (generic == "fantasy")
            return "Impact";
        if (generic == "system-ui")
            return "system-ui";
        return "Arial";
    }

    // (The scroll bars of Windows take room, as in the browsers of the system.)
    bool scrollbarsAlwaysShow() override { return true; }

    std::unique_ptr<Canvas> createCanvas(int width, int height) override { return win::createCanvas(width, height); }
#if WEBKIT_WITH_WEB_AUDIO
    std::unique_ptr<AudioDevice> openAudio(double rate) override { return win::openAudio(rate); }
    std::shared_ptr<AudioSamples> decodeAudio(const std::string& bytes) override { return win::decodeAudio(bytes); }
#endif
#if WEBKIT_WITH_GEOLOCATION
    std::unique_ptr<Location> openLocation(bool precise, LocationSink sink) override { return win::openLocation(precise, std::move(sink)); }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    std::vector<CaptureDevice> captureDevices() override { return win::captureDevices(); }
    std::unique_ptr<Capture> openCamera(const std::string& id, int width, int height, double rate, VideoSink sink) override
    {
        return win::openCamera(id, width, height, rate, std::move(sink));
    }
    std::unique_ptr<Capture> openMicrophone(const std::string& id, SoundSink sink) override { return win::openMicrophone(id, std::move(sink)); }
    std::shared_ptr<Image> createImage(const VideoFrame& frame) override { return win::createImage(frame); }
#endif
#if WEBKIT_WITH_WEBRTC
    std::unique_ptr<VideoEncoder> createVideoEncoder(int width, int height, int bitsPerSecond) override { return win::createVideoEncoder(width, height, bitsPerSecond); }
    std::unique_ptr<VideoDecoder> createVideoDecoder() override { return win::createVideoDecoder(); }
    std::unique_ptr<SoundDecoder> createSoundDecoder() override { return win::createSoundDecoder(); }
#endif
#if WEBKIT_WITH_WEBGL
    std::shared_ptr<webgl::Renderer> createWebGL() override { return win::createWebGL(); }
#endif

    std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url, MediaFetch fetch) override
    {
        return win::createMediaPlayer(url, std::move(fetch), loop_);
    }
    std::string canPlayMedia(std::string_view type) override { return win::canPlayMedia(type); }
#if WEBKIT_WITH_MEDIA_SOURCE
    std::shared_ptr<MediaSource> createMediaSource(std::function<void()> changed) override { return win::createMediaSource(std::move(changed), loop_); }
    std::unique_ptr<MediaPlayer> createMediaPlayer(const std::shared_ptr<MediaSource>& source) override { return win::createMediaPlayer(source); }
    bool canPlayMediaSource(const std::string& type) override { return win::canPlayMediaSource(type); }
    void prepareMediaSource() override { win::prepareMediaSource(); }
#endif

    WinRunLoop& loop() { return loop_; }

private:
    static constexpr int kBandPixels = 1 << 20;  ///< the most pixels of a band of renderInto (4 MB, and 4 MB for its copy)

    static constexpr double kBandIdle = 2000;  ///< in ms

    /// A page that draws nothing for a time gives the bands back, and what the device keeps for the next bitmaps.
    void releaseBand()
    {
        bandTimer_ = 0;
        const double idle = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lastRender_).count();
        if (idle < kBandIdle) {
            bandTimer_ = loop_.addTimer(kBandIdle - idle, [this] { releaseBand(); });
            return;
        }
        bandContext_.Reset();
        band_.Reset();
        bandCopy_.Reset();
        ComPtr<IDXGIDevice3> device;
        if (Graphics& g = graphics(); g.d3d && SUCCEEDED(g.d3d.As(&device)))
            device->Trim();
    }

    bool ensureBand(UINT32 width, UINT32 height)
    {
        Graphics& g = graphics();
        if (bandContext_ && bandGeneration_ == g.generation && band_->GetPixelSize().width == width && band_->GetPixelSize().height == height)
            return true;
        bandContext_ = g.createContext();
        band_.Reset();
        bandCopy_.Reset();
        bandGeneration_ = g.generation;
        const D2D1_PIXEL_FORMAT format{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
        const D2D1_BITMAP_PROPERTIES1 target{format, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
        const D2D1_BITMAP_PROPERTIES1 copy{format, 96, 96, D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, nullptr};
        const D2D1_SIZE_U size = D2D1::SizeU(width, height);
        if (bandContext_ && SUCCEEDED(bandContext_->CreateBitmap(size, nullptr, 0, target, band_.GetAddressOf())) &&
            SUCCEEDED(bandContext_->CreateBitmap(size, nullptr, 0, copy, bandCopy_.GetAddressOf())))
            return true;
        bandContext_.Reset();
        return false;
    }

    /// Draws the part `r` of the picture (at most a band) and copies it to `out`.
    HRESULT drawBand(const DisplayList& list, std::vector<DisplayItem>& items, const D2D1_RECT_U& r, float scale, std::uint8_t* out, std::size_t stride)
    {
        const UINT32 w = r.right - r.left, h = r.bottom - r.top;
        ID2D1DeviceContext* context = bandContext_.Get();
        DrawOptions options;
        // (A page paints all of its picture, so the text is on opaque pixels.)
        options.clearType = true;
        options.clip = D2D1::RectF(0, 0, float(w), float(h));
        context->SetTarget(band_.Get());
        context->BeginDraw();
        context->SetTransform(D2D1::Matrix3x2F::Identity());
        context->PushAxisAlignedClip(options.clip, D2D1_ANTIALIAS_MODE_ALIASED);
        context->Clear(D2D1::ColorF(0, 0, 0, 0));
        context->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(-float(r.left), -float(r.top)));
        displayItemsIn(list, DamageRect{float(r.left) / scale, float(r.top) / scale, float(w) / scale, float(h) / scale}, items);
        drawDisplayItems(context, list, items, options);
        context->SetTransform(D2D1::Matrix3x2F::Identity());
        context->PopAxisAlignedClip();
        HRESULT hr = context->EndDraw();
        context->SetTarget(nullptr);
        const D2D1_POINT_2U at{0, 0};
        const D2D1_RECT_U from{0, 0, w, h};
        if (SUCCEEDED(hr))
            hr = bandCopy_->CopyFromBitmap(&at, band_.Get(), &from);
        D2D1_MAPPED_RECT mapped{};
        if (SUCCEEDED(hr))
            hr = bandCopy_->Map(D2D1_MAP_OPTIONS_READ, &mapped);
        if (FAILED(hr))
            return hr;
        for (UINT32 row = 0; row < h; ++row)
            std::memcpy(out + std::size_t(row) * stride, mapped.bits + std::size_t(row) * mapped.pitch, std::size_t(w) * 4);
        bandCopy_->Unmap();
        return S_OK;
    }

    std::chrono::steady_clock::time_point lastRender_;
    std::uint64_t bandTimer_ = 0;
    ComPtr<ID2D1DeviceContext> bandContext_;
    ComPtr<ID2D1Bitmap1> band_, bandCopy_;
    std::uint64_t bandGeneration_ = 0;
    WinRunLoop loop_;
    WinFonts fonts_;
};

}  // namespace

Platform& defaultPlatform()
{
    static WinPlatform* platform = new WinPlatform();
    return *platform;
}

bool win::runLoopBusy() { return static_cast<WinPlatform&>(defaultPlatform()).loop().busy(); }

}  // namespace webkit::platform
