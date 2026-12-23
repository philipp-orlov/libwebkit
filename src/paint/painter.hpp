// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Painting: from the box tree to a display list in paint order (backgrounds, borders, text, images, form controls),
// with the stacking of positioned boxes, opacity, transforms and overflow clips.
#pragma once

#include <functional>
#include <unordered_map>

#include "layout/layout.hpp"
#include "webkit/display_list.hpp"

namespace webkit {

struct ScrollThumbs;
struct ElementRare;

#if WEBKIT_WITH_SELECTION
/// The selected text nodes, each with the selected bytes of its rendered text.
using SelectedText = std::unordered_map<const Node*, std::pair<std::uint32_t, std::uint32_t>>;
#endif

/// What the controls of a video or an audio element show.
struct MediaControlsState
{
    bool ready = false;  ///< the file has data (its size and its duration are known)
    bool show = false;   ///< the bar shows: the media does not play, or the pointer is over the element
    bool paused = true;
    double time = 0, duration = 0;
};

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
    /// The state of a video or an audio element, for its controls.
    std::function<MediaControlsState(const Element& media)> media;
    /// A canvas with no background stays transparent (the page of a frame), not white.
    bool transparentCanvas = false;
    /// The scroll bars to draw: those of the viewport (empty: none), and those of every scroll container or of one.
    const ScrollThumbs* viewportThumbs = nullptr;
    const ElementRare* viewportBarParts = nullptr;  ///< the styles of the viewport's bars, when the page styles them
    bool scrollbarsAlways = false;
    const Element* scrollbarOwner = nullptr;
#if WEBKIT_WITH_SELECTION
    const SelectedText* selected = nullptr;  ///< the selected text; null: none
    bool selectionActive = false;            ///< the view has the focus: the color of the selection is blue, else gray
    const Rect* caret = nullptr;             ///< the caret of an editing host, on the page
#endif
};

/// Where the controls of a video or an audio element are, in the content box x, y, w, h of the element: the bar, the
/// play button and the track of the time (each as high as the bar).
struct MediaControlsLayout
{
    Rect bar, button, track;
    Rect fullscreen;  ///< the full screen button: only in a video with room for it
};
MediaControlsLayout mediaControlsLayout(float x, float y, float w, float h, bool video);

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
