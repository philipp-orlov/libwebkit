// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Flexbox: items in order, their base sizes from flex-basis, lines when the container wraps, the flexible lengths
// (grow and shrink with min and max), the cross sizes (stretch), and the alignment on both axes.

#include <algorithm>
#include <cmath>
#include <vector>

#include "layout/layout.hpp"

namespace webkit {

namespace {

struct FlexItem
{
    LayoutBox* box;
    float base = 0;          ///< flex base size (border box)
    float hypothetical = 0;  ///< clamped by min and max
    float minMain = 0, maxMain = 1e9f;
    float main = 0;          ///< the final size (border box)
    float marginMainStart = 0, marginMainEnd = 0;
    bool autoMainStart = false, autoMainEnd = false;
    float cross = 0;  ///< border box
    bool frozen = false;
    float outerHypothetical() const { return hypothetical + marginMainStart + marginMainEnd; }
};

struct FlexLine
{
    std::size_t begin, end;
    float cross = 0;
    float crossOffset = 0;
    float baseline = 0;  ///< a row: the baseline of the items with align-self: baseline, from the top of the line
    float lastBelow = 0;  ///< a row: the last baseline of the items with align-self: last baseline, from the bottom of the line
};

Align selfAlign(const LayoutBox* item, const ComputedStyle& container)
{
    Align a = item->style->alignSelf;
    if (a == Align::Auto)
        a = container.alignItems;
    if (a == Align::Normal)
        a = Align::Stretch;
    return a;
}

/// An item of a row that is on the baseline of its line: `above` is from its top margin edge to its baseline (the
/// bottom of the box when it has no baseline).
/// An item of a row that is on the last baseline of its line: `below` is from its last baseline to its bottom margin
/// edge.
bool onLastBaseline(const LayoutBox* c, const ComputedStyle& container, float& below)
{
    if (selfAlign(c, container) != Align::LastBaseline || (!c->anonymous && (c->style->margin[0].isAuto() || c->style->margin[2].isAuto())))
        return false;
    below = c->margin[2] + (c->lastBaseline >= 0 ? c->h - c->lastBaseline : 0);
    return true;
}

bool onBaseline(const LayoutBox* c, const ComputedStyle& container, float& above)
{
    if (selfAlign(c, container) != Align::Baseline || (!c->anonymous && (c->style->margin[0].isAuto() || c->style->margin[2].isAuto())))
        return false;
    above = c->margin[0] + (c->baseline >= 0 ? c->baseline : c->h);
    return true;
}

void collectItems(LayoutContext& ctx, LayoutBox* b, std::vector<LayoutBox*>& out)
{
    for (LayoutBox* c = b->first; c; c = c->next) {
        if (c->isOutOfFlow()) {
            c->staticX = b->contentX();
            c->staticY = b->contentY();
            addPositioned(ctx, c);
            continue;
        }
        out.push_back(c);
    }
    std::stable_sort(out.begin(), out.end(), [](const LayoutBox* a, const LayoutBox* c) {
        return (a->style ? a->style->order : 0) < (c->style ? c->style->order : 0);
    });
}

float gapOf(const Length& l, float basis) { return l.isSpecified() ? std::max(0.f, l.resolve(basis, 0)) : 0; }

}  // namespace

void layoutFlex(LayoutContext& ctx, LayoutBox* b, const Space& inner, float& contentHeight)
{
    const ComputedStyle& s = *b->style;
    const bool row = s.flexDirection == FlexDirection::Row || s.flexDirection == FlexDirection::RowReverse;
    const bool reverse = s.flexDirection == FlexDirection::RowReverse || s.flexDirection == FlexDirection::ColumnReverse;
    const bool wrap = s.flexWrap != FlexWrap::Nowrap;
    const float mainSize = row ? inner.width : inner.height;  // < 0: indefinite
    const float crossSizeDefinite = row ? inner.height : inner.width;
    const float mainGap = row ? gapOf(s.columnGap, inner.width) : gapOf(s.rowGap, std::max(0.f, inner.height));
    const float crossGap = row ? gapOf(s.rowGap, std::max(0.f, inner.height)) : gapOf(s.columnGap, inner.width);

    std::vector<LayoutBox*> boxes;
    collectItems(ctx, b, boxes);
    std::vector<FlexItem> items;
    items.reserve(boxes.size());
    for (LayoutBox* c : boxes) {
        FlexItem it;
        it.box = c;
        resolveBoxModel(ctx, c, inner.width);
        const ComputedStyle& cs = *c->style;
        const float hx = horizontalExtras(c), vx = verticalExtras(c);
        const float mainExtras = row ? hx : vx;
        const float styleExtras = row ? widthExtras(c) : heightExtras(c);  // (0 with box-sizing: border-box)
        it.marginMainStart = row ? c->margin[3] : c->margin[0];
        it.marginMainEnd = row ? c->margin[1] : c->margin[2];
        it.autoMainStart = !c->anonymous && (row ? cs.margin[3].isAuto() : cs.margin[0].isAuto());
        it.autoMainEnd = !c->anonymous && (row ? cs.margin[1].isAuto() : cs.margin[2].isAuto());
        // The base size.
        const Length& basis = cs.flexBasis;
        const Length& mainProp = row ? cs.width : cs.height;
        float base = -1;
        // The height of the item's content at its width in a column (the measure of a base size from the content).
        auto contentMain = [&] {
            Space cs2;
            cs2.width = inner.width;
            cs2.height = -1;
            FloatContext floats;
            cs2.floats = &floats;
            if (selfAlign(c, s) != Align::Stretch || (!c->anonymous && cs.width.isSpecified()))
                cs2.shrinkToFit = true;
            else
                cs2.forcedWidth = std::max(0.f, inner.width - c->margin[1] - c->margin[3]);
            return measureItem(ctx, c, cs2);
        };
        float measured = -1;
        if (!c->anonymous && basis.isSpecified() && !(basis.hasPercent() && mainSize < 0)) {
            base = basis.resolve(std::max(0.f, mainSize), 0) + styleExtras;
        } else if (!c->anonymous && !cs.flexBasisContent && mainProp.isSpecified() && !(mainProp.hasPercent() && mainSize < 0)) {
            base = mainProp.resolve(std::max(0.f, mainSize), 0) + styleExtras;
        }
        if (base < 0) {
            if (row) {
                intrinsicWidths(ctx, c);
                base = c->maxContent;
                if (c->kind == BoxKind::Replaced) {
                    Space rs;
                    rs.width = inner.width;
                    rs.height = inner.height;
                    layoutReplaced(ctx, c, rs);
                    base = c->w;
                }
            } else {
                base = measured = contentMain();
            }
        }
        it.base = base;
        // min and max on the main axis.
        const Length& minL = row ? cs.minWidth : cs.minHeight;
        const Length& maxL = row ? cs.maxWidth : cs.maxHeight;
        const bool minSet = !c->anonymous && minL.isSpecified() && !(minL.hasPercent() && mainSize < 0);
        if (minSet)
            it.minMain = minL.resolve(std::max(0.f, mainSize), 0) + styleExtras;
        if (!c->anonymous && maxL.isSpecified() && !(maxL.hasPercent() && mainSize < 0))
            it.maxMain = maxL.resolve(std::max(0.f, mainSize), 0) + styleExtras;
        if (!minSet && row && minL.isAuto() && !cs.scrolls()) {
            // min-width: auto of a flex item: the min-content width of its content, but no more than its specified
            // width or its max-width.
            it.minMain = contentMinWidth(ctx, c);
            // (A replaced item whose width comes from its height and its ratio needs no more than that.)
            if (c->kind == BoxKind::Replaced && !c->anonymous && !cs.width.isSpecified() && cs.height.isSpecified())
                it.minMain = std::min(it.minMain, base);
            if (!c->anonymous && cs.width.isSpecified() && !(cs.width.hasPercent() && mainSize < 0))
                it.minMain = std::min(it.minMain, cs.width.resolve(std::max(0.f, mainSize), 0) + styleExtras);
            it.minMain = std::min(it.minMain, it.maxMain);
        } else if (!minSet && !row && minL.isAuto() && !cs.scrolls() && c->kind != BoxKind::Replaced) {
            // min-height: auto of an item in a column: the height of its content, but no more than its specified
            // height or its max-height. (In a column with no height to fit, it changes only a base size that is not
            // the content's, as of flex-basis: 0.)
            if (mainSize >= 0 || measured < 0) {
                it.minMain = measured >= 0 ? measured : contentMain();
                if (!c->anonymous && cs.height.isSpecified() && !cs.height.hasPercent())
                    it.minMain = std::min(it.minMain, cs.height.resolve(0, 0) + styleExtras);
                it.minMain = std::min(it.minMain, it.maxMain);
            }
        }
        it.minMain = std::max(it.minMain, mainExtras);
        it.hypothetical = std::max(it.minMain, std::min(it.base, it.maxMain));
        items.push_back(it);
    }

    // Lines.
    std::vector<FlexLine> lines;
    {
        std::size_t start = 0;
        float used = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const float outer = items[i].outerHypothetical();
            if (wrap && mainSize >= 0 && i > start && used + mainGap + outer > mainSize + 0.01f) {
                lines.push_back(FlexLine{start, i});
                start = i;
                used = 0;
            }
            used += (i > start ? mainGap : 0) + outer;
        }
        if (start < items.size() || lines.empty())
            lines.push_back(FlexLine{start, items.size()});
    }

