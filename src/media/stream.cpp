// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "media/stream.hpp"

#include <algorithm>
#include <chrono>
#include <limits>

#include "audio/graph.hpp"

namespace webkit::media {

// -------------------------------------------------------------------------------------------------- feeds ---

void Feed::push(std::shared_ptr<const VideoFrame> frame)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    last_ = std::move(frame);
    ++count_;
}

void Feed::push(const float* stereo, int frames)
{
    std::vector<std::shared_ptr<SoundSink>> sinks;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::erase_if(sinks_, [&](const std::weak_ptr<SoundSink>& weak) {
            std::shared_ptr<SoundSink> s = weak.lock();
            if (!s)
                return true;
            sinks.push_back(std::move(s));
            return false;
        });
    }
    for (const auto& s : sinks)
        (*s)(stereo, frames);
}

void Feed::end()
{
    std::vector<std::function<void()>> endings;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (ended_.exchange(true))
            return;
        endings.swap(endings_);
    }
    for (const auto& f : endings)
        f();
}

std::shared_ptr<const VideoFrame> Feed::last(std::uint64_t* count) const
{
    const std::lock_guard<std::mutex> lock(mutex_);
    if (count)
        *count = count_;
    return last_;
}

std::shared_ptr<SoundSink> Feed::listen(SoundSink sink)
{
    auto out = std::make_shared<SoundSink>(std::move(sink));
    const std::lock_guard<std::mutex> lock(mutex_);
    sinks_.push_back(out);
    return out;
}

void Feed::whenEnded(std::function<void()> f)
{
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!ended_) {
            endings_.push_back(std::move(f));
            return;
        }
    }
    f();
}

// ------------------------------------------------------------------------------------------------- tracks ---

void Track::stop()
{
    if (!stopped_.exchange(true) && --feed->users_ == 0 && feed->release_)
        std::exchange(feed->release_, nullptr)();
}

std::shared_ptr<const VideoFrame> Track::picture(std::uint64_t* count)
{
    std::shared_ptr<const VideoFrame> frame = feed->last(count);
    if (!frame || (enabled && !stopped_))
        return frame;
    if (stopped_)
        return black_ ? black_ : frame;  // (a video element keeps the last picture)
    if (!black_ || black_->width != frame->width || black_->height != frame->height) {
        auto black = std::make_shared<VideoFrame>(*frame);
        const auto uv = black->data.begin() + std::ptrdiff_t(frame->width) * frame->height;
        std::fill(black->data.begin(), uv, std::uint8_t(16));
        std::fill(uv, black->data.end(), std::uint8_t(128));
        black_ = std::move(black);
    }
    return black_;
}

std::shared_ptr<SoundSink> Track::listen(const std::shared_ptr<Track>& track, SoundSink sink)
{
    return track->feed->listen([track, sink = std::move(sink)](const float* stereo, int frames) {
        if (track->enabled && track->live())
            return sink(stereo, frames);
        const std::vector<float> silence(std::size_t(frames) * 2);
        sink(silence.data(), frames);
    });
}

// ------------------------------------------------------------------------------------------------- player ---

namespace {

class StreamPlayer final : public platform::MediaPlayer
{
public:
    StreamPlayer(platform::Platform& platform, Tracks tracks) : platform_(platform)
    {
        for (auto& t : tracks) {
            if (!t->video)
                sounds_.push_back(std::move(t));
            else if (!video_)
                video_ = std::move(t);
        }
    }

    platform::MediaState state() override
    {
        platform::MediaState s;
        const std::shared_ptr<const VideoFrame> picture = video_ ? video_->feed->last() : nullptr;
        s.ready = !video_ || picture;
        s.duration = std::numeric_limits<double>::infinity();
        s.time = time_ + (playing_ ? now() - start_ : 0);
        s.buffered = s.time;
        if (picture)
            s.width = picture->width, s.height = picture->height;
        const auto live = [](const std::shared_ptr<Track>& t) { return t->live(); };
        s.ended = !(video_ && video_->live()) && std::none_of(sounds_.begin(), sounds_.end(), live);
#if WEBKIT_WITH_MEDIA_SOURCE
        s.readyState = s.ready ? 4 : 0;
#endif
        return s;
    }

