// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the engine needs from the system: a run loop on the main thread, fonts (metrics and widths), image decoding,
// and the drawing of a display list. A port implements Platform; the headless platform serves the tests and the ports
// that are not written yet (Linux, Windows). See docs/porting.md.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace webkit {
struct DisplayList;
}

namespace webkit::platform {

// ------------------------------------------------------------------------------------------------ run loop ---

class RunLoop
{
public:
    virtual ~RunLoop() = default;
    /// Run `task` on the main thread soon. Callable from any thread.
    virtual void post(std::function<void()> task) = 0;
    /// Run `task` on the main thread after `milliseconds`. Main thread only. Returns an id for cancelTimer.
    virtual std::uint64_t addTimer(double milliseconds, std::function<void()> task) = 0;
    virtual void cancelTimer(std::uint64_t id) = 0;
    /// Run until stop() (headless and tests; an application's own loop runs the others).
    virtual void run() = 0;
    virtual void stop() = 0;
};

// --------------------------------------------------------------------------------------------------- fonts ---

struct FontDescription
{
    std::string family;  ///< the font-family list as CSS gives it ("Helvetica Neue", Arial, sans-serif)
    float size = 16;
    int weight = 400;
    bool italic = false;
    bool operator==(const FontDescription& o) const
    {
        return family == o.family && size == o.size && weight == o.weight && italic == o.italic;
    }
};

struct FontMetrics
{
    float ascent = 0;
    float descent = 0;  ///< positive
    float lineGap = 0;
    float xHeight = 0;
    float spaceWidth = 0;
    float lineSpacing() const { return ascent + descent + lineGap; }
};

class Font
{
public:
    explicit Font(FontDescription d) : description(std::move(d)) {}
    virtual ~Font() = default;
    const FontDescription description;
    FontMetrics metrics;
    /// The advance of UTF-8 text in px. The engine caches the results of words.
    virtual float measure(std::string_view utf8) = 0;
    /// The byte offset in `utf8` that is nearest to `x` (for the caret and selection).
    virtual std::size_t offsetForX(std::string_view utf8, float x);
};

class FontBackend
{
public:
    virtual ~FontBackend() = default;
    /// A font for the description; the backend keeps it (the engine does not delete it).
    virtual Font* font(const FontDescription& description) = 0;
    /// A web font (@font-face) from its file. False when the data is not a font the system can read.
    virtual bool registerFont(const std::string& family, int weight, bool italic, const std::string& data) = 0;
};

// -------------------------------------------------------------------------------------------------- images ---

class Image
{
public:
    virtual ~Image() = default;
    int width = 0;
    int height = 0;
    /// The number of frames (animated images draw the first one).
    int frames = 1;
};

// ------------------------------------------------------------------------------------------------- drawing ---

/// Pixels in RGBA order, rows from the top, without padding.
struct Bitmap
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

// ------------------------------------------------------------------------------------------------ platform ---

class Platform
{
public:
    virtual ~Platform() = default;
    virtual RunLoop& runLoop() = 0;
    virtual FontBackend& fonts() = 0;
    /// Decode an image file (PNG, JPEG, GIF, WebP, SVG where the system can). Null when it cannot.
    virtual std::shared_ptr<Image> decodeImage(const std::string& data) = 0;
    /// Draw a display list into a bitmap (snapshots). `scale`: device pixels per CSS px.
    virtual bool render(const DisplayList& list, int width, int height, float scale, Bitmap& out) = 0;
    /// The default fonts of the generic families.
    virtual std::string genericFamily(std::string_view generic) = 0;
};

/// The platform of this build (macOS: CoreText, ImageIO, CoreGraphics; elsewhere the headless one for now).
Platform& defaultPlatform();
/// The headless platform: fonts with fixed metrics, no images, an in-process run loop.
Platform& headlessPlatform();

}  // namespace webkit::platform
