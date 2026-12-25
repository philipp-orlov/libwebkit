// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The output of painting: a flat list of drawing commands in CSS px, in paint order. A platform draws it with its own
// graphics library. The list keeps its memory from frame to frame.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace webkit {

namespace platform {
class Font;
class Image;
}

struct RGBA
{
    std::uint8_t r = 0, g = 0, b = 0, a = 0;
};

struct DisplayGradient
{
    bool radial = false;
    bool conic = false;  ///< around (cx, cy), from `angle`, clockwise; the stops are parts of the turn
    bool repeating = false;
    float angle = 180;  ///< degrees; 0 points up, 90 to the right
    std::uint8_t count = 0;
    RGBA colors[10];
    float stops[10];  ///< 0..1, increasing
    float cx = 0.5f, cy = 0.5f;  ///< radial: the center, as parts of the box
    float rx = -1, ry = -1;      ///< radial: the radii in px; negative: an ellipse to the farthest corner
};

/// A filled or stroked path (SVG). Its verbs and points are in DisplayList::pathVerbs and pathPoints.
struct DisplayPath
{
    enum Verb : std::uint8_t
    {
        Move,   ///< 1 point
        Line,   ///< 1 point
        Cubic,  ///< 3 points: two controls, then the end
        Close,
    };
    std::uint32_t verbBegin = 0, verbCount = 0;
    std::uint32_t pointBegin = 0;  ///< the index of the first x (points are x, y pairs)
    RGBA fill;                     ///< alpha 0: no fill
    RGBA stroke;                   ///< alpha 0: no stroke
    float strokeWidth = 1;
    bool evenOdd = false;
    std::uint8_t lineCap = 0;   ///< butt, round, square
    std::uint8_t lineJoin = 0;  ///< miter, round, bevel
    std::uint8_t dashCount = 0;  ///< 0: a solid stroke; else the lengths of the dashes and gaps in turn
    float dashes[6] = {0, 0, 0, 0, 0, 0};
    float dashOffset = 0;
    std::int32_t fillGradient = -1;  ///< else an index into DisplayList::gradients: it fills the item's rect, in the path
};

