// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Painting: from the box tree to a display list in paint order (backgrounds, borders, text, images, form controls),
// with the stacking of positioned boxes, opacity, transforms and overflow clips.
#pragma once

#include <functional>

#include "layout/layout.hpp"
#include "webkit/display_list.hpp"

namespace webkit {

struct PaintOptions
{
    float viewportWidth = 0;
    float viewportHeight = 0;
    float scrollX = 0;
    float scrollY = 0;
    const Element* focused = nullptr;
    bool caretVisible = false;
    /// The decoded image of a URL, or null while it loads.
    std::function<std::shared_ptr<platform::Image>(const char* url)> image;
    /// The display list of the page of an <iframe>, or null.
    std::function<const DisplayList*(const Element& iframe)> frame;
    /// A canvas with no background stays transparent (the page of a frame), not white.
    bool transparentCanvas = false;
};

void paintDocument(LayoutBox* root, platform::Platform& platform, const PaintOptions& options, DisplayList& out);

}  // namespace webkit
