// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Block flow: block boxes one below the other, margins that collapse (between siblings, through a parent with no
// border or padding, through empty blocks), floats, clearance, and the block formatting contexts that keep their
// floats inside.

#include <algorithm>

#include "dom/document.hpp"
#include "layout/layout.hpp"

namespace webkit {

namespace {

struct Margins
{
    float pos = 0, neg = 0;
    void add(float m)
    {
        if (m > 0)
            pos = std::max(pos, m);
        else
            neg = std::min(neg, m);
    }
    void add(float p, float n)
    {
        pos = std::max(pos, p);
        neg = std::min(neg, n);
    }
    float value() const { return pos + neg; }
};

bool establishesBfc(const LayoutContext& ctx, const LayoutBox* b)
{
    if (b->bfcRoot || b == ctx.root || b->atomicInline || b->control != Control::None || b->kind == BoxKind::TableCell)
        return true;
    const ComputedStyle& s = *b->style;
    if (b->anonymous)
        return false;
    if (s.isFloating() || s.isOutOfFlow() || s.scrolls() || s.display == Display::FlowRoot ||
        s.display == Display::InlineBlock || s.display == Display::TableCaption)
        return true;
    const LayoutBox* p = b->parent;
    return p && (p->kind == BoxKind::Flex || p->kind == BoxKind::Grid);
}

}  // namespace

void placeFloat(LayoutContext&, LayoutBox* c, FloatContext& floats, float containerBfcX, float containerBfcY,
                float containerWidth, float top, float& outX, float& outY)
{
    const float mw = c->w + c->margin[1] + c->margin[3];
    const float mh = c->h + c->margin[0] + c->margin[2];
    float fx, fy;
    // A float that clears goes below the floats it clears.
    const float y = c->style->clear != Clear::None ? std::max(containerBfcY + top, floats.clearance(c->style->clear))
                                                   : containerBfcY + top;
    floats.place(c->style->floating == FloatType::Left, mw, mh, y, containerBfcX, containerBfcX + containerWidth, fx, fy);
    outX = fx - containerBfcX;
    outY = fy - containerBfcY;
}

void layoutBlock(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    // -webkit-line-clamp: the lines in the box are counted, and layout makes no more than that many.
    struct Restore
    {
        int& value;
        int old;
        bool set;
        ~Restore()
        {
            if (set)
                value = old;
        }
    } restoreClamp{ctx.clampLines, ctx.clampLines, !b->anonymous && b->style->webkitBox && b->style->lineClamp > 0};
    if (restoreClamp.set)
        ctx.clampLines = b->style->lineClamp;
    computeWidth(ctx, b, space);
    const bool bfc = establishesBfc(ctx, b);
    b->bfcRoot = bfc;
    FloatContext own;
    FloatContext* floats = bfc || !space.floats ? &own : space.floats;
    float fixedHeight = space.forcedHeight >= 0 ? space.forcedHeight : specifiedHeight(b, space.height);
    if (fixedHeight < 0 && (b->control == Control::TextArea || (b->control == Control::Select && b->style->listRows)) && b->element)
        fixedHeight = textAreaHeight(ctx, b) + verticalExtras(b);  // (auto: its rows)
    // An auto height and an aspect-ratio: the height from the width. (It is definite, also when a column of auto
    // height forces it.)
    const float anyRatioHeight = aspectRatioHeight(b);
    const float ratioHeight = fixedHeight < 0 ? anyRatioHeight : -1;

    Space inner;
    inner.width = std::max(0.f, b->contentWidth());
    inner.height = fixedHeight >= 0 && (!space.forcedHeightIndefinite || anyRatioHeight >= 0) ? std::max(0.f, fixedHeight - verticalExtras(b))
                   : ratioHeight >= 0                                ? std::max(0.f, ratioHeight - verticalExtras(b))
                                                                     : -1;
    if (inner.height < 0 && b->kind == BoxKind::TableCell && space.height >= 0)
        inner.height = -1;
    inner.floats = floats;
    inner.bfcX = (bfc ? 0 : space.bfcX) + b->contentX();
    inner.bfcY = (bfc ? 0 : space.bfcY) + b->contentY();

    b->topPos = std::max(0.f, b->margin[0]);
    b->topNeg = std::min(0.f, b->margin[0]);
    b->bottomPos = std::max(0.f, b->margin[2]);
    b->bottomNeg = std::min(0.f, b->margin[2]);
    b->collapsedThrough = false;
    b->baseline = b->lastBaseline = -1;

    float contentHeight = 0;
#if WEBKIT_WITH_EDITING
    // An empty editing host has the height of a line, where the caret is.
    const bool emptyHost = !b->first && b->element && !b->anonymous && b->element->hasAttribute(names::contenteditable) &&
                           !equalsIgnoringCase(b->element->attribute(names::contenteditable), "false");
#else
    const bool emptyHost = false;
#endif
    if (b->childrenInline || emptyHost) {
        layoutInlineContent(ctx, b, inner, contentHeight);
        const ComputedStyle& s = *b->style;
#if WEBKIT_WITH_EDITING
        if (emptyHost) {
            platform::Font* font = fontFor(s, ctx.platform);
            contentHeight = s.usedLineHeight(font ? font->metrics.lineSpacing() : s.fontSize * 1.2f);
        }
#endif
        if (b->lineCount == 0 && contentHeight == 0 && !bfc && verticalExtras(b) == 0 && fixedHeight < 0 && ratioHeight < 0 &&
            !(s.minHeight.isSpecified() && s.minHeight.resolve(0, 0) > 0)) {
            // No lines: the margins collapse through the box.
            b->bottomPos = b->topPos = std::max(b->topPos, b->bottomPos);
            b->bottomNeg = b->topNeg = std::min(b->topNeg, b->bottomNeg);
            b->collapsedThrough = true;
        }
    } else {
        layoutBlockChildren(ctx, b, inner, contentHeight);
    }

    if (bfc) {
        // The floats count toward the height of the context that holds them.
        for (const FloatBox& f : own.floats)
            contentHeight = std::max(contentHeight, f.bottom - b->contentY());
    }
    float h = fixedHeight >= 0 ? fixedHeight : contentHeight + verticalExtras(b);
    // A table cell gets the height of its content: the table makes it as tall as its row, which is not less than the
    // height the cell asks for, and aligns the content in it.
    if (b->kind == BoxKind::TableCell && space.forcedHeight < 0)
        h = contentHeight + verticalExtras(b);
    if (ratioHeight >= 0)  // (content that does not fit makes the box taller, unless it scrolls or clips)
        h = b->style->overflowY == Overflow::Visible ? std::max(ratioHeight, h) : ratioHeight;
    b->h = clampHeight(b, h, space.height);
    if (b->control == Control::Button || b->control == Control::TextField) {
        // A button or a text field that is taller than its content has the content in its middle.
        const float dy = (b->h - verticalExtras(b) - contentHeight) / 2;
        if (dy > 0) {
            shiftContent(b, dy);
            if (b->baseline >= 0)
                b->baseline += dy;
            if (b->lastBaseline >= 0)
                b->lastBaseline += dy;
        }
    }
    if (b->scrolls() && b->style->overflowY != Overflow::Visible) {
        // A scroll container's baseline is its bottom margin edge (for inline-block alignment).
        b->lastBaseline = -1;
    }
}

void layoutBlockChildren(LayoutContext& ctx, LayoutBox* b, const Space& inner, float& contentHeight)
{
    FloatContext& floats = *inner.floats;
    const bool canCollapseTop = !b->bfcRoot && b->border[0] == 0 && b->padding[0] == 0;
    float cursor = 0;
    Margins pending;
    bool atTop = true;
    LayoutBox* lastInFlow = nullptr;

    for (LayoutBox* c = b->first; c; c = c->next) {
        if (c->kind == BoxKind::TableColumn)
            continue;
        if (c->isOutOfFlow()) {
            c->staticX = b->contentX();
            c->staticY = b->contentY() + cursor + pending.value();
            addPositioned(ctx, c);
            continue;
        }
        if (c->isFloating()) {
            Space fs;
            fs.width = inner.width;
            fs.height = inner.height;
            fs.shrinkToFit = true;
            FloatContext floatOwn;
            fs.floats = &floatOwn;
            layoutBox(ctx, c, fs);
            float fx, fy;
            placeFloat(ctx, c, floats, inner.bfcX, inner.bfcY, inner.width, cursor + pending.value(), fx, fy);
            c->x = b->contentX() + fx + c->margin[3];
            c->y = b->contentY() + fy + c->margin[0];
            continue;
        }
        resolveBoxModel(ctx, c, inner.width);
        // Clearance: below the floats it clears.
        bool cleared = false;
        if (c->style->clear != Clear::None && !c->anonymous) {
            const float clearY = floats.clearance(c->style->clear) - inner.bfcY;
            Margins trial = pending;
            trial.add(c->margin[0]);
            if (clearY > cursor + trial.value()) {
                cursor = clearY;
                pending = Margins();
                cleared = true;
                atTop = false;
                // The child's own top margin goes; it sits at the float's bottom.
                c->margin[0] = 0;
            }
        }
        Margins estimate = pending;
        estimate.add(c->margin[0]);
        const float estY = (atTop && canCollapseTop) ? cursor : cursor + estimate.value();

        Space cs;
        cs.width = inner.width;
        cs.height = inner.height;
        cs.floats = &floats;
        cs.bfcX = inner.bfcX + c->margin[3];
        cs.bfcY = inner.bfcY + estY;
        float shiftX = 0;
        // A new formatting context beside floats takes the space between them.
        if (!floats.floats.empty() && establishesBfc(ctx, c) && c->kind != BoxKind::Table) {
            float l, r;
            floats.available(inner.bfcY + estY, 1, inner.bfcX, inner.bfcX + inner.width, l, r);
            if (r - l < inner.width) {
                cs.width = std::max(0.f, r - l);
                shiftX = l - inner.bfcX;
                cs.bfcX = l + c->margin[3];
            }
        }
        layoutBox(ctx, c, cs);
        if (cleared) {
            c->margin[0] = 0;
            c->topPos = c->topNeg = 0;
        }
        if (c->kind == BoxKind::Table || c->kind == BoxKind::Flex || c->kind == BoxKind::Grid ||
            c->kind == BoxKind::Replaced) {
            c->topPos = std::max(0.f, c->margin[0]);
            c->topNeg = std::min(0.f, c->margin[0]);
            c->bottomPos = std::max(0.f, c->margin[2]);
            c->bottomNeg = std::min(0.f, c->margin[2]);
            c->collapsedThrough = false;
        }
        c->x = b->contentX() + shiftX + c->margin[3];
        Margins m = pending;
        m.add(c->topPos, c->topNeg);
        if (c->collapsedThrough && !cleared) {
            // An empty block: its margins join the ones around it.
            m.add(c->bottomPos, c->bottomNeg);
            c->y = b->contentY() + cursor + ((atTop && canCollapseTop) ? 0 : m.value());
            pending = m;
            if (atTop && canCollapseTop) {
                b->topPos = std::max(b->topPos, m.pos);
                b->topNeg = std::min(b->topNeg, m.neg);
                pending = Margins();
            }
            continue;
        }
        if (atTop && canCollapseTop && !cleared) {
            b->topPos = std::max(b->topPos, m.pos);
            b->topNeg = std::min(b->topNeg, m.neg);
            c->y = b->contentY() + cursor;
        } else {
            c->y = b->contentY() + cursor + m.value();
        }
        cursor = c->y - b->contentY() + c->h;
        pending = Margins();
        pending.add(c->bottomPos, c->bottomNeg);
        atTop = false;
        if (b->baseline < 0 && c->baseline >= 0)
            b->baseline = c->y + c->baseline;
        if (c->lastBaseline >= 0)
            b->lastBaseline = c->y + c->lastBaseline;
        lastInFlow = c;
    }
    (void)lastInFlow;

    const ComputedStyle& s = *b->style;
    const bool heightAuto = b->anonymous || (!s.height.isSpecified() && !(s.aspectRatio > 0));
    const bool canCollapseBottom = !b->bfcRoot && b->border[2] == 0 && b->padding[2] == 0 && heightAuto;
    if (atTop) {
        // No in-flow content: an empty block lets its margins collapse through it.
        const bool empty = canCollapseTop && canCollapseBottom && !(s.minHeight.isSpecified() && s.minHeight.resolve(0, 0) > 0);
        if (empty) {
            b->topPos = std::max(b->topPos, pending.pos);
            b->topNeg = std::min(b->topNeg, pending.neg);
            b->bottomPos = std::max(b->bottomPos, b->topPos);
            b->bottomNeg = std::min(b->bottomNeg, b->topNeg);
            b->topPos = b->bottomPos;
            b->topNeg = b->bottomNeg;
            b->collapsedThrough = true;
            contentHeight = 0;
            return;
        }
        contentHeight = std::max(0.f, cursor + pending.value());
        return;
    }
    if (canCollapseBottom) {
        b->bottomPos = std::max(b->bottomPos, pending.pos);
        b->bottomNeg = std::min(b->bottomNeg, pending.neg);
        contentHeight = cursor;
    } else {
        contentHeight = std::max(0.f, cursor + pending.value());  // (a negative last margin makes the box shorter)
    }
}

}  // namespace webkit
