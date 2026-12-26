// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the engine needs from the system: a run loop on the main thread, fonts (metrics and widths), image decoding,
// and the drawing of a display list. A port implements Platform; the headless platform serves the tests and the ports
// that are not written yet (Linux, Windows). See docs/porting.md.
#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace webkit {
struct DisplayList;
#if WEBKIT_WITH_WEBGL
namespace webgl {
class Renderer;
}
#endif
}  // namespace webkit

#if WEBKIT_WITH_GEOLOCATION
namespace webkit {
/// A place on the earth. NaN: not known.
struct GeoPosition
{
    double latitude = 0, longitude = 0;  ///< in degrees
    double accuracy = 0;                 ///< in meters, as all below
    double altitude = std::numeric_limits<double>::quiet_NaN(), altitudeAccuracy = std::numeric_limits<double>::quiet_NaN();
    double heading = std::numeric_limits<double>::quiet_NaN();  ///< degrees from north, clockwise
    double speed = std::numeric_limits<double>::quiet_NaN();    ///< meters in a second
    double time = 0;                                            ///< milliseconds since 1970
};
}  // namespace webkit
#endif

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
    std::string features;  ///< OpenType features as "tag=value,tag=value" (font-feature-settings); empty: the defaults
    bool operator==(const FontDescription& o) const
    {
        return family == o.family && size == o.size && weight == o.weight && italic == o.italic && features == o.features;
    }
};

struct FontMetrics
{
    float ascent = 0;
    float descent = 0;  ///< positive
    float lineGap = 0;
    float xHeight = 0;
    float capHeight = 0;
    float spaceWidth = 0;
    float avgCharWidth = 0;  ///< the width of one character of a text field (size, cols)
    float maxCharWidth = 0;  ///< the widest glyph, where a text field adds it to its width; 0: it does not
    float lineSpacing() const { return ascent + descent + lineGap; }
};

class Font
{
public:
    explicit Font(FontDescription d) : description(std::move(d)) {}
    virtual ~Font() = default;
    const FontDescription description;
    FontMetrics metrics;
    /// The advance of UTF-8 text in px. The engine caches the results of words of 64 bytes or less; a backend that
    /// keeps the shaped text (for this call and for the drawing of Text items) makes layout and drawing faster.
    virtual float measure(std::string_view utf8) = 0;
    /// The byte offset in `utf8` that is nearest to `x` (for the caret and selection).
    virtual std::size_t offsetForX(std::string_view utf8, float x);
    /// For the engine: this font at 70% of its size, which draws the lowercase letters of font-variant: small-caps.
    Font* smallCaps = nullptr;
};

class FontBackend
{
public:
    virtual ~FontBackend() = default;
    /// A font for the description; the backend keeps it (the engine does not delete it).
    virtual Font* font(const FontDescription& description) = 0;
    /// A web font (@font-face) from its file, for the characters in `ranges` (first and last; empty for all). False when
    /// the data is not a font the system can read. A variable font has each weight from `weight` to `weightMax` (0: it
    /// has the one weight; -1: the weights of its own weight axis, when it has one). `sizeAdjust` scales its glyphs and metrics (size-adjust).
    virtual bool registerFont(const std::string& family, int weight, bool italic, const std::string& data,
                              const std::vector<std::pair<char32_t, char32_t>>& ranges, int weightMax = 0,
                              float sizeAdjust = 1) = 0;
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
    /// A frame of a video: the next paint has another image (do not keep a scaled copy).
    bool transient = false;
    /// The pixels of the file as R, G, B, A without the alpha in the colors, rows from the top. False: the image has no
    /// file, or it cannot say (draw it into a canvas then, where colors with an alpha of 0 are lost).
    virtual bool straightPixels(std::vector<std::uint8_t>& rgba) const
    {
        (void)rgba;
        return false;
    }
};

// --------------------------------------------------------------------------------------------------- media ---