    // A column of auto height: its height is that of its content, clamped by its min-height and max-height (or the
    // height that its parent's flexing gave it). The items flex in that height.
    float flexMain = mainSize;
    if (mainSize < 0 && !row && inner.forcedHeight >= 0) {
        flexMain = inner.forcedHeight;
    } else if (mainSize < 0 && !row) {
        float content = 0;
        for (const FlexLine& line : lines) {
            float sum = line.end - line.begin > 1 ? mainGap * float(line.end - line.begin - 1) : 0;
            for (std::size_t i = line.begin; i < line.end; ++i)
                sum += items[i].outerHypothetical();
            content = std::max(content, sum);
        }
        const float vx = verticalExtras(b);
        const float clamped = std::max(0.f, clampHeight(b, content + vx, -1) - vx);
        if (std::fabs(clamped - content) > 0.01f)
            flexMain = clamped;
    }

    // The flexible lengths of each line.
    float maxLineMain = 0;
    for (FlexLine& line : lines) {
        const std::size_t n = line.end - line.begin;
        float sumOuter = 0;
        for (std::size_t i = line.begin; i < line.end; ++i) {
            items[i].main = items[i].hypothetical;
            items[i].frozen = false;
            sumOuter += items[i].outerHypothetical();
        }
        const float gaps = n > 1 ? mainGap * float(n - 1) : 0;
        if (flexMain >= 0) {
            const float initialFree = flexMain - sumOuter - gaps;
            const bool grow = initialFree > 0;
            // Items that cannot flex freeze now.
            for (std::size_t i = line.begin; i < line.end; ++i) {
                const ComputedStyle& cs = *items[i].box->style;
                const float factor = grow ? cs.flexGrow : cs.flexShrink;
                if (factor == 0 || (grow && items[i].base > items[i].hypothetical) ||
                    (!grow && items[i].base < items[i].hypothetical)) {
                    items[i].frozen = true;
                    items[i].main = items[i].hypothetical;
                }
                if (!items[i].frozen)
                    items[i].main = items[i].base;
            }
            for (int round = 0; round < 10; ++round) {
                float used = gaps, sumFactor = 0, sumScaled = 0;
                bool any = false;
                for (std::size_t i = line.begin; i < line.end; ++i) {
                    const FlexItem& it = items[i];
                    used += (it.frozen ? it.main : it.base) + it.marginMainStart + it.marginMainEnd;
                    if (!it.frozen) {
                        any = true;
                        const ComputedStyle& cs = *it.box->style;
                        sumFactor += grow ? cs.flexGrow : cs.flexShrink;
                        sumScaled += cs.flexShrink * it.base;
                    }
                }
                if (!any)
                    break;
                float free = flexMain - used;
                if (grow && sumFactor < 1)
                    free = std::min(free, initialFree * sumFactor);
                float violation = 0;
                for (std::size_t i = line.begin; i < line.end; ++i) {
                    FlexItem& it = items[i];
                    if (it.frozen)
                        continue;
                    const ComputedStyle& cs = *it.box->style;
                    float target = it.base;
                    if (grow && sumFactor > 0)
                        target += free * cs.flexGrow / sumFactor;
                    else if (!grow && sumScaled > 0)
                        target += free * (cs.flexShrink * it.base) / sumScaled;
                    const float clamped = std::max(it.minMain, std::min(target, it.maxMain));
                    violation += clamped - target;
                    it.main = clamped;
                }
                // Freeze: all when no violation, else the ones that violated in the total's direction.
                for (std::size_t i = line.begin; i < line.end; ++i) {
                    FlexItem& it = items[i];
                    if (it.frozen)
                        continue;
                    if (violation == 0 || (violation > 0 && it.main <= it.minMain + 0.001f) ||
                        (violation < 0 && it.main >= it.maxMain - 0.001f))
                        it.frozen = true;
                }
                if (violation == 0)
                    break;
            }
        }
        float lineMain = gaps;
        for (std::size_t i = line.begin; i < line.end; ++i)
            lineMain += items[i].main + items[i].marginMainStart + items[i].marginMainEnd;
        maxLineMain = std::max(maxLineMain, lineMain);
    }
    const float usedMain = flexMain >= 0 ? flexMain : maxLineMain;

