// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Strings of the DOM, and the small text helpers the parsers share. All text inside the engine is UTF-8.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "base/heap.hpp"

namespace webkit {

/// An owned UTF-8 string in the DOM heap. Moves with memcpy, so it can live in an HVec.
class DomString
{
public:
    DomString() = default;
    explicit DomString(std::string_view s) { assign(s); }
    DomString(const DomString& o) { assign(o.view()); }
    DomString& operator=(const DomString& o)
    {
        if (this != &o)
            assign(o.view());
        return *this;
    }
    DomString(DomString&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) { o.data_ = nullptr, o.size_ = o.cap_ = 0; }
    DomString& operator=(DomString&& o) noexcept
    {
        if (this != &o) {
            domFree(data_, cap_);
            data_ = o.data_, size_ = o.size_, cap_ = o.cap_;
            o.data_ = nullptr, o.size_ = o.cap_ = 0;
        }
        return *this;
    }
    ~DomString() { domFree(data_, cap_); }

    void assign(std::string_view s)
    {
        if (s.size() > cap_) {
            domFree(data_, cap_);
            cap_ = std::uint32_t(s.size() < 16 ? 16 : s.size());
            data_ = static_cast<char*>(domAllocate(cap_));
        }
        if (!s.empty())
            std::memcpy(data_, s.data(), s.size());
        size_ = std::uint32_t(s.size());
    }
    void append(std::string_view s)
    {
        if (size_ + s.size() > cap_) {
            std::uint32_t cap = cap_ ? cap_ : 16;
            while (cap < size_ + s.size())
                cap *= 2;
            char* data = static_cast<char*>(domAllocate(cap));
            if (size_)
                std::memcpy(data, data_, size_);
            domFree(data_, cap_);
            data_ = data;
            cap_ = cap;
        }
        if (!s.empty())
            std::memcpy(data_ + size_, s.data(), s.size());
        size_ += std::uint32_t(s.size());
    }
    void clear() noexcept { size_ = 0; }

    std::string_view view() const noexcept { return {data_ ? data_ : "", size_}; }
    std::string str() const { return std::string(view()); }
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

private:
    char* data_ = nullptr;
    std::uint32_t size_ = 0;
    std::uint32_t cap_ = 0;
};

inline bool isAsciiSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
inline bool isAsciiAlpha(char c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }
inline bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }
inline bool isAsciiHex(char c) { return isAsciiDigit(c) || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f'); }
inline char toAsciiLower(char c) { return c >= 'A' && c <= 'Z' ? char(c | 0x20) : c; }
inline char toAsciiUpper(char c) { return c >= 'a' && c <= 'z' ? char(c & ~0x20) : c; }
inline int hexValue(char c) { return isAsciiDigit(c) ? c - '0' : (c | 0x20) - 'a' + 10; }

std::string asciiLower(std::string_view s);
std::string asciiUpper(std::string_view s);
bool equalsIgnoringCase(std::string_view a, std::string_view b);
bool startsWithIgnoringCase(std::string_view s, std::string_view prefix);
std::string_view trimSpace(std::string_view s);
/// Split at ASCII white space; `f(std::string_view token)` for each token.
template <class F>
void forEachToken(std::string_view s, F&& f)
{
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && isAsciiSpace(s[i]))
            ++i;
        std::size_t start = i;
        while (i < s.size() && !isAsciiSpace(s[i]))
            ++i;
        if (i > start)
            f(s.substr(start, i - start));
    }
}

/// Append the UTF-8 form of a code point (U+FFFD for a bad one).
void appendUtf8(std::string& out, std::uint32_t cp);
/// Decode one code point at `i` and move past it; U+FFFD for a bad sequence.
std::uint32_t nextCodePoint(std::string_view s, std::size_t& i);
/// Windows-1252 (and so ISO-8859-1, as the encoding standard treats it) to UTF-8.
std::string latin1ToUtf8(std::string_view s);
/// Replace bad UTF-8 sequences with U+FFFD.
std::string sanitizeUtf8(std::string_view s);
/// The number of UTF-16 code units of a UTF-8 string, as JavaScript counts length.
std::size_t utf16Length(std::string_view s);

/// HTML's rules for integers and floating-point numbers in attributes.
bool parseHtmlInteger(std::string_view s, long& out);
bool parseHtmlFloat(std::string_view s, double& out);
/// A double as JavaScript prints it (shortest form).
std::string formatNumber(double v);

}  // namespace webkit
