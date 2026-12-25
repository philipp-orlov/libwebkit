// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// SVG: the shapes of an <svg> element as display list paths, and SVG files as images.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit {

class Element;
struct Url;
#if WEBKIT_WITH_CLIP_PATH
struct ClipShape;
#endif

namespace svg {

/// Draw the <svg> element `root` into the box x, y, w, h (CSS px): its viewBox fits the box as preserveAspectRatio
/// says. Gradients fill, clip paths clip, masks mask, markers are drawn and filters run. With `color`, every fill and
/// stroke has that color, with its own opacity (the SVG is a mask over the color). Text needs the fonts of `platform`.
/// `images` gives the decoded image of a URL (null while it loads), for <image>; without it, no <image> is drawn.
void paint(const Element& root, float x, float y, float w, float h, DisplayList& out, const RGBA* color = nullptr,
           platform::Platform* platform = nullptr,
           const std::function<std::shared_ptr<platform::Image>(const char* url)>* images = nullptr);

/// The shape or text of the <svg> element `root` (drawn as paint draws it) at the point px, py: the topmost one that
/// takes pointer events. Null when the point is on none.
const Element* hitTest(const Element& root, float x, float y, float w, float h, float px, float py,
                       platform::Platform& platform);

/// The bounds of the fills of the shapes and of the text of `element`, which is `root` or in it (drawn as paint draws
/// it): `out` is x, y, width, height, in CSS px, or with `local` in the user space of the element (getBBox). False
/// when the element draws nothing.
bool bounds(const Element& root, float x, float y, float w, float h, const Element& element, bool local,
            platform::Platform& platform, float out[4]);

#if WEBKIT_WITH_CLIP_PATH
/// The clip-path of a box of HTML: a ClipPath item at the end of `out`. `box` is the border box (x, y, width, height), and
/// `area` the box that the shape is for. False: nothing clips (a url() without a <clipPath>).
bool clipPath(const ClipShape& shape, const Element* element, const float box[4], const float area[4], DisplayList& out);
/// The point is in the shape that clipPath() gave.
bool clipPathHas(const DisplayList& list, float x, float y);
#endif

/// An SVG file as an image. Null when the data is not SVG.
std::shared_ptr<platform::Image> decodeImage(const std::string& data, const Url& base);

/// The root <svg> element of an image from decodeImage, or null for other images.
const Element* imageRoot(const platform::Image& image);

/// The pixels of an image from decodeImage at its own size, for a canvas. Null for other images.
std::shared_ptr<platform::Image> raster(const platform::Image& image, platform::Platform& platform);

/// SVG path data (as the d attribute has it) added to the verbs and points of a canvas path (for Path2D).
void pathData(std::string_view d, std::vector<std::uint8_t>& verbs, std::vector<float>& points);

}  // namespace svg
}  // namespace webkit