    void play() override
    {
        if (playing_)
            return;
        playing_ = true;
        start_ = now();
        if (sounds_.empty())
            return;
        graph_ = std::make_shared<audio::Graph>(48000.0, 2);
        gain_ = graph_->add(audio::NodeKind::Gain, 1, 1);
        graph_->connect(gain_, 0, graph_->destination, 0);
        applyVolume();
        for (const auto& t : sounds_) {
            auto* node = static_cast<audio::StreamNode*>(graph_->add(audio::NodeKind::Stream, 0, 1));
            node->queue = std::make_shared<audio::SoundQueue>();
            graph_->connect(node, 0, gain_, 0);
            sinks_.push_back(Track::listen(t, [queue = node->queue](const float* stereo, int frames) { queue->push(stereo, frames); }));
        }
        out_ = std::make_unique<audio::Player>(platform_, graph_);
    }

    void pause() override
    {
        if (!playing_)
            return;
        playing_ = false;
        time_ += now() - start_;
        out_.reset();
        sinks_.clear();
        graph_.reset();
    }

    void seek(double) override {}
    void setRate(double) override {}
    void setVolume(float volume, bool muted) override
    {
        volume_ = muted ? 0 : volume;
        if (graph_)
            applyVolume();
    }

    std::shared_ptr<platform::Image> frame() override
    {
        if (!video_ || (image_ && !playing_))
            return image_;
        std::uint64_t count = 0;
        std::shared_ptr<const VideoFrame> picture = video_->picture(&count);
        if (picture && picture != shown_) {
            image_ = platform_.createImage(*picture);
            shown_ = std::move(picture);
        }
        return image_;
    }

private:
    static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void applyVolume()
    {
        const std::lock_guard<std::recursive_mutex> lock(graph_->mutex);
        gain_->params[0].set(volume_, graph_->time());
    }

    platform::Platform& platform_;
    std::shared_ptr<Track> video_;
    Tracks sounds_;
    bool playing_ = false;
    double start_ = 0, time_ = 0;
    float volume_ = 1;
    std::shared_ptr<const VideoFrame> shown_;
    std::shared_ptr<platform::Image> image_;
    std::shared_ptr<audio::Graph> graph_;
    audio::SoundNode* gain_ = nullptr;
    std::vector<std::shared_ptr<SoundSink>> sinks_;
    std::unique_ptr<audio::Player> out_;
};

}  // namespace

std::unique_ptr<platform::MediaPlayer> makePlayer(platform::Platform& platform, Tracks tracks)
{
    return std::make_unique<StreamPlayer>(platform, std::move(tracks));
}

void toRgba(const VideoFrame& f, std::uint8_t* out, bool bgra)
{
    const auto clamp = [](int v) { return std::uint8_t(v < 0 ? 0 : v > 255 * 256 ? 255 : v >> 8); };
    const int red = bgra ? 2 : 0;
    for (int y = 0; y < f.height; ++y) {
        const std::uint8_t* luma = f.data.data() + std::size_t(y) * f.width;
        const std::uint8_t* color = f.data.data() + std::size_t(f.height + y / 2) * f.width;
        for (int x = 0; x < f.width; ++x, out += 4) {
            const int c = 298 * (luma[x] - 16) + 128, u = color[x & ~1] - 128, v = color[x | 1] - 128;
            out[red] = clamp(c + 409 * v);
            out[1] = clamp(c - 100 * u - 208 * v);
            out[2 - red] = clamp(c + 516 * u);
            out[3] = 255;
        }
    }
}

}  // namespace webkit::media
