// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The tracks of a MediaStream (WEBKIT_WITH_MEDIA_CAPTURE): a feed has the sound or the pictures of one source (a camera, a
// microphone, a graph of Web Audio, a peer), and each MediaStreamTrack that a script has is a Track of it.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "webkit/platform.hpp"

namespace webkit::media {

using platform::SoundSink;
using platform::VideoFrame;

class Feed
{
public:
    /// `release`: the last track stopped. It runs one time, on the thread of that track.
    explicit Feed(std::function<void()> release = nullptr) : release_(std::move(release)) {}

    // Any thread.
    void push(std::shared_ptr<const VideoFrame> frame);
    void push(const float* stereo, int frames);
    /// The source is gone.
    void end();
    bool ended() const { return ended_; }
    /// The last picture, and how many there were before it.
    std::shared_ptr<const VideoFrame> last(std::uint64_t* count = nullptr) const;
    /// The sink gets the sound as long as the caller keeps the pointer.
    std::shared_ptr<SoundSink> listen(SoundSink sink);
    /// Runs one time, when the source goes, on its thread.
    void whenEnded(std::function<void()> f);

private:
    friend class Track;
    mutable std::mutex mutex_;
    std::shared_ptr<const VideoFrame> last_;
    std::uint64_t count_ = 0;
    std::vector<std::weak_ptr<SoundSink>> sinks_;
    std::vector<std::function<void()>> endings_;
    std::atomic<bool> ended_{false};
    std::atomic<int> users_{0};
    std::function<void()> release_;
};

class Track
{
public:
    Track(std::shared_ptr<Feed> f, bool isVideo) : feed(std::move(f)), video(isVideo) { ++feed->users_; }
    ~Track() { stop(); }
    Track(const Track&) = delete;
    Track& operator=(const Track&) = delete;

    void stop();
    bool live() const { return !stopped_ && !feed->ended(); }
    /// The picture now: black when the script disabled the track; null: none yet.
    std::shared_ptr<const VideoFrame> picture(std::uint64_t* count = nullptr);
    /// The sound of the track (silence when it is disabled), until the pointer goes.
    static std::shared_ptr<SoundSink> listen(const std::shared_ptr<Track>& track, SoundSink sink);

    const std::shared_ptr<Feed> feed;
    const bool video;
    std::atomic<bool> enabled{true};

private:
    std::atomic<bool> stopped_{false};
    std::shared_ptr<const VideoFrame> black_;
};

using Tracks = std::vector<std::shared_ptr<Track>>;

/// Plays the tracks for a media element.
std::unique_ptr<platform::MediaPlayer> makePlayer(platform::Platform& platform, Tracks tracks);

/// BT.601 to straight RGBA; `bgra`: B first.
void toRgba(const VideoFrame& frame, std::uint8_t* out, bool bgra = false);

}  // namespace webkit::media
