// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the parts of the Windows platform share: the graphics devices of the process (Direct3D 11, Direct2D,
// DirectWrite, WIC), the fonts with their shaped lines, the images, and the drawing of a display list with Direct2D.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <d2d1_3.h>
#include <d3d11.h>
#include <dwrite_3.h>
#include <dxgi1_3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit::platform::win {

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------------------------- devices ---

/// The devices of the process. Direct2D resources (bitmaps, brushes) belong to `device`: all device contexts of the
/// process share them. When the GPU is lost (a driver update, a reset), recover() makes new devices and adds 1 to
/// `generation`; the objects that keep resources compare it with the generation they were made in.
struct Graphics
{
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> device;
    ComPtr<IDWriteFactory5> dwrite;
    ComPtr<IWICImagingFactory> wic;
    std::uint64_t generation = 1;
    bool hardware = false;  ///< false: WARP, the software rasterizer of Direct3D

    /// A new device context of `device` (96 DPI: its units are pixels).
    ComPtr<ID2D1DeviceContext> createContext();
    /// After D2DERR_RECREATE_TARGET or a lost DXGI device: new devices, and generation + 1.
    void recover();

private:
    friend Graphics& graphics();
    Graphics();
    void createDevices();
};

/// The devices of the process, made at the first call.
Graphics& graphics();

// --------------------------------------------------------------------------------------------- strings ---

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view utf16);

// ----------------------------------------------------------------------------------------------- fonts ---

/// A run of glyphs of one font face, as the layout of DirectWrite gave it; x and y are from the start of the line on
/// its baseline.
struct GlyphRun
{
    ComPtr<IDWriteFontFace> face;
    float size = 0;
    float x = 0, y = 0;
    UINT32 bidiLevel = 0;
    bool sideways = false;
    std::vector<UINT16> glyphs;
    std::vector<float> advances;
    std::vector<DWRITE_GLYPH_OFFSET> offsets;
    /// A color glyph (emoji) is layers of glyphs: drawn in place of the run when there are any.
    struct Layer
    {
        std::uint32_t run = 0;   ///< the index in `colorRuns` of the line
        bool textColor = false;  ///< the layer has the color of the text
        D2D1_COLOR_F color{};
    };
    std::uint32_t layerBegin = 0, layerCount = 0;  ///< in `Line::layers`
};

/// A shaped line of text: what Font::measure measures and what a Text item draws.
struct Line
{
    float width = 0;
    std::vector<GlyphRun> runs;
    std::vector<GlyphRun> colorRuns;  ///< the glyphs of the layers
    std::vector<GlyphRun::Layer> layers;
};

class WinFont final : public Font
{
public:
    /// `format`: the text format of the face (family, weight, style and size). `fallback`: the faces of the other
    /// unicode-range parts of a web font, then the system's (null: the system's). `axes`: the variations to set.
    WinFont(FontDescription d, ComPtr<IDWriteTextFormat> format, ComPtr<IDWriteFontFace> face, ComPtr<IDWriteFontFallback> fallback,
            std::vector<DWRITE_FONT_AXIS_VALUE> axes, bool opticalSize, float size);

    /// The line of the text, made once and kept: layout measures each word, each frame draws it again, and shaping
    /// costs much more than drawing. Null for a font without size.
    std::shared_ptr<const Line> line(std::string_view utf8, float letterSpacing);

    float measure(std::string_view utf8) override;
    std::size_t offsetForX(std::string_view utf8, float x) override;

private:
    ComPtr<IDWriteTextLayout> layout(const std::wstring& text, float letterSpacing);
    std::shared_ptr<Line> makeLine(std::string_view utf8, float letterSpacing);

    ComPtr<IDWriteTextFormat> format_;
    ComPtr<IDWriteFontFallback> fallback_;
    ComPtr<IDWriteTypography> typography_;
    std::vector<DWRITE_FONT_AXIS_VALUE> axes_;
    bool opticalSize_ = true;
    float size_ = 0;
    static constexpr std::size_t kMaxLines = 4096;  ///< then the font starts again with none
    std::mutex linesMutex_;
    std::unordered_map<std::string, std::shared_ptr<const Line>> lines_;  ///< by the letter spacing and the text
};

// ---------------------------------------------------------------------------------------------- images ---

/// An image: premultiplied BGRA pixels on the GPU. A decoded file keeps its bytes, to make the bitmap again when the
/// GPU was lost; a picture of a canvas or a video frame does not.
class WinImage final : public Image
{
public:
    /// The decoded pixels (premultiplied BGRA, rows of width * 4 bytes). `file`: the encoded file, or null.
    WinImage(int w, int h, std::vector<std::uint8_t> pixels, std::shared_ptr<const std::string> file);
    /// A bitmap of the device as it is now (a canvas or a video frame).
    WinImage(int w, int h, ComPtr<ID2D1Bitmap1> bitmap);