    // Cross sizes: lay out each item at its main size.
    for (FlexLine& line : lines) {
        float lineCross = 0, below = 0, lastAbove = 0;
        for (std::size_t i = line.begin; i < line.end; ++i) {
            FlexItem& it = items[i];
            LayoutBox* c = it.box;
            Space cs;
            cs.width = inner.width;
            cs.height = row ? inner.height : -1;
            FloatContext floats;
            cs.floats = &floats;
            if (row) {
                cs.forcedWidth = it.main;
            } else {
                cs.forcedHeight = it.main;
                cs.forcedHeightIndefinite = mainSize < 0 && (c->anonymous || !c->style->height.isFixed());
                const bool stretch = selfAlign(c, s) == Align::Stretch && (c->anonymous || !c->style->width.isSpecified());
                if (stretch)
                    cs.forcedWidth = std::max(0.f, inner.width - c->margin[1] - c->margin[3]);
                else
                    cs.shrinkToFit = true;
            }
            layoutItem(ctx, c, cs);
            it.cross = row ? c->h : c->w;
            const float marginsCross = row ? c->margin[0] + c->margin[2] : c->margin[1] + c->margin[3];
            lineCross = std::max(lineCross, it.cross + marginsCross);
            float above;
            if (row && onBaseline(c, s, above)) {
                line.baseline = std::max(line.baseline, above);
                below = std::max(below, it.cross + marginsCross - above);
            }
            if (float under; row && onLastBaseline(c, s, under)) {
                line.lastBelow = std::max(line.lastBelow, under);
                lastAbove = std::max(lastAbove, it.cross + marginsCross - under);
            }
        }
        line.cross = std::max({lineCross, line.baseline + below, lastAbove + line.lastBelow});
    }
    if (lines.size() == 1 && crossSizeDefinite >= 0)
        lines[0].cross = crossSizeDefinite;
    // The line of a single-line row of auto height is as tall as the container's min-height and max-height allow
    // (Flexbox 9.4 step 8), so its items stretch to a min-height. (A percentage of a height not known here counts as
    // none.)
    if (lines.size() == 1 && !wrap && row && crossSizeDefinite < 0) {
        const float vx = verticalExtras(b);
        lines[0].cross = std::max(0.f, clampHeight(b, lines[0].cross + vx, -1) - vx);
    }

