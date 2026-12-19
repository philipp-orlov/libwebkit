// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tables with the automatic layout: the grid of cells (colspan, rowspan), the column widths from the cells' minimum
// and maximum widths, the row heights, vertical-align in the cells, captions, and border-spacing. table-layout: fixed
// takes the widths of the first row.

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include "dom/document.hpp"
#include "layout/layout.hpp"

namespace webkit {

namespace {

struct Cell
{
    LayoutBox* box;
    LayoutBox* row;
    int r, c, rowSpan, colSpan;
    float need = 0;  ///< the height of the content, or the height the cell asks for when that is more
};

struct TableGrid
{
    std::vector<LayoutBox*> rows;   ///< in display order
    std::vector<LayoutBox*> groups; ///< the group of each row
    std::vector<Cell> cells;
    std::vector<LayoutBox*> captions;
    int cols = 0;
};

TableGrid buildGrid(LayoutBox* table)
{
    TableGrid g;
    std::vector<LayoutBox*> head, body, foot;
    for (LayoutBox* c = table->first; c; c = c->next) {
        if (c->kind == BoxKind::TableRowGroup) {
            const Display d = c->style->display;
            (d == Display::TableHeaderGroup && head.empty() ? head : d == Display::TableFooterGroup && foot.empty() ? foot : body).push_back(c);
        } else if (c->kind == BoxKind::Block && c->style && c->style->display == Display::TableCaption) {
            g.captions.push_back(c);
        }
    }
    std::vector<LayoutBox*> groups;
    groups.insert(groups.end(), head.begin(), head.end());
    groups.insert(groups.end(), body.begin(), body.end());
    groups.insert(groups.end(), foot.begin(), foot.end());
    std::vector<std::vector<bool>> used;
    for (LayoutBox* group : groups) {
        for (LayoutBox* row = group->first; row; row = row->next) {
            if (row->kind != BoxKind::TableRow)
                continue;
            const int r = int(g.rows.size());
            g.rows.push_back(row);
            g.groups.push_back(group);
            if (int(used.size()) <= r)
                used.resize(std::size_t(r + 1));
            int c = 0;
            for (LayoutBox* cell = row->first; cell; cell = cell->next) {
                if (cell->kind != BoxKind::TableCell)
                    continue;
                auto& line = used[std::size_t(r)];
                while (c < int(line.size()) && line[std::size_t(c)])
                    ++c;
                const int cs = cell->colspan, rs = cell->rowspan;
                for (int y = r; y < r + rs; ++y) {
                    if (int(used.size()) <= y)
                        used.resize(std::size_t(y + 1));
                    auto& l = used[std::size_t(y)];
                    if (int(l.size()) < c + cs)
                        l.resize(std::size_t(c + cs), false);
                    for (int x = c; x < c + cs; ++x)
                        l[std::size_t(x)] = true;
                }
                g.cells.push_back(Cell{cell, row, r, c, rs, cs});
                cell->row = std::uint16_t(r);
                cell->column = std::uint16_t(c);
                g.cols = std::max(g.cols, c + cs);
                c += cs;
            }
        }
    }
    // A rowspan cannot reach past the last row.
    for (Cell& cell : g.cells)
        cell.rowSpan = std::max(1, std::min(cell.rowSpan, int(g.rows.size()) - cell.r));
    return g;
}

float spacingH(const ComputedStyle& s) { return s.borderCollapse ? 0 : s.borderSpacingH; }
float spacingV(const ComputedStyle& s) { return s.borderCollapse ? 0 : s.borderSpacingV; }

void columnWidths(LayoutContext& ctx, const TableGrid& g, std::vector<float>& mins, std::vector<float>& maxs,
                  std::vector<float>& fixedWidths, float spacing)
{
    mins.assign(std::size_t(g.cols), 0);
    maxs.assign(std::size_t(g.cols), 0);
    fixedWidths.assign(std::size_t(g.cols), -1);
    for (int pass = 0; pass < 2; ++pass) {
        for (const Cell& cell : g.cells) {
            if ((pass == 0) != (cell.colSpan == 1))
                continue;
            LayoutBox* b = cell.box;
            intrinsicWidths(ctx, b);
            float mn = b->minContent, mx = b->maxContent;
            const Length& w = b->style->width;
            if (w.kind == Length::Fixed) {
                resolveBoxModel(ctx, b, 0);
                const float fw = w.px + (b->style->boxSizing == BoxSizing::ContentBox ? horizontalExtras(b) : 0);
                mx = std::max(mn, fw);
                mn = std::max(mn, fw);
                if (cell.colSpan == 1)
                    fixedWidths[std::size_t(cell.c)] = std::max(fixedWidths[std::size_t(cell.c)], fw);
            }
            if (cell.colSpan == 1) {
                mins[std::size_t(cell.c)] = std::max(mins[std::size_t(cell.c)], mn);
                maxs[std::size_t(cell.c)] = std::max(maxs[std::size_t(cell.c)], mx);
                continue;
            }
            // A spanning cell: its columns are at least as wide as it in all. Each column takes the part of its
            // preferred width in that of the columns that are left, as in Safari. (The cell has the spacing between
            // its columns too.)
            const float between = spacing * float(cell.colSpan - 1);
            float spanMin = 0, spanMax = 0;
            for (int k = cell.c; k < cell.c + cell.colSpan; ++k) {
                spanMin += mins[std::size_t(k)];
                spanMax += maxs[std::size_t(k)];
            }
            if (float left = mn - between; left > spanMin) {
                float restMax = spanMax, restMin = spanMin;
                for (int k = cell.c; k < cell.c + cell.colSpan; ++k) {
                    float& min = mins[std::size_t(k)];
                    const float max = maxs[std::size_t(k)];
                    const int columnsLeft = cell.c + cell.colSpan - k;
                    float width = std::max(min, restMax > 0 ? left * max / restMax : left / float(columnsLeft));
                    width = std::min(min + (left - restMin), width);
                    restMax -= max;
                    restMin -= min;
                    left -= width;
                    min = width;
                }
            }
            if (float left = mx - between; left > spanMax) {
                float rest = spanMax;
                for (int k = cell.c; k < cell.c + cell.colSpan; ++k) {
                    float& max = maxs[std::size_t(k)];
                    const int columnsLeft = cell.c + cell.colSpan - k;
                    const float before = max;
                    max = std::max(max, rest > 0 ? left * max / rest : left / float(columnsLeft));
                    rest -= before;
                    left -= max;
                }
            }
        }
    }
    for (std::size_t k = 0; k < mins.size(); ++k)
        maxs[k] = std::max(maxs[k], mins[k]);
}

}  // namespace

void shiftContent(LayoutBox* b, float dy)
{
    for (std::uint32_t i = 0; i < b->lineCount; ++i) {
        b->lines[i].y += dy;
        b->lines[i].baseline += dy;
    }
    for (LayoutBox* c = b->first; c; c = c->next) {
        if (c->kind == BoxKind::Inline || c->kind == BoxKind::Text) {
            for (std::uint32_t i = 0; i < c->fragmentCount; ++i) {
                c->fragments[i].y += dy;
                c->fragments[i].baseline += dy;
            }
            if (c->kind == BoxKind::Inline)
                shiftContent(c, dy);
        } else {
            c->y += dy;
        }
    }
}

/// The widths that <col> elements give to the columns (px; -1 for none). A <col> counts for `span` columns, as a
/// <colgroup> without a <col> does.
void colElementWidths(const LayoutBox* table, std::vector<float>& widths)
{
    std::size_t k = 0;
    auto add = [&](const LayoutBox* col) {
        long span = 1;
        if (col->element)
            if (const std::string_view text = col->element->attribute(names::span); !text.empty())
                span = std::clamp(std::strtol(std::string(text).c_str(), nullptr, 10), 1L, 1000L);
        const Length& w = col->style->width;
        for (long i = 0; i < span && k < widths.size(); ++i, ++k)
            if (w.kind == Length::Fixed)
                widths[k] = w.px;
    };
    for (const LayoutBox* c = table->first; c; c = c->next) {
        if (c->kind != BoxKind::TableColumn || !c->style)
            continue;
        bool any = false;
        for (const LayoutBox* col = c->first; col; col = col->next)
            if (col->kind == BoxKind::TableColumn && col->style) {
                add(col);
                any = true;
            }
        if (!any)
            add(c);
    }
}

void layoutTable(LayoutContext& ctx, LayoutBox* b, const Space& space)
{
    const ComputedStyle& s = *b->style;
    TableGrid g = buildGrid(b);
    const float hs = spacingH(s), vs = spacingV(s);
    std::vector<float> mins, maxs, fixedWidths;
    columnWidths(ctx, g, mins, maxs, fixedWidths, spacingH(*b->style));
    // The width of a <col>: the column is at least that wide, and has that width in a fixed layout (where it wins
    // over the width of a cell).
    std::vector<float> colWidths(std::size_t(g.cols), -1);
    colElementWidths(b, colWidths);
    for (std::size_t k = 0; k < colWidths.size(); ++k) {
        if (colWidths[k] < 0)
            continue;
        fixedWidths[k] = s.tableLayoutFixed ? colWidths[k] : std::max(fixedWidths[k], colWidths[k]);
        mins[k] = std::max(mins[k], colWidths[k]);
        maxs[k] = std::max(maxs[k], colWidths[k]);
    }
    const int n = g.cols;
    float sumMin = 0, sumMax = 0;
    for (int k = 0; k < n; ++k) {
        sumMin += mins[std::size_t(k)];
        sumMax += maxs[std::size_t(k)];
    }
    const float spacing = hs * float(n + 1);
    // A width in percent on a cell of one column: that part of the table's width goes to the column (auto layout).
    std::vector<float> percents(std::size_t(n), 0);
    bool anyPercent = false;
    if (!s.tableLayoutFixed)
        for (const Cell& cell : g.cells)
            if (const Length& w = cell.box->style->width; cell.colSpan == 1 && w.kind == Length::Percent && w.percent > 0) {
                percents[std::size_t(cell.c)] = std::max(percents[std::size_t(cell.c)], w.percent);
                anyPercent = true;
            }

    // The table's width: specified, or the columns' preferred width within the space.
    resolveBoxModel(ctx, b, space.width);
    const float extras = horizontalExtras(b);
    const bool autoWidth = !s.width.isSpecified() && space.forcedWidth < 0;
    if (autoWidth) {
        const float available = space.width - b->margin[1] - b->margin[3];
        b->minContent = sumMin + spacing + extras;
        // The preferred width: each column with a percent is that part of it, and the other columns fit in the rest.
        float preferred = sumMax;
        if (anyPercent) {
            float percentSum = 0, restMax = 0;
            for (int k = 0; k < n; ++k) {
                if (percents[std::size_t(k)] > 0) {
                    percentSum += percents[std::size_t(k)];
                    preferred = std::max(preferred, maxs[std::size_t(k)] * 100 / percents[std::size_t(k)]);
                } else {
                    restMax += maxs[std::size_t(k)];
                }
            }
            if (restMax > 0)
                preferred = percentSum < 100 ? std::max(preferred, restMax * 100 / (100 - percentSum)) : std::max(preferred, available);
        }
        b->maxContent = preferred + spacing + extras;
        for (LayoutBox* cap : g.captions) {
            intrinsicWidths(ctx, cap);
            b->minContent = std::max(b->minContent, cap->minContent + extras);
        }
        b->maxContent = std::max(b->maxContent, b->minContent);
        Space fit = space;
        fit.shrinkToFit = true;
        computeWidth(ctx, b, fit);
        b->w = std::min(std::max(b->minContent, available), b->maxContent);
    } else {
        computeWidth(ctx, b, space);
        if (s.tableLayoutFixed) {
            // A fixed layout does not look at the content: the table is as wide as it says, or as its columns say.
            float set = 0;
            for (int k = 0; k < n; ++k)
                set += std::max(0.f, fixedWidths[std::size_t(k)]);
            b->w = std::max(b->w, set + spacing + extras);
        } else {
            b->w = std::max(b->w, sumMin + spacing + extras);
        }
    }
    // Auto margins center the table.
    if (autoWidth && s.margin[1].isAuto() && s.margin[3].isAuto() && b->inFlow())
        b->margin[1] = b->margin[3] = std::max(0.f, (space.width - b->w) / 2);
    else
        centerInAlignedParent(b, space.width);
    const float inner = b->w - extras;
    const float avail = std::max(0.f, inner - spacing);

    if (anyPercent) {
        // The columns with a percent have that part of the width (at least their content, and 100% in all).
        float budget = 100, percentWidth = 0, otherMin = 0;
        std::vector<float> wanted(std::size_t(n), 0);
        for (int k = 0; k < n; ++k) {
            const std::size_t i = std::size_t(k);
            if (percents[i] > 0) {
                const float part = std::min(percents[i], budget);
                budget -= part;
                wanted[i] = avail * part / 100;
                percentWidth += wanted[i];
            } else {
                otherMin += mins[i];
            }
        }
        // (With the least widths of the other columns they can be too much: then they share what is left. A column
        // whose content needs more than its part keeps the width of its content, and is one of the other columns.)
        std::vector<bool> content(std::size_t(n), false);
        float scale = 1;
        for (bool again = true; again;) {
            again = false;
            float taken = otherMin;
            percentWidth = 0;
            for (std::size_t i = 0; i < std::size_t(n); ++i)
                if (percents[i] > 0)
                    (content[i] ? taken : percentWidth) += content[i] ? mins[i] : wanted[i];
            scale = percentWidth + taken > avail && percentWidth > 0 ? std::max(0.f, avail - taken) / percentWidth : 1;
            for (std::size_t i = 0; i < std::size_t(n); ++i)
                if (percents[i] > 0 && !content[i] && mins[i] > wanted[i] * scale)
                    content[i] = again = true;
        }
        sumMin = sumMax = 0;
        for (int k = 0; k < n; ++k) {
            const std::size_t i = std::size_t(k);
            if (percents[i] > 0)
                mins[i] = maxs[i] = fixedWidths[i] = content[i] ? mins[i] : wanted[i] * scale;
            sumMin += mins[i];
            sumMax += maxs[i];
        }
    }
    std::vector<float> cols(std::size_t(n), 0);
    if (s.tableLayoutFixed && !autoWidth) {
        // The cells of the first row give widths too: a part of the table's width in percent, and the width of a cell
        // over more than one column, in equal parts. (A <col> and a cell of one column with a length are in already.)
        for (const Cell& cell : g.cells) {
            if (cell.r != 0)
                continue;
            const Length& w = cell.box->style->width;
            float width = -1;
            if (w.kind == Length::Percent)
                width = avail * w.percent / 100;
            else if (w.kind == Length::Fixed && cell.colSpan > 1)
                width = w.px + (cell.box->style->boxSizing == BoxSizing::ContentBox ? horizontalExtras(cell.box) : 0);
            if (width < 0)
                continue;
            for (int k = cell.c; k < cell.c + cell.colSpan; ++k)
                if (fixedWidths[std::size_t(k)] < 0)
                    fixedWidths[std::size_t(k)] = width / float(cell.colSpan);
        }
        // (Percents over 100% in all: they share the width in their proportions.)
        float percentSet = 0;
        for (const Cell& cell : g.cells)
            if (cell.r == 0 && cell.box->style->width.kind == Length::Percent)
                percentSet += avail * cell.box->style->width.percent / 100;
        if (percentSet > avail)
            for (const Cell& cell : g.cells)
                if (cell.r == 0 && cell.box->style->width.kind == Length::Percent)
                    for (int k = cell.c; k < cell.c + cell.colSpan; ++k)
                        fixedWidths[std::size_t(k)] *= avail / percentSet;
        float set = 0;
        int unset = 0;
        for (int k = 0; k < n; ++k) {
            if (fixedWidths[std::size_t(k)] >= 0) {
                cols[std::size_t(k)] = fixedWidths[std::size_t(k)];
                set += cols[std::size_t(k)];
            } else {
                ++unset;
            }
        }
        for (int k = 0; k < n; ++k)
            if (fixedWidths[std::size_t(k)] < 0)
                cols[std::size_t(k)] = unset ? std::max(0.f, avail - set) / float(unset) : 0;
    } else if (sumMax <= avail) {
        // Room for all: the extra goes to the columns by their preferred widths (fixed-width ones last).
        float extra = avail - sumMax;
        float flexibleMax = 0;
        for (int k = 0; k < n; ++k)
            if (fixedWidths[std::size_t(k)] < 0)
                flexibleMax += maxs[std::size_t(k)];
        for (int k = 0; k < n; ++k) {
            cols[std::size_t(k)] = maxs[std::size_t(k)];
            if ((!autoWidth || anyPercent) && extra > 0) {
                if (flexibleMax > 0) {
                    if (fixedWidths[std::size_t(k)] < 0)
                        cols[std::size_t(k)] += extra * maxs[std::size_t(k)] / flexibleMax;
                } else if (sumMax > 0) {
                    cols[std::size_t(k)] += extra * maxs[std::size_t(k)] / sumMax;
                } else {
                    cols[std::size_t(k)] += extra / float(n);
                }
            }
        }
    } else if (sumMin >= avail) {
        cols = mins;
    } else {
        const float t = (avail - sumMin) / std::max(0.001f, sumMax - sumMin);
        for (int k = 0; k < n; ++k)
            cols[std::size_t(k)] = mins[std::size_t(k)] + (maxs[std::size_t(k)] - mins[std::size_t(k)]) * t;
    }
    std::vector<float> colX(std::size_t(n) + 1, 0);
    colX[0] = hs;
    for (int k = 0; k < n; ++k)
        colX[std::size_t(k) + 1] = colX[std::size_t(k)] + cols[std::size_t(k)] + hs;

    // Captions on top (or at the bottom).
    float y = b->contentY();
    float captionBottomHeight = 0;
    for (LayoutBox* cap : g.captions) {
        Space cs;
        cs.width = inner;
        FloatContext floats;
        cs.floats = &floats;
        layoutBox(ctx, cap, cs);
        cap->x = b->contentX() + cap->margin[3];
        if (!cap->style->captionBottom) {  // (caption-side is of the caption; it inherits from the table)
            cap->y = y + cap->margin[0];
            y += cap->h + cap->margin[0] + cap->margin[2];
        } else {
            captionBottomHeight += cap->h + cap->margin[0] + cap->margin[2];
        }
    }

    // Cells at their widths; row heights.
    const std::size_t rowCount = g.rows.size();
    std::vector<float> rowH(rowCount, 0);
    for (std::size_t r = 0; r < rowCount; ++r) {
        const float specified = specifiedHeight(g.rows[r], -1);
        if (specified > 0)
            rowH[r] = specified;
    }
    for (Cell& cell : g.cells) {
        const float w = colX[std::size_t(cell.c + cell.colSpan)] - colX[std::size_t(cell.c)] - hs;
        Space cs;
        // (A padding in percent is a part of the table's width, not of the column's.)
        cs.width = inner;
        FloatContext floats;
        cs.floats = &floats;
        cs.forcedWidth = w;
        layoutBox(ctx, cell.box, cs);
        // The height a cell asks for is its least height.
        cell.need = std::max(cell.box->h, specifiedHeight(cell.box, -1));
        if (cell.rowSpan == 1)
            rowH[std::size_t(cell.r)] = std::max(rowH[std::size_t(cell.r)], cell.need);
    }
    for (const Cell& cell : g.cells) {
        if (cell.rowSpan <= 1)
            continue;
        float have = vs * float(cell.rowSpan - 1);
        for (int r = cell.r; r < cell.r + cell.rowSpan; ++r)
            have += rowH[std::size_t(r)];
        if (cell.need > have)
            rowH[std::size_t(cell.r + cell.rowSpan - 1)] += cell.need - have;
    }
    // A specified table height: the rows share the extra, a taller row gets more of it.
    float rowsTotal = vs * float(rowCount + 1);
    for (float h : rowH)
        rowsTotal += h;
    const float fixedHeight = specifiedHeight(b, space.height);
    if (fixedHeight >= 0 && rowCount > 0) {
        const float want = fixedHeight - verticalExtras(b) - (y - b->contentY()) - captionBottomHeight;
        if (want > rowsTotal) {
            const float extra = want - rowsTotal, sum = rowsTotal - vs * float(rowCount + 1);
            for (float& h : rowH)
                h += sum > 0 ? extra * h / sum : extra / float(rowCount);
            rowsTotal = want;
        }
    }
    std::vector<float> rowY(rowCount + 1, 0);
    rowY[0] = vs;
    for (std::size_t r = 0; r < rowCount; ++r)
        rowY[r + 1] = rowY[r] + rowH[r] + vs;

    // Row groups and rows get boxes that cover their rows; cells sit in their rows.
    const float gridTop = y;
    for (std::size_t r = 0; r < rowCount; ++r) {
        LayoutBox* group = g.groups[r];
        LayoutBox* row = g.rows[r];
        resolveBoxModel(ctx, group, inner);
        resolveBoxModel(ctx, row, inner);
        // The group spans from its first row to its last.
        std::size_t first = r, last = r;
        while (first > 0 && g.groups[first - 1] == group)
            --first;
        while (last + 1 < rowCount && g.groups[last + 1] == group)
            ++last;
        group->x = b->contentX();
        group->y = gridTop + rowY[first];
        group->w = inner;
        group->h = rowY[last + 1] - rowY[first] - vs;
        row->x = 0;
        row->y = rowY[r] - rowY[first];
        row->w = inner;
        row->h = rowH[r];
    }
    for (Cell& cell : g.cells) {
        LayoutBox* c = cell.box;
        const float h = rowY[std::size_t(cell.r + cell.rowSpan)] - rowY[std::size_t(cell.r)] - vs;
        const float contentH = c->h;
        c->x = colX[std::size_t(cell.c)];
        c->y = 0;
        c->h = h;
        // vertical-align in the cell.
        const float free = h - contentH;
        if (free > 0) {
            const VerticalAlign va = c->style->verticalAlign;
            float dy = 0;
            if (va == VerticalAlign::Middle)
                dy = free / 2;
            else if (va == VerticalAlign::Bottom)
                dy = free;
            if (dy > 0)
                shiftContent(c, dy);
            if (c->baseline >= 0)
                c->baseline += dy;
        }
    }
    float contentHeight = (y - b->contentY()) + (rowCount ? rowY[rowCount] : 0) + captionBottomHeight;
    float cy = gridTop + (rowCount ? rowY[rowCount] : 0);
    for (LayoutBox* cap : g.captions) {
        if (!cap->style->captionBottom)
            continue;
        cap->y = cy + cap->margin[0];
        cy += cap->h + cap->margin[0] + cap->margin[2];
    }
    float h = contentHeight + verticalExtras(b);
    if (fixedHeight >= 0)
        h = std::max(h, fixedHeight);
    b->h = h;
    b->topPos = std::max(0.f, b->margin[0]);
    b->topNeg = std::min(0.f, b->margin[0]);
    b->bottomPos = std::max(0.f, b->margin[2]);
    b->bottomNeg = std::min(0.f, b->margin[2]);
    // The baseline: the first row's first cell.
    b->baseline = b->lastBaseline = -1;
    for (const Cell& cell : g.cells) {
        if (cell.r == 0 && cell.box->baseline >= 0) {
            LayoutBox* group = g.groups[0];
            b->baseline = group->y + cell.row->y + cell.box->baseline;
            break;
        }
    }
    b->lastBaseline = b->baseline;
}

void tableIntrinsicWidths(LayoutContext& ctx, LayoutBox* b, float& minContent, float& maxContent)
{
    TableGrid g = buildGrid(b);
    std::vector<float> mins, maxs, fixedWidths;
    columnWidths(ctx, g, mins, maxs, fixedWidths, spacingH(*b->style));
    const float spacing = spacingH(*b->style) * float(g.cols + 1);
    minContent = spacing;
    maxContent = spacing;
    for (float v : mins)
        minContent += v;
    for (float v : maxs)
        maxContent += v;
    for (LayoutBox* cap : g.captions) {
        intrinsicWidths(ctx, cap);
        minContent = std::max(minContent, cap->minContent);
    }
}

}  // namespace webkit
