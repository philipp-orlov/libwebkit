// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The primitives of an SVG filter on a picture (Filter Effects Module Level 1).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "webkit/display_list.hpp"

namespace webkit {

namespace {

using Type = DisplayFilter::Type;

/// A picture: premultiplied R, G, B, A for each pixel, each from 0 to 1.
using Picture = std::vector<float>;

struct Area
{
    int l, t, r, b;
};

struct Run
{
    int width, height;
    std::size_t size() const { return std::size_t(width) * std::size_t(height) * 4; }
};

float toLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

/// One pass of a box blur of `size` pixels along a row or a column: the box of the pixel i covers i - left to
/// i - left + size - 1.
void box(const float* in, float* out, int count, int stride, int size, int left)
{
    if (size <= 1) {
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c)
                out[i * stride + c] = in[i * stride + c];
        return;
    }
    float sum[4] = {0, 0, 0, 0};
    const float scale = 1 / float(size);
    // The box of the pixel 0: from -left to size - 1 - left.
    for (int k = std::max(0, -left); k <= std::min(count - 1, size - 1 - left); ++k)
        for (int c = 0; c < 4; ++c)
            sum[c] += in[k * stride + c];
    for (int i = 0; i < count; ++i) {
        for (int c = 0; c < 4; ++c)
            out[i * stride + c] = sum[c] * scale;
        const int gone = i - left, next = i - left + size;
        for (int c = 0; c < 4; ++c) {
            if (gone >= 0 && gone < count)
                sum[c] -= in[gone * stride + c];
            if (next >= 0 && next < count)
                sum[c] += in[next * stride + c];
        }
    }
}

/// A Gaussian blur along one axis: three box blurs for a deviation of 2 pixels or more (as the specification says),
/// else the kernel itself.
void blurAxis(Picture& p, const Run& run, bool vertical, float deviation)
{
    if (deviation <= 0.05f)
        return;
    const int count = vertical ? run.height : run.width, lines = vertical ? run.width : run.height;
    const int stride = vertical ? run.width * 4 : 4, step = vertical ? 4 : run.width * 4;
    std::vector<float> a(std::size_t(count) * 4), b(std::size_t(count) * 4);
    if (deviation >= 2) {
        const int d = int(std::floor(deviation * 3 * std::sqrt(2 * 3.14159265f) / 4 + 0.5f));
        for (int line = 0; line < lines; ++line) {
            float* at = p.data() + std::size_t(line) * step;
            for (int i = 0; i < count; ++i)
                for (int c = 0; c < 4; ++c)
                    a[std::size_t(i) * 4 + c] = at[std::size_t(i) * stride + c];
            if (d % 2) {
                box(a.data(), b.data(), count, 4, d, d / 2);
                box(b.data(), a.data(), count, 4, d, d / 2);
                box(a.data(), b.data(), count, 4, d, d / 2);
            } else {
                box(a.data(), b.data(), count, 4, d, d / 2);
                box(b.data(), a.data(), count, 4, d, d / 2 - 1);
                box(a.data(), b.data(), count, 4, d + 1, d / 2);
            }
            for (int i = 0; i < count; ++i)
                for (int c = 0; c < 4; ++c)
                    at[std::size_t(i) * stride + c] = b[std::size_t(i) * 4 + c];
        }
        return;
    }
    const int radius = int(std::ceil(deviation * 3));
    std::vector<float> kernel(std::size_t(2 * radius + 1));
    float total = 0;
    for (int k = -radius; k <= radius; ++k)
        total += kernel[std::size_t(k + radius)] = std::exp(-float(k * k) / (2 * deviation * deviation));
    for (float& k : kernel)
        k /= total;
    for (int line = 0; line < lines; ++line) {
        float* at = p.data() + std::size_t(line) * step;
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c)
                a[std::size_t(i) * 4 + c] = at[std::size_t(i) * stride + c];
        for (int i = 0; i < count; ++i) {
            float sum[4] = {0, 0, 0, 0};
            for (int k = std::max(-radius, -i); k <= std::min(radius, count - 1 - i); ++k)
                for (int c = 0; c < 4; ++c)
                    sum[c] += a[std::size_t(i + k) * 4 + c] * kernel[std::size_t(k + radius)];
            for (int c = 0; c < 4; ++c)
                at[std::size_t(i) * stride + c] = sum[c];
        }
    }
}

