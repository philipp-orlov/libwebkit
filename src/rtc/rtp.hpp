// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The media in RTP packets: H.264 (RFC 6184), G.711 mu-law, and the order of what comes in.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "rtc/bytes.hpp"

namespace webkit::rtc {

struct Packet
{
    std::uint8_t payload = 0;
    bool marker = false;
    std::uint16_t sequence = 0;
    std::uint32_t time = 0, ssrc = 0;
    std::string mid;  ///< of the header extension
    Bytes data;
};
/// `midExtension`: the number of the extension with the mid; 0: none.
std::optional<Packet> parseRtp(View bytes, int midExtension);
Bytes makeRtp(const Packet& packet, int midExtension);

/// The units of a picture as payloads of packets; the last one has the marker.
std::vector<Bytes> splitH264(const std::string& picture);

/// Puts the packets of one source in order and gives whole pictures.
class VideoQueue
{
public:
    struct Picture
    {
        std::string data;  ///< H.264 with start codes
        std::uint32_t time = 0;
        bool key = false;
    };
    void add(Packet packet, double now);
    /// The next picture that is complete; after one that did not come, only a key picture.
    std::optional<Picture> next(double now);
    /// The numbers to ask for again now.
    std::vector<std::uint16_t> missing(double now);
    /// A picture is lost: the peer must send a key picture. True one time, and again after a while.
    bool needsKey(double now);
    void broken() { waitKey_ = true; }

private:
    std::map<std::int64_t, Packet> packets_;
    std::int64_t highest_ = -1, first_ = -1;  ///< with the wraps; the next one to use
    struct Gap
    {
        double since = 0, askAt = 0;
        int asked = 0;
    };
    std::map<std::int64_t, Gap> gaps_;
    bool waitKey_ = true, begun_ = false;
    double keyAskedAt_ = -1e9;
};

/// Sound packets in order: gives each one when it is its turn, or when the one before does not come.
class SoundOrder
{
public:
    void add(Packet packet, const std::function<void(const Packet&)>& play);

private:
    std::map<std::int64_t, Packet> waiting_;
    std::int64_t next_ = -1;
};

/// The number with its wraps, near `last` (-1: the first one).
std::int64_t unwrap(std::uint16_t sequence, std::int64_t last);

std::uint8_t toMuLaw(float sample);
float fromMuLaw(std::uint8_t code);

/// 48000 stereo frames in a second to 8000 mono ones and back, with a low pass.
class Downsampler
{
public:
    void add(const float* stereo, int frames, std::vector<float>& out);

private:
    std::vector<float> history_;
    int phase_ = 0;
};
class Upsampler
{
public:
    void add(const std::vector<float>& mono, std::vector<float>& stereo);

private:
    std::vector<float> history_;
};

}  // namespace webkit::rtc