/// A filter (an SVG <filter>): primitives that run in order on the picture of a group; the result of the last one is
/// what shows. Lengths are in the user space of the Filter item.
struct DisplayFilter
{
    enum class Type : std::uint8_t
    {
        Blur,         ///< v: the deviation in x, y
        Offset,       ///< v: dx, dy
        Flood,        ///< color
        ColorMatrix,  ///< v: the 20 values of the matrix (rows of R, G, B, A; the fifth column is in parts of 1)
        Composite,    ///< mode: over, in, out, atop, xor, arithmetic (v: k1, k2, k3, k4); `in` is on top of `in2`
        Merge,        ///< the inputs `values[begin ... begin + count)` (indexes as `in`), the first at the bottom
        Blend,        ///< mode: normal, multiply, screen, darken, lighten; `in` is on top of `in2`
        DropShadow,   ///< v: the deviation in x, y, then dx, dy; color
        Morphology,   ///< mode: erode, dilate; v: the radius in x, y
        Transfer,     ///< `values[begin ...)`: for each of R, G, B, A a function: its type (0 identity, 1 table,
                      ///< 2 discrete, 3 linear, 4 gamma), the count n of its numbers, the n numbers (the table;
                      ///< slope, intercept; amplitude, exponent, offset)
    };
    static constexpr std::int32_t kSource = -1;       ///< the picture of the group
    static constexpr std::int32_t kSourceAlpha = -2;  ///< its alpha, in black
    struct Primitive
    {
        Type type = Type::Blur;
        std::uint8_t mode = 0;
        std::int32_t in = kSource, in2 = kSource;  ///< the index of a primitive before this one, kSource or kSourceAlpha
        RGBA color;
        float v[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        std::uint32_t begin = 0, count = 0;
        bool bounded = false;  ///< the primitive has its own area x, y, w, h: nothing of its result shows outside
        float x = 0, y = 0, w = 0, h = 0;
    };
    std::vector<Primitive> primitives;
    std::vector<float> values;
    bool linear = true;  ///< the primitives work on linear RGB (color-interpolation-filters: linearRGB), else on sRGB
};

/// Runs the filter on a picture. `pixels`: width x height pixels of premultiplied R, G, B, A (each from 0 to 1), the
/// top row first, in linear RGB when `filter.linear` is set, else in sRGB. `m` maps the user space of the filter to
/// the pixels (x' = m0 x + m2 y + m4, y' = m1 x + m3 y + m5).
/// (For the platforms: a platform draws the group into a picture, calls this, and draws the picture. Safari draws
/// the group in the color space of the filter: a gradient of the group goes from stop to stop in that space.)
void runFilter(const DisplayFilter& filter, float* pixels, int width, int height, const float m[6]);

enum class LineStyle : std::uint8_t
{
    Solid,
    Dotted,
    Dashed,
    Double,
    Wavy,
};

struct DisplayItem
{
    enum class Kind : std::uint8_t
    {
        Rect,             ///< fill x, y, w, h with color; radii when rounded
        Border,           ///< the border of the box x, y, w, h: widths, colors, styles; radii
        Text,             ///< text at x (start), y (baseline) in font and color
        Image,            ///< image into x, y, w, h; tiles of tileW x tileH from the origin when tiled
        Gradient,         ///< gradient into x, y, w, h
        Shadow,           ///< box shadow of the box x, y, w, h: dx, dy, blur, spread, inset; radii
        Line,             ///< a text decoration line from x, y, length w, thickness h
        Clip,             ///< save, then clip to x, y, w, h (rounded with radii); ends at Restore
        Opacity,          ///< save, then draw into a layer with alpha; ends at Restore. With a w above 0: x, y, w, h are
                          ///< the bounds of what the layer holds (make the layer that small: a layer is costly)
        Transform,        ///< save, then apply the matrix m (about the origin); ends at Restore
        Restore,
        Path,             ///< the path `index` in paths; x, y, w, h: its bounds (where a gradient fill goes)
        ClipPath,         ///< save, then clip to the path `index` in paths (its evenOdd rule); ends at Restore
        Filter,           ///< save, then draw what follows into a picture and run the filter `index` of filters on it
                          ///< (runFilter); ends at Restore. x, y, w, h: the area of the filter: nothing shows outside.
                          ///< `spread`: how far the filter can move or spread a pixel. `tiled`: the cull pass makes the
                          ///< area from what the group draws
        Mask,             ///< save, then mask what follows; ends at Restore. The next `index` items draw the mask, not the
                          ///< page: its luminance (with `inset`: its alpha) is the share of the content that shows. With
                          ///< a w above 0: nothing shows outside x, y, w, h
#if WEBKIT_WITH_FILTERS
        Backdrop,         ///< runs the filter `index` on the picture under the box x, y, w, h (radii); `spread` as for Filter
#endif
    };
    Kind kind = Kind::Rect;
    LineStyle lineStyle = LineStyle::Solid;
    bool inset = false;
    bool tiled = false;
    float x = 0, y = 0, w = 0, h = 0;
    float radii[4] = {0, 0, 0, 0};  ///< top-left, top-right, bottom-right, bottom-left
    RGBA color;
    // Border.
    float widths[4] = {0, 0, 0, 0};
    RGBA colors[4];
    LineStyle styles[4] = {LineStyle::Solid, LineStyle::Solid, LineStyle::Solid, LineStyle::Solid};
    // Text.
    platform::Font* font = nullptr;
    std::uint32_t textOffset = 0;
    std::uint32_t textLength = 0;
    float letterSpacing = 0;
    bool smooth = true;  ///< text: with the font smoothing of the system (false: thinner glyphs)
    float wordSpacing = 0;
    // Image (index into images), Gradient (index into gradients) and Path (index into paths).
    std::uint32_t index = 0;
    float tileW = 0, tileH = 0, originX = 0, originY = 0;
    // Shadow.
    float dx = 0, dy = 0, blur = 0, spread = 0;
    // Opacity and Transform.
    float alpha = 1;
    /// Opacity: how the layer goes onto what is under it (mask-composite): 0 over it, 1 only where nothing is under it
    /// (source-out), 2 only where something is under it (source-in), 3 where one of the two is but not both (xor).
    std::uint8_t composite = 0;
    float m[6] = {1, 0, 0, 1, 0, 0};
#if WEBKIT_WITH_TRANSFORMS_3D
    /// Transform: a perspective divides what `m` gives by p0 x + p1 y + p2. The cull pass then sets x, y, w, h to the
    /// bounds of what the group draws. (Windows only: on macOS the engine gives no such item.)
    float p[3] = {0, 0, 1};
    bool hasPerspective() const { return p[0] != 0 || p[1] != 0; }
#endif
};

#if WEBKIT_WITH_TRANSFORMS_3D
struct PlaneBounds
{
    float l, t, r, b;
};
/// The part of a rectangle that is before the eye of a Transform with a perspective: its bounds in the rectangle, and
/// where it shows. False: nothing.
bool perspectiveBounds(const DisplayItem& transform, const PlaneBounds& rect, PlaneBounds& part, PlaneBounds& shown);
#endif

struct DisplayList
{
    std::vector<DisplayItem> items;
    std::string text;  ///< the UTF-8 of all Text items
    std::vector<std::shared_ptr<platform::Image>> images;
    std::vector<DisplayGradient> gradients;
    std::vector<DisplayFilter> filters;
    std::vector<DisplayPath> paths;
    std::vector<std::uint8_t> pathVerbs;  ///< DisplayPath::Verb
    std::vector<float> pathPoints;
    RGBA background{255, 255, 255, 255};  ///< the canvas behind everything
    float width = 0, height = 0;          ///< the viewport

    void clear()
    {
        items.clear();
        text.clear();
        images.clear();
        gradients.clear();
        filters.clear();
        paths.clear();
        pathVerbs.clear();
        pathPoints.clear();
    }
    std::string_view textOf(const DisplayItem& item) const { return std::string_view(text).substr(item.textOffset, item.textLength); }
};

struct DamageRect
{
    float x = 0, y = 0, w = 0, h = 0;
};

/// How the picture of a view changed since the view last asked (WebView::takeDamage), in the px of the display list.
/// A view that keeps its last picture does less work with it: it moves that picture, then draws the list again only
/// inside the rectangles.
struct Damage
{
    bool all = true;                 ///< everything can differ: draw the whole list
    float scrollX = 0, scrollY = 0;  ///< else: first move the old picture by this much (a whole number of device pixels)
    std::vector<DamageRect> rects;   ///< then draw the list again inside each of these (they are inside the viewport)
};

/// The items of `list` that can draw inside `area`, for the drawing of one damage rectangle: `out` gets them with
/// their groups (it is a list of items like DisplayList::items, and refers to the text, images and paths of `list`).
void displayItemsIn(const DisplayList& list, const DamageRect& area, std::vector<DisplayItem>& out);

}  // namespace webkit