/// The picture moved by whole pixels.
void move(const Picture& in, Picture& out, const Run& run, int dx, int dy)
{
    std::fill(out.begin(), out.end(), 0.f);
    for (int y = std::max(0, dy); y < std::min(run.height, run.height + dy); ++y) {
        const int x0 = std::max(0, dx), x1 = std::min(run.width, run.width + dx);
        if (x0 < x1)
            std::copy(in.begin() + (std::size_t(y - dy) * run.width + (x0 - dx)) * 4, in.begin() + (std::size_t(y - dy) * run.width + (x1 - dx)) * 4,
                      out.begin() + (std::size_t(y) * run.width + x0) * 4);
    }
}

/// The smallest (erode) or the largest (dilate) value in a window of 2 * radius + 1 pixels along one axis.
void morph(Picture& p, const Run& run, bool vertical, int radius, bool dilate)
{
    if (radius <= 0)
        return;
    const int count = vertical ? run.height : run.width, lines = vertical ? run.width : run.height;
    const int stride = vertical ? run.width * 4 : 4, step = vertical ? 4 : run.width * 4;
    std::vector<float> a(std::size_t(count) * 4);
    for (int line = 0; line < lines; ++line) {
        float* at = p.data() + std::size_t(line) * step;
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c)
                a[std::size_t(i) * 4 + c] = at[std::size_t(i) * stride + c];
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c) {
                // (Outside the picture is transparent black.)
                float v = i - radius < 0 || i + radius >= count ? 0 : dilate ? 0 : 1;
                for (int k = std::max(0, i - radius); k <= std::min(count - 1, i + radius); ++k)
                    v = dilate ? std::max(v, a[std::size_t(k) * 4 + c]) : std::min(v, a[std::size_t(k) * 4 + c]);
                at[std::size_t(i) * stride + c] = v;
            }
    }
}

/// A function of feComponentTransfer on a value from 0 to 1. `f`: the type, the count, the numbers.
float transfer(const float* f, float v)
{
    const int type = int(f[0]), n = int(f[1]);
    const float* t = f + 2;
    switch (type) {
    case 1: {
        if (n < 1)
            return v;
        const int k = std::min(int(v * float(n - 1)), std::max(0, n - 2));
        return n == 1 ? t[0] : t[k] + (v * float(n - 1) - float(k)) * (t[k + 1] - t[k]);
    }
    case 2: return n < 1 ? v : t[std::min(int(v * float(n)), n - 1)];
    case 3: return n < 2 ? v : t[0] * v + t[1];
    case 4: return n < 3 ? v : t[0] * std::pow(v, t[1]) + t[2];
    default: return v;
    }
}

}  // namespace

