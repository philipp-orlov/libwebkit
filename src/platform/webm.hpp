// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A WebM (Matroska) demuxer: the tracks and the frames of a file whose bytes come in order from the start. The bytes
// stay in memory; a frame is an offset and a size in them.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace webkit::platform::webm {

struct Track
{
    enum class Kind : std::uint8_t { Other, Video, Audio };
    std::uint64_t number = 0;
    Kind kind = Kind::Other;
    std::string codec;         ///< the CodecID: "V_VP9", "V_AV1", "A_OPUS", ...
    std::string codecPrivate;  ///< for AV1 the av1C record
    int width = 0;             ///< of a video, in px
    int height = 0;
    int bitDepth = 0;  ///< from the Colour element, 0 if not given
    int matrix = 2, transfer = 2, primaries = 2;  ///< the Colour element (2: not given)
    bool fullRange = false;
};

struct Frame
{
    std::uint64_t track = 0;
    double time = 0;  ///< in seconds
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
    bool key = false;
};

class Demuxer
{
public:
    /// Adds the next bytes of the file. False: the file is not WebM or Matroska, or it is broken.
    bool append(std::string_view bytes);
    /// The end of the file: an element that is not complete is lost.
    void finish() { finished_ = true; }

    bool failed() const { return failed_; }
    bool tracksKnown() const { return tracksKnown_; }
    const std::vector<Track>& tracks() const { return tracks_; }
    /// The first video track, or null.
    const Track* video() const;
    /// In seconds; 0 when the file does not give it.
    double duration() const { return duration_; }
    /// The complete frames so far, in the order of the file.
    const std::vector<Frame>& frames() const { return frames_; }
    std::string_view bytes(const Frame& f) const { return std::string_view(data_).substr(std::size_t(f.offset), f.size); }
    std::uint64_t size() const { return data_.size(); }

private:
    bool parse();
    bool parseHeader(std::uint64_t from, std::uint64_t to);
    bool parseInfo(std::uint64_t from, std::uint64_t to);
    bool parseTracks(std::uint64_t from, std::uint64_t to);
    void parseBlock(std::uint64_t from, std::uint64_t to, bool simple);

    std::string data_;
    std::uint64_t pos_ = 0;
    enum class Level : std::uint8_t { Top, Segment, Cluster } level_ = Level::Top;
    std::uint64_t segmentEnd_ = UINT64_MAX;
    std::uint64_t clusterEnd_ = UINT64_MAX;
    std::uint64_t clusterTime_ = 0;
    std::uint64_t timecodeScale_ = 1000000;  ///< ns for each unit of time
    double duration_ = 0;
    bool header_ = false;
    bool tracksKnown_ = false;
    bool failed_ = false;
    bool finished_ = false;
    std::vector<Track> tracks_;
    std::vector<Frame> frames_;
};

}  // namespace webkit::platform::webm
