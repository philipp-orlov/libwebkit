// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The formats of pixels: what an internal format is in memory, and the way between it and the pixels of the page.

#include <algorithm>
#include <cmath>
#include <cstring>

#include "webgl/renderer.hpp"

namespace webkit::webgl {

namespace {

// The parts of a texel in memory.
enum class Part : std::uint8_t { U8N, S8N, U8, S8, F16, U16, S16, F32, U32, S32, R11G11B10, E5, U1010102N, U1010102, Other };

struct Store
{
    int store;
    Part part;
    int count;
};
const Store kStores[] = {
    {61, Part::U8N, 1},  {63, Part::S8N, 1},  {62, Part::U8, 1},   {64, Part::S8, 1},   {49, Part::U8N, 2},  {51, Part::S8N, 2},
    {50, Part::U8, 2},   {52, Part::S8, 2},   {28, Part::U8N, 4},  {29, Part::U8N, 4},  {31, Part::S8N, 4},  {30, Part::U8, 4},
    {32, Part::S8, 4},   {54, Part::F16, 1},  {57, Part::U16, 1},  {59, Part::S16, 1},  {34, Part::F16, 2},  {36, Part::U16, 2},
    {38, Part::S16, 2},  {10, Part::F16, 4},  {12, Part::U16, 4},  {14, Part::S16, 4},  {41, Part::F32, 1},  {42, Part::U32, 1},
    {43, Part::S32, 1},  {16, Part::F32, 2},  {17, Part::U32, 2},  {18, Part::S32, 2},  {2, Part::F32, 4},   {3, Part::U32, 4},
    {4, Part::S32, 4},   {26, Part::R11G11B10, 3}, {67, Part::E5, 3}, {24, Part::U1010102N, 4}, {25, Part::U1010102, 4}};

Store storeOf(const Format& f)
{
    for (const Store& s : kStores)
        if (s.store == f.store)
            return s;
    return Store{f.store, Part::Other, 0};
}

enum : unsigned {
    kRed = 0x1903, kRgb = 0x1907, kRgba = 0x1908, kLuminance = 0x1909, kLuminanceAlpha = 0x190A, kAlpha = 0x1906, kRg = 0x8227,
    kRedInteger = 0x8D94, kRgInteger = 0x8228, kRgbInteger = 0x8D98, kRgbaInteger = 0x8D99, kDepth = 0x1902, kDepthStencil = 0x84F9,
    kSrgb = 0x8C40, kSrgbAlpha = 0x8C42,
    kByte = 0x1400, kUnsignedByte = 0x1401, kShort = 0x1402, kUnsignedShort = 0x1403, kInt = 0x1404, kUnsignedInt = 0x1405, kFloat = 0x1406,
    kHalf = 0x140B, kHalfOes = 0x8D61, k4444 = 0x8033, k5551 = 0x8034, k565 = 0x8363, k2101010 = 0x8368, k111110 = 0x8C3B, k5999 = 0x8C3E,
    k248 = 0x84FA, kFloat248 = 0x8DAD
};

const Format kFormats[] = {
    // internal, format, store, bytes, kind, renderable, filterable, noAlpha, block, stencil
    {0x8229, kRed, 61, 1, 'f', true, true, false, false, false},           // R8
    {0x8F94, kRed, 63, 1, 'f', false, true, false, false, false},          // R8_SNORM
    {0x822D, kRed, 54, 2, 'f', true, true, false, false, false},           // R16F
    {0x822E, kRed, 41, 4, 'f', true, true, false, false, false},           // R32F
    {0x8232, kRedInteger, 62, 1, 'u', true, false, false, false, false},   // R8UI
    {0x8231, kRedInteger, 64, 1, 'i', true, false, false, false, false},   // R8I
    {0x8234, kRedInteger, 57, 2, 'u', true, false, false, false, false},   // R16UI
    {0x8233, kRedInteger, 59, 2, 'i', true, false, false, false, false},   // R16I
    {0x8236, kRedInteger, 42, 4, 'u', true, false, false, false, false},   // R32UI
    {0x8235, kRedInteger, 43, 4, 'i', true, false, false, false, false},   // R32I
    {0x822B, kRg, 49, 2, 'f', true, true, false, false, false},            // RG8
    {0x8F95, kRg, 51, 2, 'f', false, true, false, false, false},           // RG8_SNORM
    {0x822F, kRg, 34, 4, 'f', true, true, false, false, false},            // RG16F
    {0x8230, kRg, 16, 8, 'f', true, true, false, false, false},            // RG32F
    {0x8238, kRgInteger, 50, 2, 'u', true, false, false, false, false},    // RG8UI
    {0x8237, kRgInteger, 52, 2, 'i', true, false, false, false, false},    // RG8I
    {0x823A, kRgInteger, 36, 4, 'u', true, false, false, false, false},    // RG16UI
    {0x8239, kRgInteger, 38, 4, 'i', true, false, false, false, false},    // RG16I
    {0x823C, kRgInteger, 17, 8, 'u', true, false, false, false, false},    // RG32UI
    {0x823B, kRgInteger, 18, 8, 'i', true, false, false, false, false},    // RG32I
    {0x8051, kRgb, 28, 4, 'f', true, true, true, false, false},            // RGB8
    {0x8C41, kRgb, 29, 4, 'f', false, true, true, false, false},           // SRGB8
    {0x8D62, kRgb, 28, 4, 'f', true, true, true, false, false},            // RGB565
    {0x8F96, kRgb, 31, 4, 'f', false, true, true, false, false},           // RGB8_SNORM
    {0x8C3A, kRgb, 26, 4, 'f', true, true, true, false, false},            // R11F_G11F_B10F
    {0x8C3D, kRgb, 67, 4, 'f', false, true, true, false, false},           // RGB9_E5
    {0x881B, kRgb, 10, 8, 'f', false, true, true, false, false},           // RGB16F
    {0x8815, kRgb, 2, 16, 'f', false, true, true, false, false},           // RGB32F
    {0x8D7D, kRgbInteger, 30, 4, 'u', false, false, true, false, false},   // RGB8UI
    {0x8D8F, kRgbInteger, 32, 4, 'i', false, false, true, false, false},   // RGB8I
    {0x8D77, kRgbInteger, 12, 8, 'u', false, false, true, false, false},   // RGB16UI
    {0x8D89, kRgbInteger, 14, 8, 'i', false, false, true, false, false},   // RGB16I
    {0x8D71, kRgbInteger, 3, 16, 'u', false, false, true, false, false},   // RGB32UI
    {0x8D83, kRgbInteger, 4, 16, 'i', false, false, true, false, false},   // RGB32I
    {0x8058, kRgba, 28, 4, 'f', true, true, false, false, false},          // RGBA8
    {0x8C43, kRgba, 29, 4, 'f', true, true, false, false, false},          // SRGB8_ALPHA8
    {0x8F97, kRgba, 31, 4, 'f', false, true, false, false, false},         // RGBA8_SNORM
    {0x8057, kRgba, 28, 4, 'f', true, true, false, false, false},          // RGB5_A1
    {0x8056, kRgba, 28, 4, 'f', true, true, false, false, false},          // RGBA4
    {0x8059, kRgba, 24, 4, 'f', true, true, false, false, false},          // RGB10_A2
    {0x881A, kRgba, 10, 8, 'f', true, true, false, false, false},          // RGBA16F
    {0x8814, kRgba, 2, 16, 'f', true, true, false, false, false},          // RGBA32F
    {0x8D7C, kRgbaInteger, 30, 4, 'u', true, false, false, false, false},  // RGBA8UI
    {0x8D8E, kRgbaInteger, 32, 4, 'i', true, false, false, false, false},  // RGBA8I
    {0x906F, kRgbaInteger, 25, 4, 'u', true, false, false, false, false},  // RGB10_A2UI
    {0x8D76, kRgbaInteger, 12, 8, 'u', true, false, false, false, false},  // RGBA16UI
    {0x8D88, kRgbaInteger, 14, 8, 'i', true, false, false, false, false},  // RGBA16I
    {0x8D70, kRgbaInteger, 3, 16, 'u', true, false, false, false, false},  // RGBA32UI
    {0x8D82, kRgbaInteger, 4, 16, 'i', true, false, false, false, false},  // RGBA32I
    {0x81A5, kDepth, 44, 4, 'd', true, true, false, false, false},         // DEPTH_COMPONENT16
    {0x81A6, kDepth, 44, 4, 'd', true, true, false, false, false},         // DEPTH_COMPONENT24
    {0x8CAC, kDepth, 39, 4, 'd', true, true, false, false, false},         // DEPTH_COMPONENT32F
    {0x88F0, kDepthStencil, 44, 4, 'd', true, true, false, false, true},   // DEPTH24_STENCIL8
    {0x8CAD, kDepthStencil, 19, 8, 'd', true, true, false, false, true},   // DEPTH32F_STENCIL8
    {0x8D48, 0x1901, 44, 4, 'd', true, false, false, false, true},         // STENCIL_INDEX8
    {0x83F0, kRgb, 71, 8, 'f', false, true, false, true, false},           // S3TC
    {0x83F1, kRgba, 71, 8, 'f', false, true, false, true, false},
    {0x83F2, kRgba, 74, 16, 'f', false, true, false, true, false},
    {0x83F3, kRgba, 77, 16, 'f', false, true, false, true, false},
    {0x8C4C, kRgb, 72, 8, 'f', false, true, false, true, false},
    {0x8C4D, kRgba, 72, 8, 'f', false, true, false, true, false},
    {0x8C4E, kRgba, 75, 16, 'f', false, true, false, true, false},
    {0x8C4F, kRgba, 78, 16, 'f', false, true, false, true, false},
};
// Formats without a size, by the kind of the type.
const Format kUnsized[] = {
    {kRgba, kRgba, 28, 4, 'f', true, true, false, false, false},       {kRgb, kRgb, 28, 4, 'f', true, true, true, false, false},
    {kLuminance, kLuminance, 28, 4, 'f', false, true, false, false, false}, {kLuminanceAlpha, kLuminanceAlpha, 28, 4, 'f', false, true, false, false, false},
    {kAlpha, kAlpha, 28, 4, 'f', false, true, false, false, false},
    {kSrgb, kSrgb, 29, 4, 'f', false, true, true, false, false},       {kSrgbAlpha, kSrgbAlpha, 29, 4, 'f', true, true, false, false, false},
    {kRed, kRed, 61, 1, 'f', true, true, false, false, false},         {kRg, kRg, 49, 2, 'f', true, true, false, false, false}};
const Format kUnsizedHalf[] = {
    {kRgba, kRgba, 10, 8, 'f', true, true, false, false, false},       {kRgb, kRgb, 10, 8, 'f', true, true, true, false, false},
    {kLuminance, kLuminance, 10, 8, 'f', false, true, false, false, false}, {kLuminanceAlpha, kLuminanceAlpha, 10, 8, 'f', false, true, false, false, false},
    {kAlpha, kAlpha, 10, 8, 'f', false, true, false, false, false}};
const Format kUnsizedFloat[] = {
    {kRgba, kRgba, 2, 16, 'f', true, true, false, false, false},       {kRgb, kRgb, 2, 16, 'f', true, true, true, false, false},
    {kLuminance, kLuminance, 2, 16, 'f', false, true, false, false, false}, {kLuminanceAlpha, kLuminanceAlpha, 2, 16, 'f', false, true, false, false, false},
    {kAlpha, kAlpha, 2, 16, 'f', false, true, false, false, false}};
const Format kUnsizedDepth{kDepth, kDepth, 44, 4, 'd', true, true, false, false, false};
const Format kUnsizedDepthStencil{kDepthStencil, kDepthStencil, 44, 4, 'd', true, true, false, false, true};

float fromHalf(std::uint16_t h)
{
    const std::uint32_t sign = std::uint32_t(h & 0x8000) << 16, exponent = (h >> 10) & 31, fraction = h & 1023;
    std::uint32_t bits;
    if (exponent == 31)
        bits = sign | 0x7F800000 | (fraction << 13);
    else if (exponent)
        bits = sign | ((exponent + 112) << 23) | (fraction << 13);
    else
        return (sign ? -1.f : 1.f) * float(fraction) / 16777216.f;
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
std::uint16_t toHalf(float f)
{
    std::uint32_t bits;
    std::memcpy(&bits, &f, 4);
    const std::uint16_t sign = std::uint16_t((bits >> 16) & 0x8000);
    const float a = std::fabs(f);
    if (std::isnan(f))
        return std::uint16_t(sign | 0x7E00);
    if (a >= 65520.f)
        return std::uint16_t(sign | 0x7C00);
    if (a < 6.103515625e-5f)
        return std::uint16_t(sign | std::uint16_t(std::nearbyint(a * 16777216.f)));
    const std::uint32_t rounded = (bits & 0x7FFFFFFF) + 0xFFF + ((bits >> 13) & 1);
    return std::uint16_t(sign | ((rounded >> 13) - (112u << 10)));
}

template <class T>
T load(const std::uint8_t* p)
{
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
template <class T>
void save(std::uint8_t* p, T v)
{
    std::memcpy(p, &v, sizeof v);
}

int partBytes(unsigned type)
{
    switch (type) {
    case kByte: case kUnsignedByte: return 1;
    case kShort: case kUnsignedShort: case kHalf: case kHalfOes: return 2;
    case kInt: case kUnsignedInt: case kFloat: return 4;
    default: return 0;
    }
}
int partCount(unsigned format)
{
    switch (format) {
    case kRed: case kLuminance: case kAlpha: case kRedInteger: case kDepth: return 1;
    case kRg: case kLuminanceAlpha: case kRgInteger: return 2;
    case kRgb: case kRgbInteger: case kSrgb: return 3;
    case kRgba: case kRgbaInteger: case kSrgbAlpha: return 4;
    default: return 0;
    }
}
bool integerFormat(unsigned f) { return f == kRedInteger || f == kRgInteger || f == kRgbInteger || f == kRgbaInteger; }

/// Small floats of 11 and 10 bits.
float fromSmall(std::uint32_t v, int fraction)
{
    const std::uint32_t e = v >> fraction, m = v & ((1u << fraction) - 1);
    const float one = float(1u << fraction);
    return e == 31 ? (m ? NAN : INFINITY) : e ? std::ldexp(1.f + float(m) / one, int(e) - 15) : std::ldexp(float(m) / one, -14);
}
std::uint32_t toSmall(float f, int fraction)
{
    if (!(f > 0))
        return std::isnan(f) ? (31u << fraction) | 1 : 0;
    const std::uint32_t h = std::min<std::uint32_t>(toHalf(f), 0x7C00);
    return h >> (10 - fraction);
}

/// One pixel of the page, as numbers (integers go through a double without a loss).
void readPixel(const std::uint8_t* p, unsigned format, unsigned type, double* c)
{
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    switch (type) {
    case k565: { const unsigned v = load<std::uint16_t>(p); c[0] = (v >> 11) / 31.0, c[1] = ((v >> 5) & 63) / 63.0, c[2] = (v & 31) / 31.0; return; }
    case k4444: { const unsigned v = load<std::uint16_t>(p); for (int i = 0; i < 4; ++i) c[i] = ((v >> (12 - 4 * i)) & 15) / 15.0; return; }
    case k5551: { const unsigned v = load<std::uint16_t>(p); c[0] = (v >> 11) / 31.0, c[1] = ((v >> 6) & 31) / 31.0, c[2] = ((v >> 1) & 31) / 31.0, c[3] = v & 1; return; }
    case k2101010: {
        const std::uint32_t v = load<std::uint32_t>(p);
        const bool n = format != kRgbaInteger;
        for (int i = 0; i < 3; ++i) c[i] = ((v >> (10 * i)) & 1023) / (n ? 1023.0 : 1.0);
        c[3] = (v >> 30) / (n ? 3.0 : 1.0);
        return;
    }
    case k111110: { const std::uint32_t v = load<std::uint32_t>(p); c[0] = fromSmall(v & 2047, 6), c[1] = fromSmall((v >> 11) & 2047, 6), c[2] = fromSmall(v >> 22, 5); return; }
    case k5999: { const std::uint32_t v = load<std::uint32_t>(p); for (int i = 0; i < 3; ++i) c[i] = std::ldexp(double((v >> (9 * i)) & 511), int(v >> 27) - 24); return; }
    default: break;
    }
    double v[4] = {0, 0, 0, 1};
    const int n = partCount(format), size = partBytes(type);
    const bool whole = integerFormat(format);
    for (int i = 0; i < n; ++i, p += size)
        switch (type) {
        case kUnsignedByte: v[i] = whole ? *p : *p / 255.0; break;
        case kByte: v[i] = whole ? std::int8_t(*p) : std::max(std::int8_t(*p) / 127.0, -1.0); break;
        case kUnsignedShort: v[i] = whole ? load<std::uint16_t>(p) : load<std::uint16_t>(p) / 65535.0; break;
        case kShort: v[i] = whole ? load<std::int16_t>(p) : std::max(load<std::int16_t>(p) / 32767.0, -1.0); break;
        case kUnsignedInt: v[i] = whole ? load<std::uint32_t>(p) : load<std::uint32_t>(p) / 4294967295.0; break;
        case kInt: v[i] = load<std::int32_t>(p); break;
        case kHalf: case kHalfOes: v[i] = fromHalf(load<std::uint16_t>(p)); break;
        case kFloat: v[i] = load<float>(p); break;
        default: break;
        }
    if (format == kLuminance || format == kLuminanceAlpha) {
        c[0] = c[1] = c[2] = v[0];
        c[3] = format == kLuminance ? 1 : v[1];
    } else if (format == kAlpha) {
        c[3] = v[0];
    } else {
        std::copy(v, v + 4, c);
    }
}

double clamped(double v, double lo, double hi) { return v >= lo ? std::min(v, hi) : lo; }

void writeTexel(std::uint8_t* p, const Store& s, const double* c)
{
    switch (s.part) {
    case Part::R11G11B10: save(p, toSmall(float(c[0]), 6) | (toSmall(float(c[1]), 6) << 11) | (toSmall(float(c[2]), 5) << 22)); return;
    case Part::E5: {
        double m = 0, v[3];
        for (int i = 0; i < 3; ++i) m = std::max(m, v[i] = clamped(c[i], 0, 65408));
        int e = std::max(-16, m > 0 ? int(std::floor(std::log2(m))) : -16) + 16;
        if (std::floor(m / std::ldexp(1.0, e - 24) + 0.5) >= 512) ++e;
        std::uint32_t bits = std::uint32_t(e) << 27;
        for (int i = 0; i < 3; ++i) bits |= std::uint32_t(std::floor(v[i] / std::ldexp(1.0, e - 24) + 0.5)) << (9 * i);
        save(p, bits);
        return;
    }
    case Part::U1010102N: case Part::U1010102: {
        const bool n = s.part == Part::U1010102N;
        std::uint32_t bits = std::uint32_t(clamped(n ? c[3] * 3 + 0.5 : c[3], 0, 3)) << 30;
        for (int i = 0; i < 3; ++i) bits |= std::uint32_t(clamped(n ? c[i] * 1023 + 0.5 : c[i], 0, 1023)) << (10 * i);
        save(p, bits);
        return;
    }
    default: break;
    }
    for (int i = 0; i < s.count; ++i)
        switch (s.part) {
        case Part::U8N: *p++ = std::uint8_t(clamped(c[i], 0, 1) * 255 + 0.5); break;
        case Part::S8N: *p++ = std::uint8_t(std::int8_t(std::lround(clamped(c[i], -1, 1) * 127))); break;
        case Part::U8: *p++ = std::uint8_t(clamped(c[i], 0, 255)); break;
        case Part::S8: *p++ = std::uint8_t(std::int8_t(clamped(c[i], -128, 127))); break;
        case Part::U16: save(p, std::uint16_t(clamped(c[i], 0, 65535))), p += 2; break;
        case Part::S16: save(p, std::int16_t(clamped(c[i], -32768, 32767))), p += 2; break;
        case Part::F16: save(p, toHalf(float(c[i]))), p += 2; break;
        case Part::F32: save(p, float(c[i])), p += 4; break;
        case Part::U32: save(p, std::uint32_t(clamped(c[i], 0, 4294967295.0))), p += 4; break;
        case Part::S32: save(p, std::int32_t(clamped(c[i], -2147483648.0, 2147483647.0))), p += 4; break;
        default: break;
        }
}

void readTexel(const std::uint8_t* p, const Store& s, double* c)
{
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    switch (s.part) {
    case Part::R11G11B10: readPixel(p, kRgb, k111110, c); return;
    case Part::E5: readPixel(p, kRgb, k5999, c); return;
    case Part::U1010102N: readPixel(p, kRgba, k2101010, c); return;
    case Part::U1010102: readPixel(p, kRgbaInteger, k2101010, c); return;
    default: break;
    }
    for (int i = 0; i < s.count; ++i)
        switch (s.part) {
        case Part::U8N: c[i] = *p++ / 255.0; break;
        case Part::S8N: c[i] = std::max(std::int8_t(*p++) / 127.0, -1.0); break;
        case Part::U8: c[i] = *p++; break;
        case Part::S8: c[i] = std::int8_t(*p++); break;
        case Part::U16: c[i] = load<std::uint16_t>(p), p += 2; break;
        case Part::S16: c[i] = load<std::int16_t>(p), p += 2; break;
        case Part::F16: c[i] = fromHalf(load<std::uint16_t>(p)), p += 2; break;
        case Part::F32: c[i] = load<float>(p), p += 4; break;
        case Part::U32: c[i] = load<std::uint32_t>(p), p += 4; break;
        case Part::S32: c[i] = load<std::int32_t>(p), p += 4; break;
        default: break;
        }
}

/// The parts of the store are the parts of the page's type.
bool sameParts(Part part, unsigned type, bool whole)
{
    switch (part) {
    case Part::U8N: return type == kUnsignedByte && !whole;
    case Part::S8N: return type == kByte && !whole;
    case Part::U8: return type == kUnsignedByte;
    case Part::S8: return type == kByte;
    case Part::F16: return type == kHalf || type == kHalfOes;
    case Part::U16: return type == kUnsignedShort;
    case Part::S16: return type == kShort;
    case Part::F32: return type == kFloat;
    case Part::U32: return type == kUnsignedInt;
    case Part::S32: return type == kInt;
    default: return false;
    }
}

}  // namespace

const Format* formatOf(unsigned internal)
{
    for (const Format& f : kFormats)
        if (f.internal == internal)
            return &f;
    return nullptr;
}

const Format* unsizedFormat(unsigned format, unsigned type)
{
    if (format == kDepth)
        return type == kUnsignedShort || type == kUnsignedInt ? &kUnsizedDepth : nullptr;
    if (format == kDepthStencil)
        return type == k248 ? &kUnsizedDepthStencil : nullptr;
    const auto in = [format](const auto& list) -> const Format* {
        for (const Format& f : list)
            if (f.internal == format)
                return &f;
        return nullptr;
    };
    switch (type) {
    case kUnsignedByte: return in(kUnsized);
    case kFloat: return in(kUnsizedFloat);
    case kHalf: case kHalfOes: return in(kUnsizedHalf);
    case k565: return format == kRgb ? in(kUnsized) : nullptr;
    case k4444: case k5551: return format == kRgba ? in(kUnsized) : nullptr;
    default: return nullptr;
    }
}

unsigned storeType(const Format& f)
{
    switch (storeOf(f).part) {
    case Part::S8N: case Part::S8: return kByte;
    case Part::F16: case Part::R11G11B10: case Part::E5: return kHalf;
    case Part::U16: return kUnsignedShort;
    case Part::S16: return kShort;
    case Part::F32: return kFloat;
    case Part::U32: return kUnsignedInt;
    case Part::S32: return kInt;
    case Part::U1010102N: case Part::U1010102: return k2101010;
    default: return kUnsignedByte;
    }
}

int partsOf(const Format& f)
{
    switch (f.format) {
    case kAlpha: return 8;
    case kLuminance: case kRed: case kRedInteger: return 1;
    case kLuminanceAlpha: return 9;
    case kRg: case kRgInteger: return 3;
    default: return f.noAlpha ? 7 : 15;
    }
}

int pixelBytes(unsigned format, unsigned type)
{
    switch (type) {
    case k565: return format == kRgb ? 2 : 0;
    case k4444: case k5551: return format == kRgba ? 2 : 0;
    case k2101010: return format == kRgba || format == kRgbaInteger ? 4 : 0;
    case k111110: case k5999: return format == kRgb ? 4 : 0;
    case k248: return format == kDepthStencil ? 4 : 0;
    case kFloat248: return format == kDepthStencil ? 8 : 0;
    default: return partBytes(type) * partCount(format);
    }
}

void unpackRow(const std::uint8_t* from, unsigned format, unsigned type, const Format& to, int count, bool premultiply, std::uint8_t* out)
{
    if (to.kind == 'd') {
        // (D24S8 has the depth in the low bits; the page has it in the high ones.)
        for (int i = 0; i < count; ++i) {
            if (type == kUnsignedShort)
                save(out, std::uint32_t(load<std::uint16_t>(from)) << 8 | load<std::uint16_t>(from) >> 8), from += 2, out += 4;
            else if (type == kFloat && to.store == 39)
                save(out, load<float>(from)), from += 4, out += 4;
            else if (type == kFloat248)
                std::memcpy(out, from, 8), from += 8, out += 8;
            else {
                const std::uint32_t v = load<std::uint32_t>(from);
                save(out, type == k248 ? (v >> 8) | (v << 24) : v >> 8), from += 4, out += 4;
            }
        }
        return;
    }
    const Store s = storeOf(to);
    const int bytes = pixelBytes(format, type), parts = partCount(format);
    if (!premultiply && sameParts(s.part, type, integerFormat(format)) && format != kLuminance && format != kLuminanceAlpha && format != kAlpha) {
        if (parts == s.count) {
            std::memcpy(out, from, std::size_t(count) * std::size_t(bytes));
            return;
        }
        if (s.part == Part::U8N && parts == 3) {
            for (int i = 0; i < count; ++i, from += 3, out += 4)
                out[0] = from[0], out[1] = from[1], out[2] = from[2], out[3] = 255;
            return;
        }
    }
    if (s.part == Part::U8N && s.count == 4 && type == kUnsignedByte && !premultiply && parts <= 2) {
        for (int i = 0; i < count; ++i, from += parts, out += 4) {
            const std::uint8_t l = format == kAlpha ? 0 : from[0];
            out[0] = out[1] = out[2] = l;
            out[3] = format == kAlpha ? from[0] : parts == 2 ? from[1] : 255;
        }
        return;
    }
    for (int i = 0; i < count; ++i, from += bytes, out += to.bytes) {
        double c[4];
        readPixel(from, format, type, c);
        if (premultiply)
            for (int k = 0; k < 3; ++k)
                c[k] *= c[3];
        writeTexel(out, s, c);
    }
}

bool packRow(const std::uint8_t* from, const Format& stored, unsigned format, unsigned type, int count, std::uint8_t* out)
{
    const Store s = storeOf(stored);
    const int bytes = pixelBytes(format, type), parts = partCount(format);
    if (s.part == Part::Other || !bytes || integerFormat(format) != (stored.kind == 'i' || stored.kind == 'u'))
        return false;
    if (parts == s.count && sameParts(s.part, type, integerFormat(format))) {
        std::memcpy(out, from, std::size_t(count) * std::size_t(bytes));
        return true;
    }
    int store = 0;
    switch (type) {
    case kUnsignedByte: store = integerFormat(format) ? 30 : 28; break;
    case kByte: store = integerFormat(format) ? 32 : 31; break;
    case kFloat: store = 2; break;
    case kHalf: case kHalfOes: store = 10; break;
    case kUnsignedShort: store = 12; break;
    case kShort: store = 14; break;
    case kUnsignedInt: store = 3; break;
    case kInt: store = 4; break;
    case k2101010: store = integerFormat(format) ? 25 : 24; break;
    case k111110: store = 26; break;
    case k565: case k4444: case k5551: break;
    default: return false;
    }
    for (int i = 0; i < count; ++i, from += stored.bytes, out += bytes) {
        double c[4];
        readTexel(from, s, c);
        if (format == kAlpha)
            c[0] = c[3];
        if (format == kLuminanceAlpha)
            c[1] = c[3];
        if (type == k565)
            save(out, std::uint16_t((std::lround(clamped(c[0], 0, 1) * 31) << 11) | (std::lround(clamped(c[1], 0, 1) * 63) << 5) | std::lround(clamped(c[2], 0, 1) * 31)));
        else if (type == k4444)
            save(out, std::uint16_t((std::lround(clamped(c[0], 0, 1) * 15) << 12) | (std::lround(clamped(c[1], 0, 1) * 15) << 8) |
                                    (std::lround(clamped(c[2], 0, 1) * 15) << 4) | std::lround(clamped(c[3], 0, 1) * 15)));
        else if (type == k5551)
            save(out, std::uint16_t((std::lround(clamped(c[0], 0, 1) * 31) << 11) | (std::lround(clamped(c[1], 0, 1) * 31) << 6) |
                                    (std::lround(clamped(c[2], 0, 1) * 31) << 1) | std::lround(clamped(c[3], 0, 1))));
        else {
            Format to;
            to.store = store;
            Store want = storeOf(to);
            if (parts)
                want.count = std::min(want.count, parts);
            writeTexel(out, want, c);
        }
    }
    return true;
}

bool Texture::complete(const SamplerValues& s, bool webgl2, int linear) const
{
    const int base = immutableLevels ? std::min(baseLevel, immutableLevels - 1) : baseLevel;
    const Level* first = level(0, base);
    if (!first || first->width <= 0 || first->height <= 0 || first->depth <= 0)
        return false;
    const bool mips = s.minFilter >= 0x2700;
    const auto power = [](int v) { return (v & (v - 1)) == 0; };
    if (!webgl2 && !(power(first->width) && power(first->height)) && (mips || s.wrapS != 0x812F || s.wrapT != 0x812F))
        return false;
    if ((first->format->kind == 'i' || first->format->kind == 'u') &&
        (s.magFilter != 0x2600 || (s.minFilter != 0x2600 && s.minFilter != 0x2700)))
        return false;
    const unsigned part = first->format->kind == 'f' && !first->format->block ? storeType(*first->format) : 0;
    if ((s.magFilter != 0x2600 || (s.minFilter != 0x2600 && s.minFilter != 0x2700)) && ((part == kFloat && !(linear & 4)) || (part == kHalf && !(linear & 2))))
        return false;
    int count = 1;
    if (mips)
        for (int m = std::max({first->width, first->height, target == 0x806F ? first->depth : 1}); m > 1; m >>= 1)
            ++count;
    const int last = std::min(immutableLevels ? immutableLevels - 1 : 1000, std::min(base + count - 1, mips ? std::max(maxLevel, base) : base));
    for (int face = 0; face < faces(); ++face)
        for (int n = base; n <= last; ++n) {
            const Level* l = level(face, n);
            const int k = n - base;
            if (!l || l->format != first->format || l->width != std::max(1, first->width >> k) || l->height != std::max(1, first->height >> k) ||
                (target == 0x806F && l->depth != std::max(1, first->depth >> k)))
                return false;
        }
    return target != 0x8513 || first->width == first->height;
}

unsigned Framebuffer::status(bool webgl2) const
{
    int width = -1, height = -1, samples = -1;
    bool any = false, sizes = true, sameSamples = true;
    if (!webgl2) {
        int used = 0;
        for (int i = 0; i < 3; ++i) {
            if (!places[i].texture)
                continue;
            ++used;
            const Level* l = places[i].image();
            const bool only = l && l->format->internal == 0x8D48;  // (STENCIL_INDEX8)
            if (!l || l->format->kind != 'd' || (i == 0 ? l->format->stencil : i == 1 ? !only : !l->format->stencil || only))
                return 0x8CD6;
        }
        if (used > 1)
            return 0x8CDD;
    }
    const auto check = [&](const Attachment& a, bool depthPlace, bool stencilPlace) {
        if (!a.texture)
            return true;
        const Level* l = a.image();
        if (!l || l->width <= 0 || l->height <= 0 || !l->format->renderable)
            return false;
        if ((l->format->kind == 'd') != (depthPlace || stencilPlace))
            return false;
        if (stencilPlace && !l->format->stencil)
            return false;
        if (depthPlace && l->format->internal == 0x8D48)
            return false;
        // (A face of a cube: the cube has all its faces.)
        if (a.texture->target == 0x8513)
            for (int face = 0; face < 6; ++face)
                if (const Level* o = a.texture->level(face, a.level); !o || o->width != l->width || o->height != l->height || o->format != l->format)
                    return false;
        any = true;
        if (width >= 0 && (l->width != width || l->height != height))
            sizes = false;
        if (samples >= 0 && samples != a.texture->samples)
            sameSamples = false;
        width = l->width, height = l->height, samples = a.texture->samples;
        return true;
    };
    for (const Attachment& a : color)
        if (!check(a, false, false))
            return 0x8CD6;
    if (!check(depth, true, false) || !check(stencil, false, true))
        return 0x8CD6;
    if (!any)
        return 0x8CD7;
    if (!sizes)
        return 0x8CD9;
    if (!sameSamples)
        return 0x8D56;
    if (depth.texture && stencil.texture && depth.texture != stencil.texture)
        return 0x8CDD;
    // One image at two places.
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < i; ++k)
            if (color[i].texture && color[i].texture == color[k].texture && color[i].face == color[k].face && color[i].level == color[k].level && color[i].layer == color[k].layer)
                return 0x8CDD;
    return 0x8CD5;
}

}  // namespace webkit::webgl
