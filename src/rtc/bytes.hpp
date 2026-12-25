// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Reading and writing the packets of WebRTC: numbers in network order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace webkit::rtc {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

/// Reads from the front. After a read past the end `ok` is false, and all reads give 0 or nothing.
struct Reader
{
    View left;
    bool ok = true;

    explicit Reader(View v) : left(v) {}
    View take(std::size_t count)
    {
        if (count > left.size()) {
            ok = false;
            left = {};
            return {};
        }
        const View out = left.first(count);
        left = left.subspan(count);
        return out;
    }
    std::uint64_t number(int bytes)
    {
        std::uint64_t v = 0;
        for (const std::uint8_t b : take(std::size_t(bytes)))
            v = v << 8 | b;
        return v;
    }
    std::uint8_t u8() { return std::uint8_t(number(1)); }
    std::uint16_t u16() { return std::uint16_t(number(2)); }
    std::uint32_t u32() { return std::uint32_t(number(4)); }
    bool empty() const { return left.empty(); }
};

struct Writer
{
    Bytes out;

    Writer& number(std::uint64_t v, int bytes)
    {
        for (int shift = 8 * (bytes - 1); shift >= 0; shift -= 8)
            out.push_back(std::uint8_t(v >> shift));
        return *this;
    }
    Writer& u8(std::uint64_t v) { return number(v, 1); }
    Writer& u16(std::uint64_t v) { return number(v, 2); }
    Writer& u32(std::uint64_t v) { return number(v, 4); }
    Writer& add(View v)
    {
        out.insert(out.end(), v.begin(), v.end());
        return *this;
    }
    Writer& add(std::string_view v) { return add(View(reinterpret_cast<const std::uint8_t*>(v.data()), v.size())); }
    /// The bytes with their count before them.
    Writer& sized(View v, int bytes) { return number(v.size(), bytes).add(v); }
    void patch(std::size_t at, std::uint64_t v, int bytes)
    {
        for (int i = bytes - 1; i >= 0; --i, v >>= 8)
            out[at + std::size_t(i)] = std::uint8_t(v);
    }
};

inline View viewOf(std::string_view s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }
inline std::string_view textOf(View v) { return {reinterpret_cast<const char*>(v.data()), v.size()}; }

}  // namespace webkit::rtc