/// What a media player knows now.
struct MediaState
{
    bool ready = false;   ///< the duration and the size are known, and the player can play
    bool failed = false;  ///< the file cannot load or is of no kind the system plays
    bool ended = false;   ///< the play reached the end (until the next seek)
    bool stalled = false; ///< the play waits for data
    double duration = 0;  ///< in seconds; infinite for a live stream
    double time = 0;      ///< in seconds
    double buffered = 0;  ///< the end of the loaded range that holds `time`, in seconds
    int width = 0;        ///< of the video, in px; 0 for audio
    int height = 0;
#if WEBKIT_WITH_MEDIA_SOURCE
    // Only for a player of a MediaSource.
    int readyState = 0;   ///< HAVE_NOTHING 0 ... HAVE_ENOUGH_DATA 4
    bool seeking = false; ///< the player waits for the data of the new time
    std::vector<std::pair<double, double>> ranges;  ///< what is loaded
#endif
};

#if WEBKIT_WITH_MEDIA_SOURCE
/// The source of a player whose bytes the page gives (Media Source Extensions). A buffer has a number, from addBuffer.
class MediaSource
{
public:
    struct Buffer
    {
        bool updating = false;
        bool failed = false;  ///< the last append had bytes that are not valid
        std::vector<std::pair<double, double>> ranges;
    };
    virtual ~MediaSource() = default;
    virtual int readyState() = 0;  ///< 0: closed, 1: open, 2: ended
    virtual double duration() = 0;
    virtual bool setDuration(double seconds) = 0;
    /// `error`: 0 none, 1 network, 2 decode.
    virtual bool endOfStream(int error) = 0;
    virtual int addBuffer(const std::string& type) = 0;  ///< -1: no more buffers, or not this type
    virtual void removeBuffer(int buffer) = 0;
    /// Append and remove go on after the call: Buffer::updating until then. False: refused (the buffer is full).
    virtual bool append(int buffer, std::string bytes) = 0;
    virtual bool remove(int buffer, double start, double end) = 0;
    virtual void abort(int buffer) = 0;
    /// The offset of the times, the window of what an append keeps, and whether the appends follow each other.
    virtual void place(int buffer, double offset, double windowStart, double windowEnd, bool sequence) = 0;
    virtual Buffer buffer(int buffer) = 0;
};
#endif

/// Bytes of a media file from the engine's loader.
struct MediaBytes
{
    bool ok = false;         ///< false: a network error, a blocked request, or an HTTP error
    std::string mimeType;    ///< of the response
    std::uint64_t total = 0; ///< the size of the whole file
    bool ranges = false;     ///< the server gives byte ranges
    std::string bytes;       ///< from the start of the asked range
};
/// Load the bytes `from` to `to` (both included) of the file. `done` runs on the main thread.
using MediaFetch = std::function<void(std::uint64_t from, std::uint64_t to, std::function<void(MediaBytes&&)> done)>;

/// A video or an audio file that the system plays: it loads the file, and plays the sound. The engine asks for the
/// state and the picture (it does not get calls from the player).
class MediaPlayer
{
public:
    virtual ~MediaPlayer() = default;
    virtual MediaState state() = 0;
    virtual void play() = 0;
    virtual void pause() = 0;
    virtual void seek(double seconds) = 0;
    virtual void setVolume(float volume, bool muted) = 0;
    virtual void setRate(double rate) = 0;
    /// The picture of the video for the time now. The same image as long as the frame is the same; null before the
    /// first frame.
    virtual std::shared_ptr<Image> frame() = 0;
};

#if WEBKIT_WITH_WEB_AUDIO
/// Sound in the memory: one list of samples from -1 to 1 for each channel.
struct AudioSamples
{
    double rate = 48000;
    std::vector<std::vector<float>> channels;
    std::size_t frames() const { return channels.empty() ? 0 : channels[0].size(); }
};

/// The output of the system for sound. One thread uses it.
class AudioDevice
{
public:
    virtual ~AudioDevice() = default;
    /// Waits until the device takes more frames, for at most 100 ms. Their number, or -1 when the device is gone.
    virtual int wait() = 0;
    virtual void write(const float* stereo, int frames) = 0;
};
#endif

