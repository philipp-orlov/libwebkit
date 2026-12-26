// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/fingerprint.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>

#include "base/string.hpp"

namespace webkit {

namespace {

/// The system fonts that every macOS version has, and the generic families.
bool commonFamily(const std::string& name)
{
    static const std::set<std::string> kCommon = {
        "helvetica", "helvetica neue", "arial", "times", "times new roman", "courier", "courier new", "georgia", "verdana",
        "menlo", "monaco", "serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "ui-serif",
        "ui-sans-serif", "ui-monospace", "ui-rounded", "math", "emoji", "fangsong", "-apple-system", "blinkmacsystemfont"};
    return kCommon.count(name) != 0;
}

class StrictFonts final : public platform::FontBackend
{
public:
    explicit StrictFonts(platform::FontBackend& base) : base_(base) {}

    platform::Font* font(const platform::FontDescription& description) override
    {
        platform::FontDescription d = description;
        d.family = commonFontFamilies(d.family, &StrictFonts::isWebFont, this);
        return base_.font(d);
    }
    bool registerFont(const std::string& family, int weight, bool italic, const std::string& data,
                      const std::vector<std::pair<char32_t, char32_t>>& ranges, int weightMax, float sizeAdjust) override
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            webFonts_.insert(asciiLower(family));
        }
        return base_.registerFont(family, weight, italic, data, ranges, weightMax, sizeAdjust);
    }

private:
    static bool isWebFont(const std::string& name, void* data)
    {
        auto* self = static_cast<StrictFonts*>(data);
        std::lock_guard<std::mutex> lock(self->mutex_);
        return self->webFonts_.count(name) != 0;
    }
    platform::FontBackend& base_;
    std::mutex mutex_;
    std::set<std::string> webFonts_;
};

class StrictPlatform final : public platform::Platform
{
public:
    explicit StrictPlatform(platform::Platform& base) : base_(base), fonts_(base.fonts()) { dateFormat = base.dateFormat; }
    platform::RunLoop& runLoop() override { return base_.runLoop(); }
    platform::FontBackend& fonts() override { return fonts_; }
#if WEBKIT_WITH_WEB_AUDIO
    std::unique_ptr<platform::AudioDevice> openAudio(double rate) override { return base_.openAudio(rate); }
    std::shared_ptr<platform::AudioSamples> decodeAudio(const std::string& bytes) override { return base_.decodeAudio(bytes); }
#endif
    std::shared_ptr<platform::Image> decodeImage(const std::string& data) override { return base_.decodeImage(data); }
    bool render(const DisplayList& list, int width, int height, float scale, platform::Bitmap& out) override
    {
        return base_.render(list, width, height, scale, out);
    }
    bool renderInto(const DisplayList& list, std::uint8_t* pixels, int width, int height, std::size_t stride, float scale,
                    const std::vector<platform::PixelRect>& rects) override
    {
        return base_.renderInto(list, pixels, width, height, stride, scale, rects);
    }
    std::string genericFamily(std::string_view generic) override { return base_.genericFamily(generic); }
    bool scrollbarsAlwaysShow() override { return base_.scrollbarsAlwaysShow(); }
    std::unique_ptr<platform::MediaPlayer> createMediaPlayer(const std::string& url, platform::MediaFetch fetch) override
    {
        return base_.createMediaPlayer(url, std::move(fetch));
    }
    std::string canPlayMedia(std::string_view type) override { return base_.canPlayMedia(type); }
#if WEBKIT_WITH_MEDIA_SOURCE
    std::shared_ptr<platform::MediaSource> createMediaSource(std::function<void()> changed) override { return base_.createMediaSource(std::move(changed)); }
    std::unique_ptr<platform::MediaPlayer> createMediaPlayer(const std::shared_ptr<platform::MediaSource>& source) override { return base_.createMediaPlayer(source); }
    bool canPlayMediaSource(const std::string& type) override { return base_.canPlayMediaSource(type); }
    void prepareMediaSource() override { base_.prepareMediaSource(); }
#endif
#if WEBKIT_WITH_GEOLOCATION
    std::unique_ptr<platform::Location> openLocation(bool precise, platform::LocationSink sink) override { return base_.openLocation(precise, std::move(sink)); }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    std::vector<platform::CaptureDevice> captureDevices() override { return base_.captureDevices(); }
    std::unique_ptr<platform::Capture> openCamera(const std::string& id, int width, int height, double rate, platform::VideoSink sink) override
    {
        return base_.openCamera(id, width, height, rate, std::move(sink));
    }
    std::unique_ptr<platform::Capture> openMicrophone(const std::string& id, platform::SoundSink sink) override { return base_.openMicrophone(id, std::move(sink)); }
    std::shared_ptr<platform::Image> createImage(const platform::VideoFrame& frame) override { return base_.createImage(frame); }
#endif
#if WEBKIT_WITH_WEBRTC
    std::unique_ptr<platform::VideoEncoder> createVideoEncoder(int width, int height, int bitsPerSecond) override
    {
        return base_.createVideoEncoder(width, height, bitsPerSecond);
    }
    std::unique_ptr<platform::VideoDecoder> createVideoDecoder() override { return base_.createVideoDecoder(); }
    std::unique_ptr<platform::SoundDecoder> createSoundDecoder() override { return base_.createSoundDecoder(); }
#endif
    std::unique_ptr<platform::Canvas> createCanvas(int width, int height) override { return base_.createCanvas(width, height); }
#if WEBKIT_WITH_WEBGL
    std::shared_ptr<webgl::Renderer> createWebGL() override { return base_.createWebGL(); }
#endif

private:
    platform::Platform& base_;
    StrictFonts fonts_;
};

