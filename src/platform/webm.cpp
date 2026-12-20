// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "platform/webm.hpp"

#include <cstring>

namespace webkit::platform::webm {

namespace {

constexpr std::uint32_t kEbml = 0x1A45DFA3, kDocType = 0x4282, kSegment = 0x18538067, kCluster = 0x1F43B675, kInfo = 0x1549A966,
                        kTracks = 0x1654AE6B, kTimecodeScale = 0x2AD7B1, kDuration = 0x4489, kTrackEntry = 0xAE, kTrackNumber = 0xD7,
                        kTrackType = 0x83, kCodecId = 0x86, kCodecPrivate = 0x63A2, kVideo = 0xE0, kPixelWidth = 0xB0,
                        kPixelHeight = 0xBA, kColour = 0x55B0, kMatrix = 0x55B1, kBits = 0x55B2, kRange = 0x55B9, kTransfer = 0x55BA,
                        kPrimaries = 0x55BB, kTimecode = 0xE7, kSimpleBlock = 0xA3, kBlockGroup = 0xA0, kBlock = 0xA1,
                        kReferenceBlock = 0xFB;
constexpr std::uint64_t kUnknown = UINT64_MAX;

/// An element head: the ID, the size of the data (kUnknown: not given), and where the data starts.
struct Head
{
    std::uint32_t id = 0;
    std::uint64_t size = 0;
    std::uint64_t data = 0;
};

/// A variable-size integer at `p` (of at most 8 bytes). 0: not enough bytes; -1: not valid.
int vint(const std::string& d, std::uint64_t p, std::uint64_t end, std::uint64_t& value, bool keepMarker)
{
    if (p >= end)
        return 0;
    const auto first = std::uint8_t(d[std::size_t(p)]);
    if (!first)
        return -1;
    int length = 1;
    while (!(first & (0x80 >> (length - 1))))
        ++length;
    if (p + std::uint64_t(length) > end)
        return 0;
    value = keepMarker ? first : first & (0xFF >> length);
    bool allOnes = value == std::uint64_t(0xFF >> length);
    for (int i = 1; i < length; ++i) {
        const auto b = std::uint8_t(d[std::size_t(p) + std::size_t(i)]);
        allOnes = allOnes && b == 0xFF;
        value = value << 8 | b;
    }
    if (!keepMarker && allOnes)
        value = kUnknown;
    return length;
}

/// The head at `p`. 0: not enough bytes; -1: not valid.
int head(const std::string& d, std::uint64_t p, std::uint64_t end, Head& h)
{
    std::uint64_t id = 0, size = 0;
    const int a = vint(d, p, end, id, true);
    if (a <= 0)
        return a;
    if (a > 4)
        return -1;
    const int b = vint(d, p + std::uint64_t(a), end, size, false);
    if (b <= 0)
        return b;
    h = {std::uint32_t(id), size, p + std::uint64_t(a + b)};
    return 1;
}

std::uint64_t uintAt(const std::string& d, const Head& h)
{
    std::uint64_t v = 0;
    for (std::uint64_t i = 0; i < h.size && i < 8; ++i)
        v = v << 8 | std::uint8_t(d[std::size_t(h.data + i)]);
    return v;
}

double floatAt(const std::string& d, const Head& h)
{
    const std::uint64_t bits = uintAt(d, h);
    if (h.size == 4) {
        float f;
        const auto b = std::uint32_t(bits);
        std::memcpy(&f, &b, 4);
        return f;
    }
    if (h.size == 8) {
        double f;
        std::memcpy(&f, &bits, 8);
        return f;
    }
    return 0;
}

/// Calls `f(head)` for each child in [from, to); false: a broken child.
template <class F>
bool children(const std::string& d, std::uint64_t from, std::uint64_t to, F&& f)
{
    for (std::uint64_t p = from; p < to;) {
        Head h;
        if (head(d, p, to, h) <= 0 || h.size == kUnknown || h.size > to - h.data)
            return false;
        f(h);
        p = h.data + h.size;
    }
    return true;
}

bool isTopLevel(std::uint32_t id)
{
    return id == kCluster || id == kInfo || id == kTracks || id == 0x1C53BB6B /* Cues */ || id == 0x1254C367 /* Tags */ ||
           id == 0x1043A770 /* Chapters */ || id == 0x1941A469 /* Attachments */ || id == 0x114D9B74 /* SeekHead */ || id == kSegment ||
           id == kEbml;
}

}  // namespace

const Track* Demuxer::video() const
{
    for (const Track& t : tracks_)
        if (t.kind == Track::Kind::Video)
            return &t;
    return nullptr;
}

bool Demuxer::append(std::string_view bytes)
{
    if (failed_)
        return false;
    data_.append(bytes);
    failed_ = !parse();
    return !failed_;
}

bool Demuxer::parse()
{
    const std::uint64_t end = data_.size();
    while (pos_ < end) {
        if (level_ == Level::Cluster && pos_ >= clusterEnd_) {
            level_ = Level::Segment;
            clusterEnd_ = kUnknown;
        }
        if (level_ != Level::Top && pos_ >= segmentEnd_)
            return true;  // (what comes after the segment)
        Head h;
        const int r = head(data_, pos_, end, h);
        if (r < 0)
            return false;
        if (r == 0)
            return true;  // (wait for more)
        if (level_ == Level::Top) {
            if (!header_) {
                if (h.id != kEbml || h.size == kUnknown)
                    return false;
                if (h.data + h.size > end)
                    return true;
                if (!parseHeader(h.data, h.data + h.size))
                    return false;
                header_ = true;
            } else if (h.id == kSegment) {
                level_ = Level::Segment;
                segmentEnd_ = h.size == kUnknown ? kUnknown : h.data + h.size;
                pos_ = h.data;
                continue;
            } else if (h.size == kUnknown) {
                return false;
            }
            pos_ = h.data + h.size;
            continue;
        }
        if (level_ == Level::Cluster && clusterEnd_ == kUnknown && isTopLevel(h.id)) {
            level_ = Level::Segment;  // (a cluster of no size ends at the next element of the segment)
            continue;
        }
        if (level_ == Level::Segment && h.id == kCluster) {
            level_ = Level::Cluster;
            clusterEnd_ = h.size == kUnknown ? kUnknown : h.data + h.size;
            clusterTime_ = 0;
            pos_ = h.data;
            continue;
        }
        if (h.size == kUnknown)
            return false;
        const bool needed = h.id == kInfo || h.id == kTracks || h.id == kTimecode || h.id == kSimpleBlock || h.id == kBlockGroup;
        if (needed && h.data + h.size > end)
            return true;
        if (level_ == Level::Segment) {
            if (h.id == kInfo && !parseInfo(h.data, h.data + h.size))
                return false;
            if (h.id == kTracks) {
                if (!parseTracks(h.data, h.data + h.size))
                    return false;
                tracksKnown_ = true;
            }
        } else if (h.id == kTimecode) {
            clusterTime_ = uintAt(data_, h);
        } else if (h.id == kSimpleBlock) {
            parseBlock(h.data, h.data + h.size, true);
        } else if (h.id == kBlockGroup) {
            std::uint64_t block = 0, blockEnd = 0;
            bool reference = false;
            if (!children(data_, h.data, h.data + h.size, [&](const Head& c) {
                    if (c.id == kBlock) {
                        block = c.data;
                        blockEnd = c.data + c.size;
                    }
                    reference = reference || c.id == kReferenceBlock;
                }))
                return false;
            if (blockEnd) {
                const std::size_t before = frames_.size();
                parseBlock(block, blockEnd, false);
                if (frames_.size() > before)
                    frames_.back().key = !reference;
            }
        }
        pos_ = h.data + h.size;
    }
    return true;
}

bool Demuxer::parseHeader(std::uint64_t from, std::uint64_t to)
{
    std::string type;
    if (!children(data_, from, to, [&](const Head& h) {
            if (h.id == kDocType)
                type.assign(data_, std::size_t(h.data), std::size_t(h.size));
        }))
        return false;
    type = type.c_str();  // (a padded string ends at its first zero)
    return type == "webm" || type == "matroska";
}

bool Demuxer::parseInfo(std::uint64_t from, std::uint64_t to)
{
    double duration = 0;
    if (!children(data_, from, to, [&](const Head& h) {
            if (h.id == kTimecodeScale && uintAt(data_, h))
                timecodeScale_ = uintAt(data_, h);
            if (h.id == kDuration)
                duration = floatAt(data_, h);
        }))
        return false;
    duration_ = duration > 0 ? duration * double(timecodeScale_) / 1e9 : 0;
    return true;
}

bool Demuxer::parseTracks(std::uint64_t from, std::uint64_t to)
{
    return children(data_, from, to, [&](const Head& entry) {
        if (entry.id != kTrackEntry)
            return;
        Track t;
        children(data_, entry.data, entry.data + entry.size, [&](const Head& h) {
            if (h.id == kTrackNumber)
                t.number = uintAt(data_, h);
            else if (h.id == kTrackType)
                t.kind = uintAt(data_, h) == 1 ? Track::Kind::Video : uintAt(data_, h) == 2 ? Track::Kind::Audio : Track::Kind::Other;
            else if (h.id == kCodecId)
                t.codec = std::string(data_, std::size_t(h.data), std::size_t(h.size)).c_str();
            else if (h.id == kCodecPrivate)
                t.codecPrivate.assign(data_, std::size_t(h.data), std::size_t(h.size));
            else if (h.id == kVideo)
                children(data_, h.data, h.data + h.size, [&](const Head& v) {
                    if (v.id == kPixelWidth)
                        t.width = int(uintAt(data_, v));
                    else if (v.id == kPixelHeight)
                        t.height = int(uintAt(data_, v));
                    else if (v.id == kColour)
                        children(data_, v.data, v.data + v.size, [&](const Head& c) {
                            const int value = int(uintAt(data_, c));
                            if (c.id == kMatrix)
                                t.matrix = value;
                            else if (c.id == kBits)
                                t.bitDepth = value;
                            else if (c.id == kRange)
                                t.fullRange = value == 2;
                            else if (c.id == kTransfer)
                                t.transfer = value;
                            else if (c.id == kPrimaries)
                                t.primaries = value;
                        });
                });
        });
        tracks_.push_back(std::move(t));
    });
}

void Demuxer::parseBlock(std::uint64_t from, std::uint64_t to, bool simple)
{
    std::uint64_t track = 0;
    const int n = vint(data_, from, to, track, false);
    if (n <= 0 || from + std::uint64_t(n) + 3 > to)
        return;
    const std::uint64_t p = from + std::uint64_t(n);
    const auto time = std::int16_t(std::uint16_t(std::uint8_t(data_[std::size_t(p)]) << 8 | std::uint8_t(data_[std::size_t(p) + 1])));
    const auto flags = std::uint8_t(data_[std::size_t(p) + 2]);
    if (flags & 0x06)
        return;  // (laced frames: only audio has them, and the player plays no audio)
    const auto units = std::int64_t(clusterTime_) + time;
    Frame f;
    f.track = track;
    f.time = double(units) * double(timecodeScale_) / 1e9;
    f.offset = p + 3;
    f.size = std::uint32_t(to - f.offset);
    f.key = simple && (flags & 0x80);
    frames_.push_back(f);
}

}  // namespace webkit::platform::webm
