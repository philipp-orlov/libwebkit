// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/rtp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "rtc/srtp.hpp"

namespace webkit::rtc {

namespace {

constexpr std::size_t kPayload = 1150;

/// Runs f(unit) for each unit of H.264 data with start codes.
template <class F>
void units(std::string_view data, F&& f)
{
    const auto next = [&](std::size_t from) { return data.find(std::string_view("\0\0\1", 3), from); };
    for (std::size_t at = next(0); at != std::string_view::npos;) {
        const std::size_t begin = at + 3;
        at = next(begin);
        std::string_view unit = data.substr(begin, at == std::string_view::npos ? at : at - begin);
        while (!unit.empty() && unit.back() == 0)
            unit.remove_suffix(1);
        if (!unit.empty())
            f(viewOf(unit));
    }
}

void addUnit(std::string& out, View unit)
{
    out.append("\0\0\0\1", 4);
    out.append(textOf(unit));
}

/// A low pass at 3600 Hz for 48000 Hz.
const std::array<float, 73>& lowPass()
{
    static const std::array<float, 73> filter = [] {
        std::array<float, 73> f{};
        double sum = 0;
        for (int i = 0; i < 73; ++i) {
            const double x = i - 36, c = 2 * 3600.0 / 48000;
            const double window = 0.5 + 0.5 * std::cos(std::numbers::pi * x / 37);
            f[std::size_t(i)] = float((x == 0 ? c : std::sin(std::numbers::pi * c * x) / (std::numbers::pi * x)) * window);
            sum += f[std::size_t(i)];
        }
        for (float& v : f)
            v = float(v / sum);
        return f;
    }();
    return filter;
}

}  // namespace

std::optional<Packet> parseRtp(View b, int midExtension)
{
    const std::size_t header = rtpHeaderSize(b);
    if (header == 0)
        return std::nullopt;
    Packet p;
    p.marker = b[1] >> 7;
    p.payload = b[1] & 0x7f;
    Reader r(b.subspan(2));
    p.sequence = r.u16(), p.time = r.u32(), p.ssrc = r.u32();
    if (b[0] & 0x10) {
        r.take(4 * std::size_t(b[0] & 15));
        const std::uint16_t profile = r.u16();
        Reader e(r.take(4 * std::size_t(r.u16())));
        const bool two = (profile & 0xfff0) == 0x1000;
        while (!e.empty() && (two || profile == 0xBEDE)) {
            const std::uint8_t head = e.u8();
            if (head == 0)
                continue;
            const int id = two ? head : head >> 4;
            const View value = e.take(two ? e.u8() : std::size_t(head & 15) + 1);
            if (!e.ok || (!two && id == 15))
                break;
            if (id == midExtension)
                p.mid = textOf(value);
        }
    }
    View data = b.subspan(header);
    if (b[0] & 0x20) {  // (padding)
        if (data.empty() || data.back() > data.size() || data.back() == 0)
            return std::nullopt;
        data = data.first(data.size() - data.back());
    }
    p.data.assign(data.begin(), data.end());
    return p;
}

Bytes makeRtp(const Packet& p, int midExtension)
{
    const bool extension = midExtension > 0 && midExtension < 15 && !p.mid.empty() && p.mid.size() <= 16;
    Writer w;
    w.u8(extension ? 0x90 : 0x80).u8(p.marker << 7 | p.payload).u16(p.sequence).u32(p.time).u32(p.ssrc);
    if (extension) {
        w.u16(0xBEDE).u16((p.mid.size() + 4) / 4).u8(std::uint64_t(midExtension) << 4 | (p.mid.size() - 1)).add(p.mid);
        while (w.out.size() % 4)
            w.u8(0);
    }
    return std::move(w.add(p.data).out);
}

std::int64_t unwrap(std::uint16_t sequence, std::int64_t last)
{
    return last < 0 ? 65536 + sequence : last + std::int16_t(std::uint16_t(sequence - std::uint16_t(last)));
}

// ------------------------------------------------------------------------------------------------- H.264 ---

std::vector<Bytes> splitH264(const std::string& picture)
{
    std::vector<Bytes> out;
    units(picture, [&](View unit) {
        if ((unit[0] & 31) == 9)  // (the delimiter of a picture)
            return;
        if (unit.size() <= kPayload) {
            out.emplace_back(unit.begin(), unit.end());
            return;
        }
        // FU-A: the unit in parts.
        const std::uint8_t head = unit[0];
        for (std::size_t at = 1; at < unit.size(); at += kPayload) {
            const View part = unit.subspan(at, std::min(kPayload, unit.size() - at));
            Writer w;
            w.u8((head & 0xe0) | 28).u8((at == 1 ? 0x80 : 0) | (at + part.size() == unit.size() ? 0x40 : 0) | (head & 31)).add(part);
            out.push_back(std::move(w.out));
        }
    });
    return out;
}

void VideoQueue::add(Packet p, double now)
{
    const std::int64_t n = unwrap(p.sequence, highest_);
    if (first_ < 0 || (!begun_ && n < first_ && first_ - n < 1000)) {  // (the first ones can come in another order)
        for (std::int64_t g = n + 1; g < first_; ++g)
            gaps_[g] = {now, now + 10, 0};
        first_ = n;
    }
    if (n < first_ || packets_.size() > 2048)
        return;
    if (highest_ >= 0 && n > highest_ + 1000) {  // (the source began again)
        packets_.clear();
        gaps_.clear();
        first_ = n;
        waitKey_ = true;
    } else {
        for (std::int64_t g = highest_ + 1; highest_ >= 0 && g < n; ++g)
            gaps_[g] = {now, now + 10, 0};
    }
    highest_ = std::max(highest_, n);
    gaps_.erase(n);
    packets_.emplace(n, std::move(p));
}

std::optional<VideoQueue::Picture> VideoQueue::next(double now)
{
    for (;;) {
        // The packets from `first_` with one time, to the marker.
        auto it = packets_.find(first_);
        if (it == packets_.end()) {
            if (packets_.empty())
                return std::nullopt;
            const auto gap = gaps_.find(first_);
            if (gap != gaps_.end() && now - gap->second.since < 400 && packets_.size() < 1500)
                return std::nullopt;
            // It does not come any more: from the next picture that begins after it.
            waitKey_ = true;
            const std::uint32_t time = packets_.begin()->second.time;
            auto begin = packets_.begin();
            const std::int64_t before = begin->first;
            while (begin != packets_.end() && begin->second.time == time)
                begin = packets_.erase(begin);
            first_ = begin == packets_.end() ? std::max(highest_ + 1, before + 1) : begin->first;
            gaps_.erase(gaps_.begin(), gaps_.lower_bound(first_));
            continue;
        }
        const std::uint32_t time = it->second.time;
        std::int64_t end = first_;
        bool whole = false;
        for (; it != packets_.end() && it->first == end && it->second.time == time; ++it, ++end)
            if (it->second.marker) {
                whole = true;
                break;
            }
        // (A picture whose last packet has no marker ends where the next one begins.)
        if (!whole && !(it != packets_.end() && it->first == end && it->second.time != time)) {
            if (const auto gap = gaps_.find(end); gap != gaps_.end() && now - gap->second.since >= 400) {
                packets_.erase(packets_.begin(), packets_.lower_bound(end));
                first_ = end;
                continue;
            }
            return std::nullopt;
        }
        if (!whole)
            --end;
        Picture out;
        out.time = time;
        bool ok = true;
        const auto unit = [&](View u) {
            if (u.empty())
                return;
            const int type = u[0] & 31;
            out.key = out.key || type == 7;  // (with its parameters: the decoder can begin there)
            addUnit(out.data, u);
        };
        for (std::int64_t n = first_; n <= end; ++n) {
            const auto p = packets_.find(n);
            const View d = p->second.data;
            const int type = d.empty() ? 0 : d[0] & 31;
            if (type >= 1 && type <= 23) {
                unit(d);
            } else if (type == 24) {  // STAP-A
                Reader r(d.subspan(1));
                while (r.left.size() > 2) {
                    const View u = r.take(r.u16());
                    if (r.ok)
                        unit(u);
                }
            } else if (type == 28 && d.size() > 2) {  // FU-A
                if (d[1] & 0x80) {
                    const std::uint8_t head = std::uint8_t((d[0] & 0xe0) | (d[1] & 31));
                    unit(View(&head, 1));
                }
                out.data.append(textOf(d.subspan(2)));
            } else if (type != 0) {
                ok = false;
            }
            packets_.erase(p);
        }
        first_ = end + 1;
        begun_ = true;
        if (out.data.empty())
            continue;
        if (waitKey_ && !(ok && out.key))
            continue;
        waitKey_ = false;
        return out;
    }
}

std::vector<std::uint16_t> VideoQueue::missing(double now)
{
    std::vector<std::uint16_t> out;
    for (auto& [n, gap] : gaps_)
        if (n >= first_ && now >= gap.askAt && gap.asked < 8 && out.size() < 100) {
            out.push_back(std::uint16_t(n));
            gap.askAt = now + 40 + 20 * gap.asked++;
        }
    return out;
}

bool VideoQueue::needsKey(double now)
{
    if (!waitKey_ || now - keyAskedAt_ < 500)
        return false;
    keyAskedAt_ = now;
    return true;
}

// ------------------------------------------------------------------------------------------------- sound ---

void SoundOrder::add(Packet p, const std::function<void(const Packet&)>& play)
{
    const std::int64_t n = unwrap(p.sequence, next_ < 0 ? -1 : next_ - 1);
    if (next_ < 0 || n > next_ + 100)
        next_ = n, waiting_.clear();
    if (n < next_)
        return;
    waiting_.emplace(n, std::move(p));
    while (!waiting_.empty() && (waiting_.begin()->first == next_ || waiting_.size() > 3)) {
        next_ = waiting_.begin()->first + 1;
        play(waiting_.begin()->second);
        waiting_.erase(waiting_.begin());
    }
}

std::uint8_t toMuLaw(float sample)
{
    int v = int(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767));
    const int sign = v < 0 ? 0x80 : 0;
    v = std::min(std::abs(v), 32635) + 132;
    int exponent = 7;
    while (exponent > 0 && !(v & (0x80 << exponent)))
        --exponent;
    return std::uint8_t(~(sign | exponent << 4 | (v >> (exponent + 3) & 15)));
}