    /// The bitmap on the GPU (made at the first use, and again after a loss of the device). Null when it cannot be.
    ID2D1Bitmap1* bitmap();
    /// The image at w x h device pixels: a page draws its images at the same size frame after frame, and to scale an
    /// image with good quality costs much more than to copy it. Null when the copy would be too large (draw the image
    /// itself then).
    ID2D1Bitmap1* scaled(UINT32 w, UINT32 h);
    bool straightPixels(std::vector<std::uint8_t>& rgba) const override;

private:
    static constexpr std::size_t kMaxScaledPixels = 4u * 1024 * 1024;
    std::vector<std::uint8_t> pixels_;  ///< until the bitmap is made
    std::shared_ptr<const std::string> file_;
    ComPtr<ID2D1Bitmap1> bitmap_, scaled_;
    std::uint64_t generation_ = 0;
};

/// Decodes an image file with WIC into premultiplied BGRA, or with `straight` into RGBA with the colors as they are.
/// False when it is not an image WIC can read.
bool decodePixels(const std::string& data, int& width, int& height, int& frames, std::vector<std::uint8_t>& pixels, bool straight = false);

// --------------------------------------------------------------------------------------------- drawing ---

/// How a display list is drawn.
struct DrawOptions
{
    bool clearType = false;  ///< the target is opaque: text may use ClearType (else grayscale)
    /// The pixels of the target that the drawing can change (the clip the caller set); empty: all of the target.
    /// Masks and filters make pictures of that size at most.
    D2D1_RECT_F clip{0, 0, 0, 0};
};

/// Draws `list` with `context` (between its BeginDraw and EndDraw). The transform of the context maps the px of the
/// list to its pixels.
void drawDisplayList(ID2D1DeviceContext* context, const DisplayList& list, const DrawOptions& options);
/// The same for a part of the list: `items` are from displayItemsIn(list, ...), and the clip of the context is that part.
void drawDisplayItems(ID2D1DeviceContext* context, const DisplayList& list, const std::vector<DisplayItem>& items, const DrawOptions& options);

/// Copies the pixels of a bitmap of the device to memory: premultiplied BGRA, rows of w * 4 bytes.
bool readPixels(ID2D1DeviceContext* context, ID2D1Bitmap1* bitmap, UINT32 x, UINT32 y, UINT32 w, UINT32 h, std::uint8_t* bgra);

/// The Windows canvas (canvas_windows.cpp).
std::unique_ptr<Canvas> createCanvas(int width, int height);
#if WEBKIT_WITH_WEBGL
/// WebGL (webgl_windows.cpp).
std::shared_ptr<webgl::Renderer> createWebGL();
#endif

#if WEBKIT_WITH_GEOLOCATION
/// The place of the computer (location_windows.cpp).
std::unique_ptr<Location> openLocation(bool precise, LocationSink sink);
#endif

#if WEBKIT_WITH_MEDIA_CAPTURE
/// Cameras and microphones (capture_windows.cpp): the functions of Platform with these names.
std::vector<CaptureDevice> captureDevices();
std::unique_ptr<Capture> openCamera(const std::string& id, int width, int height, double rate, VideoSink sink);
std::unique_ptr<Capture> openMicrophone(const std::string& id, SoundSink sink);
std::shared_ptr<Image> createImage(const VideoFrame& frame);
#endif
#if WEBKIT_WITH_WEBRTC
/// The codecs of peer connections (codec_windows.cpp).
std::unique_ptr<VideoEncoder> createVideoEncoder(int width, int height, int bitsPerSecond);
std::unique_ptr<VideoDecoder> createVideoDecoder();
std::unique_ptr<SoundDecoder> createSoundDecoder();
#endif

#if WEBKIT_WITH_WEB_AUDIO
/// Sound for Web Audio (audio_windows.cpp): Platform::openAudio and Platform::decodeAudio.
std::unique_ptr<AudioDevice> openAudio(double rate);
std::shared_ptr<AudioSamples> decodeAudio(const std::string& bytes);
#endif

/// Video and audio (media_windows.cpp): Platform::createMediaPlayer and Platform::canPlayMedia.
std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url, MediaFetch fetch, RunLoop& loop);
std::string canPlayMedia(std::string_view type);
#if WEBKIT_WITH_MEDIA_SOURCE
std::shared_ptr<MediaSource> createMediaSource(std::function<void()> changed, RunLoop& loop);
std::unique_ptr<MediaPlayer> createMediaPlayer(const std::shared_ptr<MediaSource>& source);
bool canPlayMediaSource(const std::string& type);
void prepareMediaSource();
#endif

/// The main thread runs a task or a timer of the run loop now.
bool runLoopBusy();

}  // namespace webkit::platform::win
