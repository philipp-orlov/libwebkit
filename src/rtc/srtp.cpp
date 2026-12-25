// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/srtp.hpp"

#include <algorithm>
#include <cstring>

#include "crypt/aes.hpp"
#include "crypt/hmac.hpp"
#include "crypt/random.hpp"
#include "hash/digests.hpp"

namespace webkit::rtc {

namespace {

constexpr std::size_t kTag = 10;

/// HMAC-SHA1 of the parts, 80 bits of it.
void tagOf(View key, View a, View b, std::uint8_t* out)
{
    crypto::Hmac<hash::Sha1> h(key.data(), key.size());
    h.update(a.data(), a.size());
    h.update(b.data(), b.size());
    std::uint8_t digest[20];
    h.finish(digest);
    std::memcpy(out, digest, kTag);
}

std::uint32_t read32(const std::uint8_t* p) { return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3]; }

}  // namespace

std::size_t rtpHeaderSize(View p)
{
    if (p.size() < 12 || p[0] >> 6 != 2)
        return 0;
    std::size_t size = 12 + 4 * std::size_t(p[0] & 15);
    if (p[0] & 0x10) {
        if (p.size() < size + 4)
            return 0;
        size += 4 + 4 * (std::size_t(p[size + 2]) << 8 | p[size + 3]);
    }
    return size <= p.size() ? size : 0;
}

Srtp::Srtp(View key, View salt)
{
    // The key derivation (RFC 3711, 4.3): AES in counter mode from the salt with a label.
    const auto derive = [&](std::uint8_t label, std::size_t size) {
        std::uint8_t counter[16] = {};
        std::copy(salt.begin(), salt.end(), counter);
        counter[7] ^= label;
        Bytes out(size);
        crypto::AesCtr(key.data(), key.size(), counter).crypt(out.data(), out.data(), size);
        return out;
    };
    key_ = derive(0, 16), authentication_ = derive(1, 20), salt_ = derive(2, 14);
    controlKey_ = derive(3, 16), controlAuthentication_ = derive(4, 20), controlSalt_ = derive(5, 14);
}

void Srtp::crypt(View key, View salt, std::uint32_t ssrc, std::uint64_t index, std::uint8_t* data, std::size_t size) const
{
    std::uint8_t counter[16] = {};
    std::copy(salt.begin(), salt.end(), counter);
    for (int i = 0; i < 4; ++i)
        counter[4 + i] ^= std::uint8_t(ssrc >> (24 - 8 * i));
    for (int i = 0; i < 6; ++i)
        counter[8 + i] ^= std::uint8_t(index >> (40 - 8 * i));
    crypto::AesCtr(key.data(), key.size(), counter).crypt(data, data, size);
}

/// The packet is not a copy, and not too old.
bool Srtp::fresh(Stream& s, std::uint64_t index, bool commit)
{
    if (!s.begun || index > s.highest) {
        if (commit) {
            s.window = !s.begun || index - s.highest >= 64 ? 1 : s.window << (index - s.highest) | 1;
            s.highest = index;
            s.begun = true;
        }
        return true;
    }
    const std::uint64_t behind = s.highest - index;
    if (behind >= 64 || (s.window >> behind & 1))
        return false;
    if (commit)
        s.window |= std::uint64_t(1) << behind;
    return true;
}

Bytes Srtp::protect(View packet)
{
    const std::size_t header = rtpHeaderSize(packet);
    if (header == 0)
        return {};
    Bytes out(packet.begin(), packet.end());
    const std::uint16_t sequence = std::uint16_t(packet[2] << 8 | packet[3]);
    const std::uint32_t ssrc = read32(packet.data() + 8);
    Stream& s = streams_[ssrc];
    // (A packet can go a second time: its number is a little behind.)
    std::uint64_t index = sequence;
    if (s.begun)
        index = std::uint64_t(std::int64_t(s.highest) + std::int16_t(std::uint16_t(sequence - std::uint16_t(s.highest))));
    s.highest = s.begun ? std::max(s.highest, index) : index;
    s.begun = true;
    crypt(key_, salt_, ssrc, index, out.data() + header, out.size() - header);
    Writer rollover;
    rollover.u32(index >> 16);
    out.resize(out.size() + kTag);
    tagOf(authentication_, View(out).first(packet.size()), rollover.out, out.data() + packet.size());
    return out;
}

bool Srtp::open(View packet, Bytes& out)
{
    if (packet.size() < 12 + kTag)
        return false;
    const View body = packet.first(packet.size() - kTag);
    const std::size_t header = rtpHeaderSize(body);
    if (header == 0)
        return false;
    const std::uint16_t sequence = std::uint16_t(packet[2] << 8 | packet[3]);
    const std::uint32_t ssrc = read32(packet.data() + 8);
    const auto it = streams_.find(ssrc);
    if (it == streams_.end() && streams_.size() > 256)
        return false;
    Stream s = it == streams_.end() ? Stream() : it->second;
    std::int64_t guess = sequence;
    if (s.begun)
        guess = std::int64_t(s.highest) + std::int16_t(std::uint16_t(sequence - std::uint16_t(s.highest)));
    if (guess < 0 || !fresh(s, std::uint64_t(guess), false))
        return false;
    Writer rollover;
    rollover.u32(std::uint64_t(guess) >> 16);
    std::uint8_t tag[kTag];
    tagOf(authentication_, body, rollover.out, tag);
    if (!crypto::equalConstantTime(tag, packet.data() + body.size(), kTag))
        return false;
    fresh(s, std::uint64_t(guess), true);
    streams_[ssrc] = s;
    out.assign(body.begin(), body.end());
    crypt(key_, salt_, ssrc, std::uint64_t(guess), out.data() + header, out.size() - header);
    return true;
}

Bytes Srtp::protectControl(View packet)
{
    if (packet.size() < 8)
        return {};
    Writer w;
    w.add(packet);
    const std::uint32_t index = controlIndex_++;
    crypt(controlKey_, controlSalt_, read32(packet.data() + 4), index, w.out.data() + 8, w.out.size() - 8);
    w.u32(0x80000000u | index);
    std::uint8_t tag[kTag];
    tagOf(controlAuthentication_, w.out, {}, tag);
    return std::move(w.add(View(tag)).out);
}

bool Srtp::openControl(View packet, Bytes& out)
{
    if (packet.size() < 8 + 4 + kTag)
        return false;
    const View body = packet.first(packet.size() - kTag);
    std::uint8_t tag[kTag];
    tagOf(controlAuthentication_, body, {}, tag);
    if (!crypto::equalConstantTime(tag, packet.data() + body.size(), kTag))
        return false;
    const std::uint32_t last = read32(body.data() + body.size() - 4), ssrc = read32(packet.data() + 4);
    if (!fresh(controls_[ssrc], last & 0x7fffffffu, true))
        return false;
    out.assign(body.begin(), body.end() - 4);
    if (last & 0x80000000u)
        crypt(controlKey_, controlSalt_, ssrc, last & 0x7fffffffu, out.data() + 8, out.size() - 8);
    return true;
}

}  // namespace webkit::rtc
