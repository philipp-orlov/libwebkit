// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The box tree. Each layout builds it again in its arena from the styled DOM, so a box is plain data and never
// freed alone. Positions are relative: a box's border box is at (x, y) in the border box of its parent box. Inline and
// text boxes have no box of their own: their pieces on the lines (fragments) are in the frame of the block container
// that holds the lines, and their (x, y) carries only a relative offset.
#pragma once

#include <cstdint>

#include "style/style.hpp"

namespace webkit {

class Element;
class Node;

namespace platform {
class Font;
class Image;
}

enum class BoxKind : std::uint8_t
{
    Block,     ///< a block container (block, list-item, flow-root, inline-block, table cell and caption, button)
    Inline,    ///< an inline element
    Text,
    Replaced,  ///< img, video, canvas, iframe, svg, check boxes
    LineBreak,
    Flex,
    Grid,
    Table,
    TableRowGroup,
    TableRow,
    TableCell,
    TableColumn,
};

enum class Control : std::uint8_t
{
    None,
    TextField,
    Checkbox,
    Radio,
    Button,
    Select,
    TextArea,
    Range,
    Progress,
};

/// A piece of an inline or text box on one line, in the frame of the block container.
struct Fragment
{
    float x, y, w, h;
    float baseline;      ///< y of the baseline in the same frame
    std::uint32_t start;   ///< text: byte range in the box's text
    std::uint32_t length;
    bool first, last;    ///< inline boxes: the start and the end of the box are on this fragment
    bool ellipsis;       ///< text: an ellipsis follows it (text-overflow, -webkit-line-clamp); it is in the width
};

struct LineBox
{
    float y, height, baseline;  ///< in the container's frame
    float left, width;          ///< the space the line had
};

struct LayoutBox
{
    BoxKind kind = BoxKind::Block;
    Control control = Control::None;
    bool anonymous = false;
    bool childrenInline = false;  ///< a block container whose children are inline-level
    bool atomicInline = false;    ///< inline-block, inline-flex, inline-table, inline replaced: one piece in a line
    bool bfcRoot = false;
    bool listMarkerOutside = false;
    bool placeholder = false;     ///< the text is a placeholder
    bool topLayer = false;        ///< an open popover: a child of the root box, above every other box
    const ComputedStyle* style = nullptr;
    Element* element = nullptr;
    Node* node = nullptr;  ///< the text node of a text box

    LayoutBox* parent = nullptr;
    LayoutBox* first = nullptr;
    LayoutBox* last = nullptr;
    LayoutBox* next = nullptr;
    LayoutBox* prev = nullptr;

    // The border box, and the used margins, borders and padding (top, right, bottom, left).
    float x = 0, y = 0, w = 0, h = 0;
    float margin[4] = {0, 0, 0, 0};
    float border[4] = {0, 0, 0, 0};
    float padding[4] = {0, 0, 0, 0};
    // Collapsed margins, as layout found them (positive and negative parts).
    float topPos = 0, topNeg = 0, bottomPos = 0, bottomNeg = 0;
    bool collapsedThrough = false;  ///< an empty block: its margins collapsed through it

    // Text.
    const char* text = nullptr;
    std::uint32_t textLength = 0;
    // Pieces on lines (inline and text boxes).
    Fragment* fragments = nullptr;
    std::uint32_t fragmentCount = 0;
    std::uint32_t fragmentCapacity = 0;
    // Lines (block containers with inline children).
    LineBox* lines = nullptr;
    std::uint32_t lineCount = 0;

    float baseline = -1;  ///< of the first line, from the border-box top; -1: none
    float lastBaseline = -1;
    float scrollWidth = 0, scrollHeight = 0;  ///< the extent of the content (scroll containers)
    float stickyX = 0, stickyY = 0;           ///< how far position: sticky moved the box (in x, y)
    /// The room of the scroll bars that take room (the bars of a page's ::-webkit-scrollbar, the bars of a system
    /// that always shows them): the width of the vertical bar, the height of the horizontal bar. The room is a part
    /// of padding[1] and padding[2]; the bars are between the scroll port and the border.
    float barRight = 0, barBottom = 0;

    // A grid container: the used sizes of its tracks, the columns and then the rows.
    const float* gridTracks = nullptr;
    std::uint16_t gridColumnCount = 0, gridRowCount = 0;

    // Replaced.
    platform::Image* image = nullptr;
    float intrinsicWidth = 0, intrinsicHeight = 0;
    bool hasIntrinsicSize = false;
    bool ratioOnly = false;  ///< an <svg> with a viewBox and no width or height: the ratio of the viewBox, no size

    // Intrinsic widths of the border box (cached; -1: not computed).
    float minContent = -1, maxContent = -1;

    // The space of the last layout of a flex or grid item (layoutItem); flags 0: none, or another layout came after.
    float itemSpace[4] = {0, 0, 0, 0};
    std::uint8_t itemFlags = 0;
    // The space of a flex item's measure (measureItem) and the height it gave; flags 0: none.
    std::uint8_t measureFlags = 0;
    float measureSpace[4] = {0, 0, 0, 0};
    float measuredHeight = 0;

    // Tables.
    std::uint16_t colspan = 1, rowspan = 1;
    std::uint16_t column = 0, row = 0;

    // List items: the marker text.
    const char* marker = nullptr;
    std::uint32_t markerLength = 0;

    // Positioned boxes wait for their containing block: the list of a containing block, and the link in it.
    LayoutBox* positioned = nullptr;
    LayoutBox* nextPositioned = nullptr;
    float staticX = 0, staticY = 0;  ///< the static position, in the parent's frame

    // Helpers.
    bool isBlockContainer() const { return kind == BoxKind::Block || kind == BoxKind::TableCell; }
    bool isInlineLevel() const { return kind == BoxKind::Inline || kind == BoxKind::Text || kind == BoxKind::LineBreak || atomicInline; }
    // Text has the style of its element, but it is never out of flow or floating itself.
    bool isOutOfFlow() const { return style && style->isOutOfFlow() && !anonymous && kind != BoxKind::Text; }
    bool isFloating() const { return style && style->isFloating() && !isOutOfFlow() && !anonymous && kind != BoxKind::Text; }
    bool inFlow() const { return !isOutOfFlow() && !isFloating(); }
    float contentX() const { return border[3] + padding[3]; }
    float contentY() const { return border[0] + padding[0]; }
    float contentWidth() const { return w - border[1] - border[3] - padding[1] - padding[3]; }
    float contentHeight() const { return h - border[0] - border[2] - padding[0] - padding[2]; }
    /// The scroll port: the padding box without the room of the scroll bars.
    float portWidth() const { return w - border[1] - border[3] - barRight; }
    float portHeight() const { return h - border[0] - border[2] - barBottom; }
    float marginBoxWidth() const { return w + margin[1] + margin[3]; }
    float marginBoxHeight() const { return h + margin[0] + margin[2]; }
    bool scrolls() const { return style && style->scrolls() && kind != BoxKind::Inline && kind != BoxKind::Text; }

    void append(LayoutBox* child)
    {
        child->parent = this;
        child->prev = last;
        child->next = nullptr;
        if (last)
            last->next = child;
        else
            first = child;
        last = child;
    }
};

}  // namespace webkit