#if WEBKIT_WITH_MEDIA_CAPTURE
/// A picture of a camera or of a peer, as NV12: `height` rows of Y, then half as many rows of U and V pairs (BT.601, Y from
/// 16 to 235). The width and the height are even.
struct VideoFrame
{
    int width = 0, height = 0;
    std::vector<std::uint8_t> data;
};
struct CaptureDevice
{
    bool video = false;  ///< false: a microphone
    std::string id, name;
};
/// A camera or a microphone that runs, until the object goes. It calls its functions on a thread of its own.
class Capture
{
public:
    virtual ~Capture() = default;
};
using VideoSink = std::function<void(std::shared_ptr<const VideoFrame>)>;  ///< null: the device is gone
using SoundSink = std::function<void(const float* stereo, int frames)>;    ///< 48000 frames in a second; null: the device is gone
#endif

#if WEBKIT_WITH_GEOLOCATION
/// The places of the computer, until the object goes.
class Location
{
public:
    virtual ~Location() = default;
};
using LocationSink = std::function<void(const GeoPosition*)>;  ///< on any thread; null: the place is not known now
#endif

#if WEBKIT_WITH_WEBRTC
// The codecs of peer connections. One thread uses each.
/// H.264, constrained baseline, one picture at a time: `out` gets the units with start codes (empty: this picture has none).
class VideoEncoder
{
public:
    virtual ~VideoEncoder() = default;
    virtual void setBitrate(int bitsPerSecond) = 0;
    virtual bool encode(const VideoFrame& frame, bool key, double seconds, std::string& out) = 0;
};
class VideoDecoder
{
public:
    virtual ~VideoDecoder() = default;
    /// One picture of H.264 with start codes. False: the decoder needs a key picture.
    virtual bool decode(const std::string& picture, double seconds, const VideoSink& sink) = 0;
};
/// Opus: the samples of a packet, stereo with 48000 frames in a second.
class SoundDecoder
{
public:
    virtual ~SoundDecoder() = default;
    virtual bool decode(const std::string& packet, std::vector<float>& stereo) = 0;
};
#endif

// ------------------------------------------------------------------------------------------------- drawing ---

/// Pixels in RGBA order, rows from the top, without padding.
struct Bitmap
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

/// A rectangle of device pixels, from the top left.
struct PixelRect
{
    int x = 0, y = 0, w = 0, h = 0;
};

// -------------------------------------------------------------------------------------------------- canvas ---

/// A 2D transform: x' = a x + c y + e, y' = b x + d y + f.
struct Matrix2D
{
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
};

struct CanvasColor
{
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
};

/// A path: verbs, and their points in order (Move and Line take 2 numbers, Quad 4, Cubic 6, Close none).
struct CanvasPath
{
    enum Verb : std::uint8_t { Move, Line, Quad, Cubic, Close };
    std::vector<std::uint8_t> verbs;
    std::vector<float> points;
};

/// What a fill or a stroke paints with.
struct CanvasPaint
{
    enum class Kind : std::uint8_t { Color, Linear, Radial, Pattern };
    Kind kind = Kind::Color;
    CanvasColor color;
    float x0 = 0, y0 = 0, r0 = 0, x1 = 0, y1 = 0, r1 = 0;  ///< Linear: from x0, y0 to x1, y1. Radial: circle 0 to circle 1.
    std::vector<float> offsets;                          ///< the gradient's stops, in order
    std::vector<CanvasColor> colors;
    std::shared_ptr<Image> image;                        ///< Pattern
    bool repeatX = true, repeatY = true;
};

/// The composite operations, in the order of CanvasState::composite.
inline constexpr const char* kCanvasComposites[] = {
    "source-over", "source-in", "source-out", "source-atop", "destination-over", "destination-in", "destination-out",
    "destination-atop", "lighter", "copy", "xor", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge",
    "color-burn", "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity"};

/// What each drawing takes from the 2D context besides its paint.
struct CanvasState
{
    Matrix2D transform;
    float alpha = 1;
    std::uint8_t composite = 0;  ///< an index into kCanvasComposites
    CanvasColor shadowColor{0, 0, 0, 0};
    float shadowBlur = 0, shadowX = 0, shadowY = 0;  ///< the offset is in canvas pixels, not transformed
    bool smoothing = true;                           ///< image smoothing
};

