// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "style/filter_style.hpp"

#include <algorithm>
#include <cmath>

namespace webkit {

DisplayFilter filterFor(const FilterStyle& style, float& reach)
{
    using F = FilterFunction;
    DisplayFilter out;
    out.linear = false;
    reach = 0;
    for (int i = 0; i < style.count; ++i) {
        const F& f = style.functions[i];
        DisplayFilter::Primitive p;
        p.in = i - 1;  // (-1 is kSource)
        if (f.type == F::Blur) {
            p.v[0] = p.v[1] = f.value;
            reach += 3 * f.value;
            out.primitives.push_back(p);
            continue;
        }
        if (f.type == F::DropShadow) {
            p.type = DisplayFilter::Type::DropShadow;
            p.v[0] = p.v[1] = f.value;
            p.v[2] = f.x;
            p.v[3] = f.y;
            p.color = RGBA{f.color.r, f.color.g, f.color.b, f.color.a};
            reach += 3 * f.value + std::max(std::abs(f.x), std::abs(f.y));
            out.primitives.push_back(p);
            continue;
        }
        // The matrices of Filter Effects Module Level 1, section 13.
        p.type = DisplayFilter::Type::ColorMatrix;
        const float a = f.value, b = 1 - std::min(1.f, f.value);
        float rgb[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        float add = 0, alpha = 1;
        const auto set = [&](std::initializer_list<float> v) { std::copy(v.begin(), v.end(), rgb); };
        switch (f.type) {
        case F::Brightness: set({a, 0, 0, 0, a, 0, 0, 0, a}); break;
        case F::Contrast:
            set({a, 0, 0, 0, a, 0, 0, 0, a});
            add = 0.5f - 0.5f * a;
            break;
        case F::Invert: {
            const float v = std::min(1.f, a);
            set({1 - 2 * v, 0, 0, 0, 1 - 2 * v, 0, 0, 0, 1 - 2 * v});
            add = v;
            break;
        }
        case F::Opacity: alpha = std::min(1.f, a); break;
        case F::Grayscale:
            set({0.2126f + 0.7874f * b, 0.7152f - 0.7152f * b, 0.0722f - 0.0722f * b, 0.2126f - 0.2126f * b, 0.7152f + 0.2848f * b,
                 0.0722f - 0.0722f * b, 0.2126f - 0.2126f * b, 0.7152f - 0.7152f * b, 0.0722f + 0.9278f * b});
            break;
        case F::Sepia:
            set({0.393f + 0.607f * b, 0.769f - 0.769f * b, 0.189f - 0.189f * b, 0.349f - 0.349f * b, 0.686f + 0.314f * b, 0.168f - 0.168f * b,
                 0.272f - 0.272f * b, 0.534f - 0.534f * b, 0.131f + 0.869f * b});
            break;
        case F::Saturate:
            set({0.213f + 0.787f * a, 0.715f - 0.715f * a, 0.072f - 0.072f * a, 0.213f - 0.213f * a, 0.715f + 0.285f * a, 0.072f - 0.072f * a,
                 0.213f - 0.213f * a, 0.715f - 0.715f * a, 0.072f + 0.928f * a});
            break;
        case F::HueRotate: {
            const float c = std::cos(a * 3.14159265f / 180), s = std::sin(a * 3.14159265f / 180);
            set({0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f,
                 0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f,
                 0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f});
            break;
        }
        default: break;
        }
        for (int row = 0; row < 3; ++row) {
            for (int column = 0; column < 3; ++column)
                p.v[row * 5 + column] = rgb[row * 3 + column];
            p.v[row * 5 + 4] = add;
        }
        p.v[18] = alpha;
        out.primitives.push_back(p);
    }
    return out;
}

}  // namespace webkit
