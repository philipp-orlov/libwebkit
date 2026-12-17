// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/string.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace webkit {

mem::LocalHeap& domHeap()
{
    // Never destroyed: objects that static destructors free at exit still find it.
    static thread_local mem::LocalHeap* heap = new mem::LocalHeap();
    return *heap;
}

std::string asciiLower(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = toAsciiLower(c);
    return out;
}

std::string asciiUpper(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = toAsciiUpper(c);
    return out;
}

bool equalsIgnoringCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (toAsciiLower(a[i]) != toAsciiLower(b[i]))
            return false;
    return true;
}

bool startsWithIgnoringCase(std::string_view s, std::string_view prefix)
{
    return s.size() >= prefix.size() && equalsIgnoringCase(s.substr(0, prefix.size()), prefix);
}

std::string_view trimSpace(std::string_view s)
{
    while (!s.empty() && isAsciiSpace(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && isAsciiSpace(s.back()))
        s.remove_suffix(1);
    return s;
}

void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        cp = 0xFFFD;
    if (cp < 0x80) {
        out += char(cp);
    } else if (cp < 0x800) {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    } else {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}

std::uint32_t nextCodePoint(std::string_view s, std::size_t& i)
{
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        ++i;
        return b0;
    }
    int extra = b0 >= 0xF0 && b0 <= 0xF4 ? 3 : b0 >= 0xE0 ? 2 : b0 >= 0xC2 && b0 < 0xE0 ? 1 : -1;
    if (extra < 0) {
        ++i;
        return 0xFFFD;
    }
    std::uint32_t cp = b0 & (0x3F >> extra);
    for (int k = 1; k <= extra; ++k) {
        if (i + k >= s.size()) {
            ++i;
            return 0xFFFD;
        }
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80) {
            ++i;
            return 0xFFFD;
        }
        cp = (cp << 6) | (b & 0x3F);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) {
        ++i;
        return 0xFFFD;
    }
    i += extra + 1;
    return cp;
}

std::string latin1ToUtf8(std::string_view s)
{
    // The bytes 0x80 to 0x9F of windows-1252.
    static const std::uint16_t high[32] = {0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                           0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D,   0x017D, 0x8F,
                                           0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                           0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178};
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        if (b < 0x80)
            out += ch;
        else
            appendUtf8(out, b < 0xA0 ? high[b - 0x80] : b);
    }
    return out;
}

std::string sanitizeUtf8(std::string_view s)
{
    std::size_t i = 0;
    // The usual case: valid text, returned as it is.
    while (i < s.size()) {
        if (static_cast<unsigned char>(s[i]) < 0x80) {
            ++i;
            continue;
        }
        std::size_t j = i;
        if (nextCodePoint(s, j) == 0xFFFD && !(j - i == 3 && s.substr(i, 3) == "\xEF\xBF\xBD"))
            break;
        i = j;
    }
    if (i == s.size())
        return std::string(s);
    std::string out(s.substr(0, i));
    while (i < s.size())
        appendUtf8(out, nextCodePoint(s, i));
    return out;
}

std::size_t utf16Length(std::string_view s)
{
    std::size_t n = 0;
    for (char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        if ((b & 0xC0) != 0x80)
            n += b >= 0xF0 ? 2 : 1;
    }
    return n;
}

bool parseHtmlInteger(std::string_view s, long& out)
{
    s = trimSpace(s);
    bool negative = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) {
        negative = s[0] == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || !isAsciiDigit(s[0]))
        return false;
    long v = 0;
    for (char c : s) {
        if (!isAsciiDigit(c))
            break;
        if (v > 100000000)
            break;
        v = v * 10 + (c - '0');
    }
    out = negative ? -v : v;
    return true;
}

bool parseHtmlFloat(std::string_view s, double& out)
{
    s = trimSpace(s);
    std::size_t n = 0;
    if (n < s.size() && (s[n] == '-' || s[n] == '+'))
        ++n;
    while (n < s.size() && isAsciiDigit(s[n]))
        ++n;
    if (n < s.size() && s[n] == '.') {
        ++n;
        while (n < s.size() && isAsciiDigit(s[n]))
            ++n;
    }
    if (n < s.size() && (s[n] == 'e' || s[n] == 'E')) {
        std::size_t m = n + 1;
        if (m < s.size() && (s[m] == '-' || s[m] == '+'))
            ++m;
        if (m < s.size() && isAsciiDigit(s[m])) {
            while (m < s.size() && isAsciiDigit(s[m]))
                ++m;
            n = m;
        }
    }
    if (n == 0)
        return false;
    std::string text(s.substr(s[0] == '+' ? 1 : 0, n - (s[0] == '+' ? 1 : 0)));
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str())
        return false;
    out = v;
    return true;
}

std::string formatNumber(double v)
{
    if (std::isnan(v))
        return "NaN";
    if (std::isinf(v))
        return v < 0 ? "-Infinity" : "Infinity";
    if (v == std::floor(v) && std::fabs(v) < 1e15) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.0f", v);
        return std::string(buf) == "-0" ? "0" : buf;
    }
    char buf[64];
    auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

}  // namespace webkit