struct CanvasStroke
{
    float width = 1;
    std::uint8_t cap = 0;   ///< butt, round, square
    std::uint8_t join = 0;  ///< miter, round, bevel
    float miterLimit = 10;
    std::vector<float> dash;
    float dashOffset = 0;
};

/// The pixels of a <canvas> (RGBA, width x height) and the drawing on them. The paths and positions are in the units
/// of the state's transform.
class Canvas
{
public:
    virtual ~Canvas() = default;
    int width = 0;
    int height = 0;
    virtual void fill(const CanvasPath& path, bool evenOdd, const CanvasPaint& paint, const CanvasState& state) = 0;
    virtual void stroke(const CanvasPath& path, const CanvasStroke& stroke, const CanvasPaint& paint, const CanvasState& state) = 0;
    /// Transparent black in the rectangle, inside the clip.
    virtual void clear(float x, float y, float w, float h, const Matrix2D& transform) = 0;
    /// Narrows the clip to the path until the restore of the current save.
    virtual void clip(const CanvasPath& path, bool evenOdd, const Matrix2D& transform) = 0;
    virtual void save() = 0;
    virtual void restore() = 0;
    /// Text whose baseline starts at x, y: filled, or stroked when `stroke` is given.
    virtual void text(std::string_view utf8, Font& font, float x, float y, const CanvasStroke* stroke, const CanvasPaint& paint,
                      const CanvasState& state) = 0;
    /// The part sx, sy, sw, sh of the image (in its pixels) into the rectangle dx, dy, dw, dh.
    virtual void image(const Image& image, float sx, float sy, float sw, float sh, float dx, float dy, float dw, float dh,
                       const CanvasState& state) = 0;
    /// RGBA without premultiplied alpha, rows from the top. What is outside the canvas reads as transparent black.
    virtual void read(int x, int y, int w, int h, std::uint8_t* rgba) = 0;
    /// Puts pixels in place, without the clip, the transform or the composite operation.
    virtual void write(int x, int y, int w, int h, const std::uint8_t* rgba) = 0;
    /// The pixels as they are now, as an image: to paint the canvas, or to draw it into a canvas.
    virtual std::shared_ptr<Image> snapshot() = 0;
};

// ------------------------------------------------------------------------------------------------ platform ---

/// How a date or time field shows its value: the formats of the user's region.
struct DateFormat
{
    std::string date = "MM/dd/yyyy";  ///< the parts dd, MM and yyyy in their order, with the characters between them
    bool hour12 = true;               ///< the time has 12 hours with AM and PM; false: 24 hours
    std::string am = "AM", pm = "PM"; ///< the words for the two halves of the day
    bool wordFirst = false;           ///< that word is before the hours (Korean); false: after the minutes
    std::string wordSpace = "\xE2\x80\xAF";  ///< between that word and the time (a narrow no-break space)
    bool comma = true;                ///< a date and a time have ", " between them; false: a space
};

class Platform
{
public:
    virtual ~Platform() = default;
    virtual RunLoop& runLoop() = 0;
    virtual FontBackend& fonts() = 0;
    /// Decode an image file (PNG, JPEG, GIF, WebP, SVG where the system can). Null when it cannot.
    virtual std::shared_ptr<Image> decodeImage(const std::string& data) = 0;
    /// Draw a display list into a bitmap (snapshots). `scale`: device pixels per CSS px. A view draws the list into
    /// its window directly: the copy to the bitmap costs more than the drawing of most frames.
    virtual bool render(const DisplayList& list, int width, int height, float scale, Bitmap& out) = 0;
    /// Draw the parts `rects` of a display list into `pixels`, which the caller owns: `height` rows of `stride` bytes,
    /// each pixel premultiplied B, G, R, A in memory (the format of a view). No rects: all of it. Each part is cleared
    /// first. For a process that draws into shared memory (a content process of a browser). False when the platform
    /// cannot draw.
    virtual bool renderInto(const DisplayList& list, std::uint8_t* pixels, int width, int height, std::size_t stride, float scale,
                            const std::vector<PixelRect>& rects)
    {
        return false;
    }
    /// The default fonts of the generic families.
    virtual std::string genericFamily(std::string_view generic) = 0;
    /// The system shows scroll bars at all times, not only during a scroll.
    virtual bool scrollbarsAlwaysShow() { return false; }
    /// The formats of date and time fields (the default: those of the United States). A platform sets it from the
    /// user's region.
    DateFormat dateFormat;
    /// A player for the video or audio file at `url` (http, https or file), paused at the start. The engine loads the
    /// bytes of an http or https file: the player calls `fetch` for each range that it needs (the loader's rules apply).
    /// Null when the platform plays no media.
    virtual std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url, MediaFetch fetch)
    {
        (void)url;
        (void)fetch;
        return nullptr;
    }
