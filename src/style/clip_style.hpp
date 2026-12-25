// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The value of clip-path on a box (WEBKIT_WITH_CLIP_PATH).
#pragma once

#include <cstdint>

#include "css/values.hpp"

namespace webkit {

/// In the arena of the style.
struct ClipShape
{
    enum Type : std::uint8_t { Box, Inset, Circle, Ellipse, Polygon, Path, Url };
    enum Area : std::uint8_t { BorderBox, PaddingBox, ContentBox, MarginBox };
    Type type = Box;
    Area area = BorderBox;
    bool evenOdd = false;
    /// Inset: the top, right, bottom and left, then the horizontal and the vertical radii of the corners from the top left
    /// one. Circle: r, x, y. Ellipse: rx, ry, x, y (a radius: auto is closest-side, None is farthest-side). Polygon: x, y...
    const css::Length* lengths = nullptr;
    int count = 0;
    const char* text = nullptr;  ///< Path: the data. Url: the id
};

}  // namespace webkit
