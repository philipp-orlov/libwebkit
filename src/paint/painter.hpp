// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Painting: from the box tree to a display list in paint order (backgrounds, borders, text, images, form controls),
// with the stacking of positioned boxes, opacity, transforms and overflow clips.
#pragma once

#include <functional>

#include "layout/layout.hpp"
#include "webkit/display_list.hpp"

namespace webkit {

struct ScrollThumbs;
struct ElementRare;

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
    /// The scroll bars to draw: those of the viewport (empty: none), and those of every scroll container or of one.
    const ScrollThumbs* viewportThumbs = nullptr;
    const ElementRare* viewportBarParts = nullptr;  ///< the styles of the viewport's bars, when the page styles them
    bool scrollbarsAlways = false;
    const Element* scrollbarOwner = nullptr;
};

/// The scroll bars of a scroll port. The thumbs are over the content, or in bars that take room next to the port
/// (the bars that a page styles, the bars of a system that always shows them). An empty rectangle: no such part.
struct ScrollThumbs
{
    Rect vertical, horizontal;
    float travelX = 0, travelY = 0;  ///< how far each thumb moves from the start of its track
    static constexpr float kMargin = 2;  ///< between a thumb over the content and the edges of the port
    float startX = kMargin, startY = kMargin;  ///< where each thumb is at the scroll offset 0, from the start of the port
    Rect trackV, trackH, corner;  ///< bars that take room: each bar, and the corner between two bars
};
/// Bars that take room (barW, barH; 0: no bar) around a port of w x h. `system`: the look of the system's bars (a
/// thumb narrower than its bar); else the thumb fills the bar.
ScrollThumbs roomScrollbars(float w, float h, float barW, float barH, float contentW, float contentH, float scrollX, float scrollY,
                            bool system);
/// The thumbs of a port of w x h over content of contentW x contentH scrolled to (scrollX, scrollY), relative to the
/// port. barX, barY: the axis may have a bar.
ScrollThumbs scrollThumbs(float w, float h, float contentW, float contentH, float scrollX, float scrollY, bool barX, bool barY);
/// The thumbs of a scroll container, relative to its border box.
ScrollThumbs scrollThumbs(const LayoutBox& box);

void paintDocument(LayoutBox* root, platform::Platform& platform, const PaintOptions& options, DisplayList& out);

/// Makes the list cheap to draw: takes away the items that are outside the viewport of the list (0, 0, width, height)
/// or outside the clip around them, and the groups (Clip, Opacity, Transform, Mask ... Restore) that have nothing left
/// to draw. Each Opacity item that stays gets the bounds of its content in x, y, w, h.
void cullDisplayList(DisplayList& list);

/// Where the picture of `now` can differ from the picture of `before` moved by (moveX, moveY). Both lists are culled
/// lists of one view. `out.all` is set when the lists have other viewports or backgrounds.
void diffDisplayLists(const DisplayList& before, const DisplayList& now, float moveX, float moveY, Damage& out);
/// Adds the rectangle to the damage; rectangles that touch become one, and the list stays short.
void addDamage(Damage& damage, DamageRect rect);

}  // namespace webkit