    // align-content: the lines in the cross space.
    float totalCross = 0;
    for (std::size_t l = 0; l < lines.size(); ++l)
        totalCross += lines[l].cross + (l ? crossGap : 0);
    const float crossSpace = crossSizeDefinite >= 0 ? crossSizeDefinite : totalCross;
    {
        float free = crossSpace - totalCross;
        float offset = 0, between = crossGap;
        Align ac = s.alignContent;
        if (lines.size() > 1 || wrap) {
            if ((ac == Align::Normal || ac == Align::Stretch) && free > 0) {
                const float each = free / float(lines.size());
                for (FlexLine& line : lines)
                    line.cross += each;
                free = 0;
            } else if (ac == Align::Center) {
                offset = free / 2;
            } else if (ac == Align::End) {
                offset = free;
            } else if (ac == Align::SpaceBetween && lines.size() > 1) {
                between += std::max(0.f, free) / float(lines.size() - 1);
            } else if (ac == Align::SpaceAround) {
                between += std::max(0.f, free) / float(lines.size());
                offset = std::max(0.f, free) / float(lines.size()) / 2;
            } else if (ac == Align::SpaceEvenly) {
                between += std::max(0.f, free) / float(lines.size() + 1);
                offset = std::max(0.f, free) / float(lines.size() + 1);
            }
        }
        float pos = offset;
        for (FlexLine& line : lines) {
            line.crossOffset = pos;
            pos += line.cross + between;
        }
        if (s.flexWrap == FlexWrap::WrapReverse) {
            for (FlexLine& line : lines)
                line.crossOffset = crossSpace - line.crossOffset - line.cross;
        }
    }