#if WEBKIT_WITH_MEDIA_SOURCE
    /// A source for a player; `changed` runs on the main thread when the state of it or of a buffer changed. Null: the
    /// platform has none.
    virtual std::shared_ptr<MediaSource> createMediaSource(std::function<void()> changed)
    {
        (void)changed;
        return nullptr;
    }
    virtual std::unique_ptr<MediaPlayer> createMediaPlayer(const std::shared_ptr<MediaSource>& source)
    {
        (void)source;
        return nullptr;
    }
    virtual bool canPlayMediaSource(const std::string& type)
    {
        (void)type;
        return false;
    }
    /// A script that will probably ask canPlayMediaSource() is about to compile: the platform can do slow work for the
    /// answers on another thread.
    virtual void prepareMediaSource() {}
#endif
    /// Can the platform play a file of this MIME type (with its codecs parameter)? "", "maybe" or "probably".
    virtual std::string canPlayMedia(std::string_view type)
    {
        (void)type;
        return {};
    }
    /// The pixels of a 2D canvas, transparent black. Null when the platform cannot draw or the size is too large.
    virtual std::unique_ptr<Canvas> createCanvas(int width, int height)
    {
        (void)width;
        (void)height;
        return nullptr;
    }
#if WEBKIT_WITH_WEB_AUDIO
    /// The output for sound at `rate` frames in a second; null when there is none. Any thread calls it.
    virtual std::unique_ptr<AudioDevice> openAudio(double rate) { return nullptr; }
    /// The sound of a file (MP3, AAC, ...); null when the system cannot read it. Any thread calls it.
    virtual std::shared_ptr<AudioSamples> decodeAudio(const std::string& bytes) { return nullptr; }
#endif
#if WEBKIT_WITH_GEOLOCATION
    /// Tells the places of the computer until the object goes; null: there is none.
    virtual std::unique_ptr<Location> openLocation(bool precise, LocationSink sink) { return nullptr; }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    // Cameras and microphones. Any thread calls these. An empty id: the device that the user prefers. Null: it does not open.
    virtual std::vector<CaptureDevice> captureDevices() { return {}; }
    /// The camera gives the size that is the nearest to the wish.
    virtual std::unique_ptr<Capture> openCamera(const std::string& id, int width, int height, double rate, VideoSink sink) { return nullptr; }
    virtual std::unique_ptr<Capture> openMicrophone(const std::string& id, SoundSink sink) { return nullptr; }
    virtual std::shared_ptr<Image> createImage(const VideoFrame& frame) { return nullptr; }
#endif
#if WEBKIT_WITH_WEBRTC
    // The codecs; null: the system has none. Any thread calls these.
    virtual std::unique_ptr<VideoEncoder> createVideoEncoder(int width, int height, int bitsPerSecond) { return nullptr; }
    virtual std::unique_ptr<VideoDecoder> createVideoDecoder() { return nullptr; }
    virtual std::unique_ptr<SoundDecoder> createSoundDecoder() { return nullptr; }
#endif
#if WEBKIT_WITH_WEBGL
    /// What draws for a WebGL context (webgl/renderer.hpp). Null: the platform has none, and pages get no context.
    virtual std::shared_ptr<webgl::Renderer> createWebGL() { return nullptr; }
#endif
};

/// The platform of this build (macOS: CoreText, ImageIO, CoreGraphics; elsewhere the headless one for now).
Platform& defaultPlatform();
/// The headless platform: fonts with fixed metrics, no images, an in-process run loop.
Platform& headlessPlatform();

}  // namespace webkit::platform