std::uint64_t mix(std::uint64_t z)
{
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

}  // namespace

platform::Platform& strictPlatform(platform::Platform& base)
{
    static std::mutex mutex;
    static std::map<platform::Platform*, std::unique_ptr<StrictPlatform>> made;
    std::lock_guard<std::mutex> lock(mutex);
    auto& p = made[&base];
    if (!p)
        p = std::make_unique<StrictPlatform>(base);
    return *p;
}

std::string commonFontFamilies(std::string_view list, bool (*webFont)(const std::string& lowerName, void* data), void* data)
{
    std::string out;
    while (!list.empty()) {
        const std::size_t end = list.find(',');
        const std::string_view entry = trimSpace(list.substr(0, end));
        list.remove_prefix(end == std::string_view::npos ? list.size() : end + 1);
        std::string_view name = entry;
        if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.back() == name.front())
            name = name.substr(1, name.size() - 2);
        const std::string lower = asciiLower(trimSpace(name));
        if (lower.empty() || (!commonFamily(lower) && !(webFont && webFont(lower, data))))
            continue;
        if (!out.empty())
            out += ", ";
        out += std::string(entry);
    }
    return out.empty() ? std::string("serif") : out;
}

void addCanvasNoise(std::uint8_t* rgba, int x, int y, int width, int height, std::string_view site)
{
    static const std::uint64_t seed = [] {
        std::random_device device;
        return (std::uint64_t(device()) << 32) ^ device();
    }();
    std::uint64_t key = seed;
    for (unsigned char ch : site)
        key = mix(key ^ ch);
    for (int row = 0; row < height; ++row)
        for (int column = 0; column < width; ++column) {
            const std::uint64_t at = mix(key ^ (std::uint64_t(std::uint32_t(x + column)) << 32 | std::uint32_t(y + row)));
            std::uint8_t* pixel = rgba + (std::size_t(row) * std::size_t(width) + std::size_t(column)) * 4;
            for (int channel = 0; channel < 3; ++channel)  // (not the alpha)
                if (((at >> (channel * 8)) & 7) == 0)
                    pixel[channel] ^= 1;
        }
}

}  // namespace webkit
