// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// SVG: the shapes of an <svg> element as display list paths, and SVG files as images.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit {

class Element;
struct Url;

namespace svg {

/// Draw the <svg> element `root` into the box x, y, w, h (CSS px): its viewBox fits the box as preserveAspectRatio
/// says. Gradients fill; clip paths, masks, filters and markers are not drawn. With `color`, every fill and
/// stroke has that color, with its own opacity (the SVG is a mask over the color). Text needs the fonts of `platform`.
void paint(const Element& root, float x, float y, float w, float h, DisplayList& out, const RGBA* color = nullptr,
           platform::Platform* platform = nullptr);

/// The shape or text of the <svg> element `root` (drawn as paint draws it) at the point px, py: the topmost one that
/// takes pointer events. Null when the point is on none.
const Element* hitTest(const Element& root, float x, float y, float w, float h, float px, float py,
                       platform::Platform& platform);

/// An SVG file as an image. Null when the data is not SVG.
std::shared_ptr<platform::Image> decodeImage(const std::string& data, const Url& base);

/// The root <svg> element of an image from decodeImage, or null for other images.
const Element* imageRoot(const platform::Image& image);

/// SVG path data (as the d attribute has it) added to the verbs and points of a canvas path (for Path2D).
void pathData(std::string_view d, std::vector<std::uint8_t>& verbs, std::vector<float>& points);

}  // namespace svg
}  // namespace webkit
