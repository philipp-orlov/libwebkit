// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The functions of the filter and backdrop-filter properties (WEBKIT_WITH_FILTERS): blur(), brightness(), drop-shadow()...
#pragma once

#include <cstdint>

#include "css/values.hpp"
#include "webkit/display_list.hpp"

namespace webkit {

struct FilterFunction
{
    enum Type : std::uint8_t { Blur, Brightness, Contrast, Grayscale, HueRotate, Invert, Opacity, Saturate, Sepia, DropShadow };
    Type type = Blur;
    float value = 0;  ///< px (blur), degrees (hue-rotate), else a share: 1 is 100%
    float x = 0, y = 0;  ///< drop-shadow: `value` is its blur
    css::Color color;
};

/// The list of a filter property, in the arena of the style.
struct FilterStyle
{
    const FilterFunction* functions = nullptr;
    int count = 0;
};

/// The primitives that do what the functions say, on sRGB. `reach`: how far they move or spread a pixel.
DisplayFilter filterFor(const FilterStyle& style, float& reach);

}  // namespace webkit