void runFilter(const DisplayFilter& filter, float* pixels, int width, int height, const float m[6])
{
    if (width <= 0 || height <= 0 || filter.primitives.empty())
        return;
    const Run run{width, height};
    const std::size_t count = std::size_t(width) * std::size_t(height);
    // The lengths of the user space in pixels (the filter has no turn of its own: the axes of the picture).
    const float scaleX = std::hypot(m[0], m[1]), scaleY = std::hypot(m[2], m[3]);
    const Picture source(pixels, pixels + run.size());
    const auto premultiplied = [&](RGBA color, float out[4]) {
        const float a = float(color.a) / 255;
        const std::uint8_t rgb[3] = {color.r, color.g, color.b};
        for (int c = 0; c < 3; ++c)
            out[c] = (filter.linear ? toLinear(float(rgb[c]) / 255) : float(rgb[c]) / 255) * a;
        out[3] = a;
    };
    std::vector<Picture> results(filter.primitives.size());
    Picture alpha;  // of the source, made when a primitive asks for it
    const auto input = [&](std::int32_t index, std::size_t self) -> const Picture& {
        if (index >= 0 && std::size_t(index) < self)
            return results[std::size_t(index)];
        if (index == DisplayFilter::kSourceAlpha) {
            if (alpha.empty()) {
                alpha.assign(run.size(), 0.f);
                for (std::size_t i = 0; i < count; ++i)
                    alpha[i * 4 + 3] = source[i * 4 + 3];
            }
            return alpha;
        }
        return source;
    };
    const auto over = [&](Picture& bottom, const Picture& top) {
        for (std::size_t i = 0; i < count; ++i) {
            const float keep = 1 - top[i * 4 + 3];
            for (int c = 0; c < 4; ++c)
                bottom[i * 4 + c] = top[i * 4 + c] + bottom[i * 4 + c] * keep;
        }
    };
    for (std::size_t k = 0; k < filter.primitives.size(); ++k) {
        const DisplayFilter::Primitive& f = filter.primitives[k];
        Picture& out = results[k];
        const Picture& in = input(f.in, k);
        switch (f.type) {
        case Type::Blur:
            out = in;
            blurAxis(out, run, false, f.v[0] * scaleX);
            blurAxis(out, run, true, f.v[1] * scaleY);
            break;
        case Type::Offset:
            out.resize(run.size());
            move(in, out, run, int(std::lround(m[0] * f.v[0] + m[2] * f.v[1])), int(std::lround(m[1] * f.v[0] + m[3] * f.v[1])));
            break;
        case Type::Flood: {
            float color[4];
            premultiplied(f.color, color);
            out.resize(run.size());
            for (std::size_t i = 0; i < count; ++i)
                std::copy(color, color + 4, out.begin() + i * 4);
            break;
        }
        case Type::ColorMatrix:
        case Type::Transfer: {
            out.resize(run.size());
            const float* functions[4] = {nullptr, nullptr, nullptr, nullptr};
            if (f.type == Type::Transfer) {
                std::size_t at = f.begin;
                for (int c = 0; c < 4 && at + 2 <= filter.values.size() && at + 2 + std::size_t(filter.values[at + 1]) <= filter.values.size(); ++c) {
                    functions[c] = filter.values.data() + at;
                    at += 2 + std::size_t(filter.values[at + 1]);
                }
            }
            for (std::size_t i = 0; i < count; ++i) {
                const float* p = in.data() + i * 4;
                float v[4] = {0, 0, 0, p[3]}, r[4];
                if (p[3] > 0)
                    for (int c = 0; c < 3; ++c)
                        v[c] = std::min(1.f, p[c] / p[3]);
                for (int c = 0; c < 4; ++c) {
                    if (f.type == Type::Transfer)
                        r[c] = functions[c] ? transfer(functions[c], v[c]) : v[c];
                    else
                        r[c] = f.v[c * 5] * v[0] + f.v[c * 5 + 1] * v[1] + f.v[c * 5 + 2] * v[2] + f.v[c * 5 + 3] * v[3] + f.v[c * 5 + 4];
                    r[c] = std::clamp(r[c], 0.f, 1.f);
                }
                float* o = out.data() + i * 4;
                o[0] = r[0] * r[3], o[1] = r[1] * r[3], o[2] = r[2] * r[3], o[3] = r[3];
            }
            break;
        }
        case Type::Composite: {
            const Picture& below = input(f.in2, k);
            out.resize(run.size());
            for (std::size_t i = 0; i < count; ++i) {
                const float* a = in.data() + i * 4;
                const float* b = below.data() + i * 4;
                float* o = out.data() + i * 4;
                float fa = 1, fb = 0;  // the shares of `in` and of `in2`
                switch (f.mode) {
                case 0: fb = 1 - a[3]; break;
                case 1: fa = b[3]; break;
                case 2: fa = 1 - b[3]; break;
                case 3: fa = b[3], fb = 1 - a[3]; break;
                case 4: fa = 1 - b[3], fb = 1 - a[3]; break;
                default: break;
                }
                for (int c = 0; c < 4; ++c)
                    o[c] = f.mode == 5 ? std::clamp(f.v[0] * a[c] * b[c] + f.v[1] * a[c] + f.v[2] * b[c] + f.v[3], 0.f, 1.f)
                                       : std::min(1.f, a[c] * fa + b[c] * fb);
                if (f.mode == 5)
                    for (int c = 0; c < 3; ++c)
                        o[c] = std::min(o[c], o[3]);
            }
            break;
        }
        case Type::Merge:
            out.assign(run.size(), 0.f);
            for (std::uint32_t i = 0; i < f.count && f.begin + i < filter.values.size(); ++i)
                over(out, input(std::int32_t(filter.values[f.begin + i]), k));
            break;
        case Type::Blend: {
            const Picture& below = input(f.in2, k);
            out.resize(run.size());
            for (std::size_t i = 0; i < count; ++i) {
                const float* a = in.data() + i * 4;
                const float* b = below.data() + i * 4;
                float* o = out.data() + i * 4;
                for (int c = 0; c < 3; ++c) {
                    const float normal = a[c] + b[c] * (1 - a[3]), other = b[c] + a[c] * (1 - b[3]);
                    switch (f.mode) {
                    case 1: o[c] = (1 - a[3]) * b[c] + (1 - b[3]) * a[c] + a[c] * b[c]; break;
                    case 2: o[c] = b[c] + a[c] - a[c] * b[c]; break;
                    case 3: o[c] = std::min(normal, other); break;
                    case 4: o[c] = std::max(normal, other); break;
                    default: o[c] = normal; break;
                    }
                }
                o[3] = a[3] + b[3] - a[3] * b[3];
            }
            break;
        }
        case Type::DropShadow: {
            // The alpha of the input, blurred and moved, in the color; the input over it.
            Picture shadow(run.size(), 0.f);
            for (std::size_t i = 0; i < count; ++i)
                shadow[i * 4 + 3] = in[i * 4 + 3];
            blurAxis(shadow, run, false, f.v[0] * scaleX);
            blurAxis(shadow, run, true, f.v[1] * scaleY);
            out.resize(run.size());
            move(shadow, out, run, int(std::lround(m[0] * f.v[2] + m[2] * f.v[3])), int(std::lround(m[1] * f.v[2] + m[3] * f.v[3])));
            float color[4];
            premultiplied(f.color, color);
            for (std::size_t i = 0; i < count; ++i) {
                const float a = out[i * 4 + 3];
                for (int c = 0; c < 4; ++c)
                    out[i * 4 + c] = color[c] * a;
            }
            over(out, in);
            break;
        }
        case Type::Morphology:
            out = in;
            morph(out, run, false, int(std::lround(f.v[0] * scaleX)), f.mode == 1);
            morph(out, run, true, int(std::lround(f.v[1] * scaleY)), f.mode == 1);
            break;
        }
        if (f.bounded) {
            // Nothing of the result shows outside the area of the primitive.
            float l = 1e30f, t = 1e30f, r = -1e30f, b = -1e30f;
            for (const float x : {f.x, f.x + f.w})
                for (const float y : {f.y, f.y + f.h}) {
                    const float px = m[0] * x + m[2] * y + m[4], py = m[1] * x + m[3] * y + m[5];
                    l = std::min(l, px), t = std::min(t, py), r = std::max(r, px), b = std::max(b, py);
                }
            const Area area{int(std::lround(l)), int(std::lround(t)), int(std::lround(r)), int(std::lround(b))};
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x)
                    if (x < area.l || x >= area.r || y < area.t || y >= area.b)
                        std::fill_n(out.begin() + (std::size_t(y) * width + x) * 4, 4, 0.f);
        }
    }
    std::copy(results.back().begin(), results.back().end(), pixels);
}

}  // namespace webkit
