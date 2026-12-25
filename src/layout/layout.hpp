// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Layout: from the styled DOM to the box tree with positions and sizes. Block flow (margins, floats, clearance),
// inline flow (line breaking, alignment), flexbox, grid, tables, positioned boxes and intrinsic widths. The whole
// tree is laid out again on each change, in one arena that is reset first.
#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "layout/box.hpp"
#include "mem/arena.hpp"
#include "webkit/platform.hpp"

namespace webkit {

class Document;

struct LayoutResult
{
    LayoutBox* root = nullptr;  ///< the box of the root element, at (0, 0)
    float documentWidth = 0;    ///< the scrollable size of the page
    float documentHeight = 0;
    std::uint32_t boxLayouts = 0;  ///< the layouts of boxes in this pass
    bool hasSticky = false;        ///< a box has position: sticky or fixed (placeSticky has work to do)
    /// A box with overflow: auto got or lost a scroll bar that takes room (ElementRare::barRoom has the new state):
    /// lay out again, and let that layout only add bars (layoutDocument's barsOnlyAdd), so that the passes end.
    bool barsChanged = false;
};

/// The room of a scroll bar of a system that always shows its bars (macOS: 17 px; Safari has the same).
constexpr float kSystemScrollbar = 17;

/// The scrollable size of the page and of each scroll container, from the boxes and their transforms. The layout
/// calls it; call it again when a transform changed and the boxes stayed.
void updateScrollExtents(LayoutResult& result, float width, float height);

/// Moves the boxes with position: sticky to where the scroll offsets put them. Call after a layout and after a scroll.
void placeSticky(LayoutBox* root, float scrollX, float scrollY, float viewportWidth, float viewportHeight);

/// Lay out the document in a viewport of `width` x `height` CSS px. `scrollbarsAlways`: 1 or 0 for the scroll bar
/// mode of the view, -1 for the platform's.
LayoutResult layoutDocument(Document& doc, mem::Arena& arena, platform::Platform& platform, float width, float height,
                            bool barsOnlyAdd = false, int scrollbarsAlways = -1);

#if WEBKIT_WITH_SELECTION
/// Where each byte of the text of a text box comes from: its byte in `data`, the text of the node.
std::vector<std::uint32_t> textOffsets(std::string_view data, const ComputedStyle& style);
#endif

/// The font of a style (made once and kept in the style).
platform::Font* fontFor(const ComputedStyle& style, platform::Platform& platform);
/// The width of text in a font, with the letter and word spacing of the style. Words are cached.
float measureText(platform::Font& font, std::string_view text, const ComputedStyle& style);
/// The parts of a text in small caps (font-variant: small-caps): the lowercase letters are capitals in a smaller
/// font, the rest is as it is. `part` gets the text of each part, its font and its width. False (and no call) when
/// the style has no small caps.
bool smallCapsParts(platform::Font& font, std::string_view text, const ComputedStyle& style,
                    const std::function<void(std::string_view, platform::Font&, float)>& part);

struct HitResult
{
    Element* element = nullptr;
    LayoutBox* box = nullptr;
    Node* textNode = nullptr;
    std::uint32_t textOffset = 0;
    float localX = 0, localY = 0;  ///< the point in the box's border box
    float x = 0, y = 0;            ///< the point on the page as layout placed the box (without the transforms)
};

/// The deepest box at (x, y) in page coordinates (scroll included by the caller).
HitResult hitTest(LayoutBox* root, float x, float y, platform::Platform& platform);

struct Rect
{
    float x = 0, y = 0, w = 0, h = 0;
};

/// The border box of an element's boxes in page coordinates (getBoundingClientRect before scrolling). False when
/// the element has no box. With `transformed`, as the transforms of the element and of the boxes around it show it;
/// else as layout placed it.
bool elementRect(const Element& element, Rect& out, bool transformed = false);
/// The rectangles of an element's boxes (getClientRects).
void elementRects(const Element& element, std::vector<Rect>& out, bool transformed = false);
/// The nearest box above that is of an element.
const LayoutBox* holderOf(const LayoutBox* box);
/// The box is in one space with the box above it (transform-style: preserve-3d).
bool inSpaceOfHolder(const LayoutBox* box);
/// The transform of a box whose border box is at (x, y), with the perspective of the box above it.
Matrix4 placedMatrix(const LayoutBox* box, float x, float y);
/// The point of the page (as the user sees it) as a point where layout placed the box. False: no point of the box is
/// there.
bool localPoint(const LayoutBox* box, float& x, float& y);
/// A rectangle on the page, which is in the box of the element, as the transforms of the element and of the boxes
/// around it show it.
void applyElementTransforms(const Element& element, Rect& rect);
/// The rectangles of the bytes [start, end) of a text node on its lines (a child of `parent`), on the page.
void textRects(const Node& text, const Element& parent, std::size_t start, std::size_t end, platform::Platform& platform,
               std::vector<Rect>& out);
/// The offset of a box in page coordinates.
void boxOrigin(const LayoutBox* box, float& x, float& y);

// ---------------------------------------------------------------------------------- inside the layout pass ---

struct FloatBox
{
    float left, top, right, bottom;  ///< the margin box in the frame of the formatting context root
    bool isLeft;
};

/// The floats of one block formatting context.
struct FloatContext
{
    std::vector<FloatBox> floats;
    /// The free span at [top, top + height) between `left` and `right` (all in the root's frame).
    void available(float top, float height, float left, float right, float& outLeft, float& outRight) const;
    /// The lowest bottom of the floats on a side (clearance).
    float clearance(Clear clear) const;
    /// Place a float of the margin-box size w x h at or below `top`; returns its left and top.
    void place(bool isLeft, float w, float h, float top, float left, float right, float& outX, float& outY);
};

struct LayoutContext
{
    mem::Arena& arena;
    platform::Platform& platform;
    Document& doc;
    float viewportWidth;
    float viewportHeight;
    LayoutBox* root = nullptr;
    std::uint32_t boxLayouts = 0;
    int clampLines = -1;  ///< the lines that -webkit-line-clamp still lets through; -1: no clamp
    float systemBar = 0;  ///< the room of a scroll bar of the system; 0: the bars are over the content
    bool barBoxes = false;  ///< a box with overflow: auto can have scroll bars that take room
};

/// What a box is laid out in.
struct Space
{
    float width = 0;             ///< the width of the containing block's content box
    float height = -1;           ///< its height when it is known (percentages of height); -1: auto
    FloatContext* floats = nullptr;
    float bfcX = 0, bfcY = 0;    ///< where the box's border box is, estimated, in the frame of the floats' root
    bool shrinkToFit = false;    ///< width auto means fit-content (floats, inline-blocks, positioned)
    float forcedWidth = -1;      ///< the border-box width a flex, grid or table parent decided
    float forcedHeight = -1;     ///< the border-box height a parent decided (stretch, rows)
    /// The forced height is not definite: a percentage height inside the box acts as auto (a flex item in a column
    /// flex container of auto height, CSS Flexbox 9.8).
    bool forcedHeightIndefinite = false;
};

// builder.cpp
LayoutBox* buildBoxTree(LayoutContext& ctx, Document& doc);
ComputedStyle* anonymousStyle(LayoutContext& ctx, const ComputedStyle& parent, Display display);

// layout.cpp
void layoutBox(LayoutContext& ctx, LayoutBox* box, const Space& space);
/// Lay out a flex or grid item (a formatting context of its own): with the same space as its last layout, it keeps
/// that layout. Flex and grid lay out their items more than once.
void layoutItem(LayoutContext& ctx, LayoutBox* box, const Space& space);
/// The border-box height of a flex item laid out in `space`, to measure it: the same space gives the same height,
/// without a layout.
float measureItem(LayoutContext& ctx, LayoutBox* box, const Space& space);
void resolveBoxModel(LayoutContext& ctx, LayoutBox* box, float containingWidth);
void computeWidth(LayoutContext& ctx, LayoutBox* box, const Space& space);
/// In a parent with text-align: -webkit-center, center an in-flow block whose margins are not auto.
void centerInAlignedParent(LayoutBox* box, float available);
#if WEBKIT_WITH_CLIP_PATH
/// The clip-path of the box, whose border box is at x, y: a ClipPath item at the end of `out`. False: nothing clips.
bool clipPathOf(const LayoutBox* box, float x, float y, DisplayList& out);
#endif
float clampHeight(const LayoutBox* box, float borderBoxHeight, float containingHeight);
/// The used border-box height from the style, or -1 for auto.
float specifiedHeight(const LayoutBox* box, float containingHeight);
/// The border-box height from the width and aspect-ratio of a box with an auto height (of the box that box-sizing
/// names); -1 when the box has no such height. Such a height is definite.
float aspectRatioHeight(const LayoutBox* box);
/// The content width that a text field or a text area has from its size or cols and its font; -1 for other boxes.
float textControlWidth(LayoutContext& ctx, const LayoutBox* box);
/// The content height of a text area from its rows.
float textAreaHeight(LayoutContext& ctx, const LayoutBox* box);
void intrinsicWidths(LayoutContext& ctx, LayoutBox* box);
/// The min-content width of a box's content with its padding and border, not of its own fixed width.
float contentMinWidth(LayoutContext& ctx, LayoutBox* box);
void layoutPositionedChildren(LayoutContext& ctx, LayoutBox* containingBlock);
void addPositioned(LayoutContext& ctx, LayoutBox* box);
void layoutReplaced(LayoutContext& ctx, LayoutBox* box, const Space& space);
float horizontalExtras(const LayoutBox* box);  ///< border + padding, left and right
float verticalExtras(const LayoutBox* box);
/// What a width (a height) of the style gets more to be that of the border box: nothing with box-sizing: border-box,
/// else the borders and the padding. (The room of the scroll bars is in the size of the style.)
float widthExtras(const LayoutBox* box);
float heightExtras(const LayoutBox* box);

// block.cpp
void layoutBlock(LayoutContext& ctx, LayoutBox* box, const Space& space);
void layoutBlockChildren(LayoutContext& ctx, LayoutBox* box, const Space& inner, float& contentHeight);
void placeFloat(LayoutContext& ctx, LayoutBox* box, FloatContext& floats, float containerBfcX, float containerBfcY,
                float containerWidth, float top, float& outX, float& outY);

// inline.cpp
void layoutInlineContent(LayoutContext& ctx, LayoutBox* box, const Space& inner, float& contentHeight);
void inlineIntrinsicWidths(LayoutContext& ctx, LayoutBox* box, float& minContent, float& maxContent);

// flex.cpp
void layoutFlex(LayoutContext& ctx, LayoutBox* box, const Space& space, float& contentHeight);
void flexIntrinsicWidths(LayoutContext& ctx, LayoutBox* box, float& minContent, float& maxContent);

// grid.cpp
void layoutGrid(LayoutContext& ctx, LayoutBox* box, const Space& space, float& contentHeight);
void gridIntrinsicWidths(LayoutContext& ctx, LayoutBox* box, float& minContent, float& maxContent);

// table.cpp
void layoutTable(LayoutContext& ctx, LayoutBox* box, const Space& space);
/// Moves the content of the box (its lines and its children) down by `dy`.
void shiftContent(LayoutBox* box, float dy);
void tableIntrinsicWidths(LayoutContext& ctx, LayoutBox* box, float& minContent, float& maxContent);

}  // namespace webkit