    // Stretch, then place.
    b->baseline = b->lastBaseline = -1;
    for (FlexLine& line : lines) {
        const std::size_t n = line.end - line.begin;
        float used = n > 1 ? mainGap * float(n - 1) : 0;
        int autoMargins = 0;
        for (std::size_t i = line.begin; i < line.end; ++i) {
            used += items[i].main + items[i].marginMainStart + items[i].marginMainEnd;
            autoMargins += int(items[i].autoMainStart) + int(items[i].autoMainEnd);
        }
        float free = usedMain - used;
        float start = 0, between = mainGap;
        if (autoMargins > 0 && free > 0) {
            const float each = free / float(autoMargins);
            for (std::size_t i = line.begin; i < line.end; ++i) {
                if (items[i].autoMainStart)
                    items[i].marginMainStart += each;
                if (items[i].autoMainEnd)
                    items[i].marginMainEnd += each;
            }
            free = 0;
        }
        switch (s.justifyContent) {
        case Align::End:
        case Align::Right: start = free; break;
        case Align::Center: start = free / 2; break;
        case Align::SpaceBetween:
            if (n > 1 && free > 0)
                between += free / float(n - 1);
            break;
        case Align::SpaceAround:
            if (free > 0) {
                between += free / float(n);
                start = free / float(n) / 2;
            }
            break;
        case Align::SpaceEvenly:
            if (free > 0) {
                between += free / float(n + 1);
                start = free / float(n + 1);
            }
            break;
        default: break;
        }
        float pos = start;
        for (std::size_t k = 0; k < n; ++k) {
            FlexItem& it = items[line.begin + k];
            LayoutBox* c = it.box;
            const float marginCrossStart = row ? c->margin[0] : c->margin[3];
            const float marginCrossEnd = row ? c->margin[2] : c->margin[1];
            Align a = selfAlign(c, s);
            const bool crossAuto = c->anonymous || !(row ? c->style->height.isSpecified() : c->style->width.isSpecified());
            if (a == Align::Stretch && crossAuto) {
                const float target = std::max(0.f, line.cross - marginCrossStart - marginCrossEnd);
                if (row && std::abs(target - c->h) > 0.01f) {
                    Space cs;
                    cs.width = inner.width;
                    cs.height = target;
                    FloatContext floats;
                    cs.floats = &floats;
                    cs.forcedWidth = it.main;
                    cs.forcedHeight = target;
                    layoutItem(ctx, c, cs);
                }
                it.cross = row ? c->h : c->w;
            }
            float crossPos = marginCrossStart;
            const float crossFree = line.cross - it.cross - marginCrossStart - marginCrossEnd;
            const bool crossAutoStart = !c->anonymous && (row ? c->style->margin[0].isAuto() : c->style->margin[3].isAuto());
            const bool crossAutoEnd = !c->anonymous && (row ? c->style->margin[2].isAuto() : c->style->margin[1].isAuto());
            if (crossAutoStart && crossAutoEnd)
                crossPos += std::max(0.f, crossFree) / 2;
            else if (crossAutoStart)
                crossPos += std::max(0.f, crossFree);
            else if (crossAutoEnd)
                ;
            else if (float above; row && onBaseline(c, s, above))
                crossPos += line.baseline - above;
            else if (float under; row && onLastBaseline(c, s, under))
                crossPos += crossFree - (line.lastBelow - under);
            else if (a == Align::Center)
                crossPos += crossFree / 2;
            else if (a == Align::End || (a == Align::Right && !row))
                crossPos += crossFree;
            const float mainPos = pos + it.marginMainStart;
            const float mainFinal = reverse ? usedMain - mainPos - it.main : mainPos;
            if (row) {
                c->x = b->contentX() + mainFinal;
                c->y = b->contentY() + line.crossOffset + crossPos;
            } else {
                c->x = b->contentX() + line.crossOffset + crossPos;
                c->y = b->contentY() + mainFinal;
            }
            pos += it.marginMainStart + it.main + it.marginMainEnd + between;
            if (b->baseline < 0 && c->baseline >= 0)
                b->baseline = c->y + c->baseline;
        }
    }
    if (b->baseline < 0 && !items.empty())
        b->baseline = items[0].box->y + items[0].box->h;
    b->lastBaseline = b->baseline;
    contentHeight = row ? crossSpace : usedMain;
    if (!row && mainSize < 0)
        contentHeight = maxLineMain;
}

void flexIntrinsicWidths(LayoutContext& ctx, LayoutBox* b, float& minContent, float& maxContent)
{
    const ComputedStyle& s = *b->style;
    const bool row = s.flexDirection == FlexDirection::Row || s.flexDirection == FlexDirection::RowReverse;
    const float gap = row && s.columnGap.isFixed() ? s.columnGap.px : 0;
    minContent = maxContent = 0;
    int n = 0;
    for (LayoutBox* c = b->first; c; c = c->next) {
        if (c->isOutOfFlow())
            continue;
        intrinsicWidths(ctx, c);
        const float margins = (c->style->margin[1].isFixed() ? c->style->margin[1].px : 0) +
                              (c->style->margin[3].isFixed() ? c->style->margin[3].px : 0);
        if (row) {
            maxContent += c->maxContent + margins + (n ? gap : 0);
            if (s.flexWrap == FlexWrap::Nowrap)
                minContent += c->minContent + margins + (n ? gap : 0);
            else
                minContent = std::max(minContent, c->minContent + margins);
        } else {
            maxContent = std::max(maxContent, c->maxContent + margins);
            minContent = std::max(minContent, c->minContent + margins);
        }
        ++n;
    }
}

}  // namespace webkit