float fromMuLaw(std::uint8_t code)
{
    code = std::uint8_t(~code);
    const int v = ((((code & 15) << 3) + 132) << (code >> 4 & 7)) - 132;
    return float(code & 0x80 ? -v : v) / 32768;
}

void Downsampler::add(const float* stereo, int frames, std::vector<float>& out)
{
    const auto& filter = lowPass();
    history_.resize(std::max(history_.size(), filter.size() - 1));
    for (int i = 0; i < frames; ++i)
        history_.push_back((stereo[2 * i] + stereo[2 * i + 1]) / 2);
    std::size_t at = std::size_t(phase_);
    for (; at + filter.size() <= history_.size(); at += 6) {
        float v = 0;
        for (std::size_t k = 0; k < filter.size(); ++k)
            v += filter[k] * history_[at + k];
        out.push_back(v);
    }
    const std::size_t used = history_.size() - (filter.size() - 1);
    phase_ = int(at - used);
    history_.erase(history_.begin(), history_.begin() + std::ptrdiff_t(used));
}

void Upsampler::add(const std::vector<float>& mono, std::vector<float>& stereo)
{
    const auto& filter = lowPass();
    history_.resize(std::max(history_.size(), filter.size() - 1));
    for (const float v : mono) {
        history_.push_back(v * 6);
        history_.insert(history_.end(), 5, 0.0f);
    }
    const std::size_t count = mono.size() * 6;
    for (std::size_t i = 0; i < count; ++i) {
        float v = 0;
        for (std::size_t k = 0; k < filter.size(); ++k)
            v += filter[k] * history_[i + k];
        stereo.push_back(v);
        stereo.push_back(v);
    }
    history_.erase(history_.begin(), history_.begin() + std::ptrdiff_t(count));
}

}  // namespace webkit::rtc
