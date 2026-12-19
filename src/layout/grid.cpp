// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Grid: the explicit tracks of the template (repeat, auto-fill), named areas, placement of the items (explicit lines,
// spans, then auto placement), the sizes of the tracks (fixed, percentages, auto and content sizes, fr), and the
// alignment of the items in their areas.

#include <algorithm>
#include <string>
#include <vector>

#include "layout/layout.hpp"

namespace webkit {

namespace {

struct Area
{
    std::string name;
    int rowStart, rowEnd, colStart, colEnd;  ///< 0-based lines
};

std::vector<Area> parseAreas(const char* text, int& rows, int& cols)
{
    std::vector<Area> areas;
    rows = cols = 0;
    if (!text)
        return areas;
    std::string_view all(text);
    int r = 0;
    std::size_t pos = 0;
    while (pos <= all.size()) {
        std::size_t nl = all.find('\n', pos);
        if (nl == std::string_view::npos)
            nl = all.size();
        std::string_view line = all.substr(pos, nl - pos);
        int c = 0;
        std::size_t k = 0;
        while (k < line.size()) {
            while (k < line.size() && line[k] == ' ')
                ++k;
            if (k >= line.size())
                break;
            std::size_t start = k;
            while (k < line.size() && line[k] != ' ')
                ++k;
            std::string name(line.substr(start, k - start));
            if (name.find_first_not_of('.') != std::string::npos) {
                auto it = std::find_if(areas.begin(), areas.end(), [&](const Area& a) { return a.name == name; });
                if (it == areas.end())
                    areas.push_back(Area{name, r, r + 1, c, c + 1});
                else {
                    it->rowEnd = std::max(it->rowEnd, r + 1);
                    it->colEnd = std::max(it->colEnd, c + 1);
                    it->rowStart = std::min(it->rowStart, r);
                    it->colStart = std::min(it->colStart, c);
                }
            }
            ++c;
        }
        cols = std::max(cols, c);
        ++r;
        pos = nl + 1;
    }
    rows = r;
    return areas;
}

struct Placement
{
    LayoutBox* box;
    int row, col, rowSpan, colSpan;
};

/// The width an item asks for at least (CSS Grid 6.6, the minimum contribution): a min-width that is not auto; else its
/// min-content width, but a scroll container with no width of its own needs nothing (its automatic minimum is 0). A
/// width that is no percentage is the minimum.
float minimumWidth(const LayoutBox* b)
{
    const ComputedStyle& s = *b->style;
    if (s.minWidth.isSpecified() && !(s.width.isSpecified() && !s.width.hasPercent()))
        return s.minWidth.isFixed() ? s.minWidth.px + widthExtras(b) : 0;
    if (s.overflowX == Overflow::Visible || s.overflowX == Overflow::Clip || (s.width.isSpecified() && !s.width.hasPercent()))
        return b->minContent;
    return 0;
}

float trackFixed(const GridTrack& t, float basis)
{
    if (t.kind == GridTrack::Fixed)
        return t.value;
    if (t.kind == GridTrack::Percent)
        return basis >= 0 ? basis * t.value / 100 : 0;
    if (t.kind == GridTrack::Calc)
        return t.length->resolve(std::max(basis, 0.f));
    return -1;
}

/// The explicit tracks, with auto-fill repetitions for the available size.
std::vector<GridTrack> explicitTracks(const GridTrackList* list, float available, float gap)
{
    std::vector<GridTrack> out;
    if (!list)
        return out;
    int repeats = 1;
    if (list->autoRepeatAt != 0xFFFF) {
        float fixedTotal = 0, repeatSize = 0;
        for (std::uint16_t i = 0; i < list->count; ++i) {
            const GridTrack& t = list->tracks[i];
            float v = trackFixed(t, available);
            if (v < 0 && t.hasMin && t.minKind == GridTrack::Fixed)
                v = t.minValue;
            if (v < 0)
                v = 0;
            if (i >= list->autoRepeatAt && i < list->autoRepeatAt + list->autoRepeatCount)
                repeatSize += v + gap;
            else
                fixedTotal += v + gap;
        }
        repeats = 1;
        if (available > 0 && repeatSize > 0)
            repeats = std::max(1, int((available - fixedTotal + gap) / repeatSize));
        repeats = std::min(repeats, 200);
    }
    for (std::uint16_t i = 0; i < list->count; ++i) {
        if (list->autoRepeatAt != 0xFFFF && i == list->autoRepeatAt) {
            for (int r = 0; r < repeats; ++r)
                for (std::uint16_t j = 0; j < list->autoRepeatCount; ++j)
                    out.push_back(list->tracks[list->autoRepeatAt + j]);
            i = std::uint16_t(list->autoRepeatAt + list->autoRepeatCount - 1);
            continue;
        }
        out.push_back(list->tracks[i]);
    }
    return out;
}

struct Grid
{
    std::vector<GridTrack> colTracks, rowTracks;
    std::vector<Placement> items;
    int cols = 0, rows = 0;
};

/// The named lines of one axis: the [names] of the template, and the "-start" and "-end" lines of the areas.
struct LineNames
{
    const GridTrackList* list;
    int extra;  ///< the tracks that an auto repeat added: names after it move by this
    const std::vector<Area>& areas;
    bool isRow;

    /// The 0-based index of the nth line called `name` (from the end when nth < 0), or -1.
    int find(std::string_view name, int nth) const
    {
        if (list) {
            const int count = list->nameCount;
            for (int k = 0; k < count; ++k) {
                const GridLineName& n = list->names[nth > 0 ? k : count - 1 - k];
                if (name == n.name && --(nth > 0 ? nth : (nth = -nth)) == 0)
                    return n.line + (list->autoRepeatAt != 0xFFFF && n.line >= list->autoRepeatAt + list->autoRepeatCount ? extra : 0);
            }
        }
        if (nth != 1)
            return -1;
        for (const Area& a : areas) {
            if (name.size() == a.name.size() + 6 && name.compare(0, a.name.size(), a.name) == 0 && name.substr(a.name.size()) == "-start")
                return isRow ? a.rowStart : a.colStart;
            if (name.size() == a.name.size() + 4 && name.compare(0, a.name.size(), a.name) == 0 && name.substr(a.name.size()) == "-end")
                return isRow ? a.rowEnd : a.colEnd;
        }
        return -1;
    }

    /// `line` with its name resolved: "name" is the "name-start" (or "-end") line if there is one, else the first line
    /// called "name"; "name n" is the nth line called "name". A name that no line has is auto.
    GridLine resolve(GridLine line, const char* name, bool start) const
    {
        if (!name || line.span > 0)
            return line;
        int at = -1;
        if (line.line == 0) {
            at = find(std::string(name) + (start ? "-start" : "-end"), 1);
            if (at < 0)
                at = find(name, 1);
        } else {
            at = find(name, line.line);
        }
        return at < 0 ? GridLine() : GridLine{std::int16_t(at + 1), 0};
    }
};

// Resolve a start/end pair on one axis. Lines are 1-based in CSS; the result is 0-based with a span.
bool resolveLines(const GridLine& start, const GridLine& end, int explicitCount, int& outStart, int& outSpan)
{
    auto lineIndex = [&](int line) { return line > 0 ? line - 1 : explicitCount + 1 + line; };
    int span = 1;
    if (start.line != 0) {
        outStart = std::max(0, lineIndex(start.line));
        if (end.line != 0)
            span = std::max(1, lineIndex(end.line) - outStart);
        else if (end.span > 0)
            span = end.span;
        outSpan = span;
        if (end.line != 0 && lineIndex(end.line) < outStart) {
            outStart = std::max(0, lineIndex(end.line));
            outSpan = std::max(1, lineIndex(start.line) - outStart);
        }
        return true;
    }
    if (end.line != 0) {
        const int e = lineIndex(end.line);
        span = start.span > 0 ? start.span : 1;
        outStart = std::max(0, e - span);
        outSpan = std::max(1, e - outStart);
        return true;
    }
    outSpan = start.span > 0 ? start.span : (end.span > 0 ? end.span : 1);
    return false;  // auto
}

void place(LayoutContext& ctx, LayoutBox* b, float width, Grid& g, bool queuePositioned)
{
    const ComputedStyle& s = *b->style;
    const float colGap = s.columnGap.isSpecified() ? s.columnGap.resolve(width, 0) : 0;
    g.colTracks = explicitTracks(s.gridColumns, width, colGap);
    g.rowTracks = explicitTracks(s.gridRows, -1, 0);
    int areaRows, areaCols;
    std::vector<Area> areas = parseAreas(s.gridAreas, areaRows, areaCols);
    const int explicitCols = std::max<int>(int(g.colTracks.size()), areaCols);
    const int explicitRows = std::max<int>(int(g.rowTracks.size()), areaRows);
    g.cols = std::max(1, explicitCols);
    g.rows = explicitRows;

    std::vector<LayoutBox*> boxes;
    for (LayoutBox* c = b->first; c; c = c->next) {
        if (c->isOutOfFlow()) {
            if (queuePositioned) {
                c->staticX = b->contentX();
                c->staticY = b->contentY();
                addPositioned(ctx, c);
            }
            continue;
        }
        boxes.push_back(c);
    }
    std::stable_sort(boxes.begin(), boxes.end(), [](const LayoutBox* a, const LayoutBox* c) {
        return (a->style ? a->style->order : 0) < (c->style ? c->style->order : 0);
    });
    // Explicit placements first; then the auto ones in order.
    std::vector<std::vector<bool>> used;
    auto occupy = [&](int r, int c, int rs, int cs) {
        if (int(used.size()) < r + rs)
            used.resize(std::size_t(r + rs), std::vector<bool>(std::size_t(g.cols), false));
        for (auto& rowv : used)
            if (int(rowv.size()) < g.cols)
                rowv.resize(std::size_t(g.cols), false);
        for (int y = r; y < r + rs; ++y)
            for (int x = c; x < c + cs && x < g.cols; ++x)
                used[std::size_t(y)][std::size_t(x)] = true;
    };
    auto isFree = [&](int r, int c, int rs, int cs) {
        if (c + cs > g.cols)
            return false;
        for (int y = r; y < r + rs; ++y) {
            if (y >= int(used.size()))
                return true;
            for (int x = c; x < c + cs; ++x)
                if (used[std::size_t(y)][std::size_t(x)])
                    return false;
        }
        return true;
    };
    std::vector<Placement> placements(boxes.size());
    std::vector<bool> placed(boxes.size(), false), rowFixed(boxes.size(), false), colFixed(boxes.size(), false);
    const LineNames rowNames{s.gridRows, int(g.rowTracks.size()) - (s.gridRows ? s.gridRows->count : 0), areas, true};
    const LineNames colNames{s.gridColumns, int(g.colTracks.size()) - (s.gridColumns ? s.gridColumns->count : 0), areas, false};
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        LayoutBox* c = boxes[i];
        const ComputedStyle& cs = *c->style;
        int r = 0, rs = 1, col = 0, colSpan = 1;
        const bool rowSet = !c->anonymous && resolveLines(rowNames.resolve(cs.gridRowStart, cs.gridRowStartName, true),
                                                          rowNames.resolve(cs.gridRowEnd, cs.gridRowEndName, false),
                                                          explicitRows, r, rs);
        const bool colSet = !c->anonymous && resolveLines(colNames.resolve(cs.gridColumnStart, cs.gridColumnStartName, true),
                                                          colNames.resolve(cs.gridColumnEnd, cs.gridColumnEndName, false),
                                                          explicitCols, col, colSpan);
        rowFixed[i] = rowSet;
        colFixed[i] = colSet;
        if (c->anonymous) {
            rs = colSpan = 1;
        }
        g.cols = std::max(g.cols, colSet ? col + colSpan : colSpan);
        placements[i] = Placement{c, r, col, rs, colSpan};
        if (rowSet && colSet) {
            occupy(r, col, rs, colSpan);
            placed[i] = true;
        }
    }
    // Items with a set row and an auto column, then the rest.
    int cursorRow = 0, cursorCol = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            if (placed[i])
                continue;
            Placement& p = placements[i];
            const ComputedStyle& cs = *p.box->style;
            const bool rowSet = rowFixed[i];
            if (pass == 0 && !rowSet)
                continue;
            if (rowSet) {
                int c = 0;
                while (!isFree(p.row, c, p.rowSpan, p.colSpan) && c < g.cols)
                    ++c;
                if (c + p.colSpan > g.cols)
                    g.cols = c + p.colSpan;
                p.col = c;
            } else if (s.gridAutoFlowColumn) {
                // Column flow: down the column, then the next column.
                const int rowsNow = std::max(1, std::max(g.rows, int(used.size())));
                int r = cursorRow, c = cursorCol;
                for (int guard = 0; guard < 100000; ++guard) {
                    if (r + p.rowSpan > rowsNow) {
                        r = 0;
                        ++c;
                    }
                    if (c + p.colSpan > g.cols)
                        g.cols = c + p.colSpan;
                    if (isFree(r, c, p.rowSpan, p.colSpan))
                        break;
                    ++r;
                }
                p.row = r;
                p.col = c;
                cursorRow = r + p.rowSpan;
                cursorCol = c;
            } else {
                int r = cursorRow, c = cursorCol;
                const bool fixedCol = colFixed[i];
                if (fixedCol) {
                    c = p.col;
                    if (c < cursorCol)
                        ++r;
                    while (!isFree(r, c, p.rowSpan, p.colSpan))
                        ++r;
                } else {
                    for (int guard = 0; guard < 100000; ++guard) {
                        if (c + p.colSpan > g.cols) {
                            c = 0;
                            ++r;
                        }
                        if (isFree(r, c, p.rowSpan, p.colSpan))
                            break;
                        ++c;
                    }
                }
                p.row = r;
                p.col = c;
                cursorRow = r;
                cursorCol = c + p.colSpan;
            }
            occupy(p.row, p.col, p.rowSpan, p.colSpan);
            placed[i] = true;
        }
    }
    for (const Placement& p : placements) {
        g.rows = std::max(g.rows, p.row + p.rowSpan);
        g.cols = std::max(g.cols, p.col + p.colSpan);
    }
    g.items = std::move(placements);
    // Implicit tracks.
    auto implicit = [](const GridTrackList* list) {
        if (list && list->count > 0)
            return list->tracks[0];
        return GridTrack();
    };
    while (int(g.colTracks.size()) < g.cols)
        g.colTracks.push_back(implicit(s.gridAutoColumns));
    while (int(g.rowTracks.size()) < g.rows)
        g.rowTracks.push_back(implicit(s.gridAutoRows));
}

/// Track sizes for one axis. `content(item, min)`: the item's size on this axis. `minContent`: the size of the grid
/// under a min-content constraint, where fr tracks get no free space (CSS Grid 12.7).
template <class Content>
std::vector<float> sizeTracks(const std::vector<GridTrack>& tracks, const std::vector<Placement>& items, bool isRow,
                              float available, float gap, bool stretchAuto, Content content, bool minContent = false)
{
    const std::size_t n = tracks.size();
    std::vector<float> size(n, 0), growLimit(n, 0);
    float frTotal = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const GridTrack& t = tracks[i];
        const float fixed = trackFixed(t, available);
        if (fixed >= 0 && t.hasMin) {
            // minmax(min, fixed): from the minimum (a fixed one, or the content's below) up to the maximum.
            size[i] = std::max(0.f, trackFixed(GridTrack{t.minKind, t.minValue}, available));
            growLimit[i] = std::max(size[i], fixed);
        } else if (fixed >= 0) {
            size[i] = growLimit[i] = fixed;
        } else if (t.kind == GridTrack::Fr) {
            frTotal += t.value;
            if (t.hasMin) {
                const float m = trackFixed(GridTrack{t.minKind, t.minValue}, available);
                size[i] = std::max(0.f, m);
            }
        }
    }
    // Content-sized tracks from the items that span only them.
    for (const Placement& p : items) {
        const int start = isRow ? p.row : p.col;
        const int span = isRow ? p.rowSpan : p.colSpan;
        if (span != 1)
            continue;
        const GridTrack& t = tracks[std::size_t(start)];
        if (trackFixed(t, available) >= 0) {
            if (t.hasMin && trackFixed(GridTrack{t.minKind, t.minValue}, available) < 0) {
                size[std::size_t(start)] = std::max(size[std::size_t(start)], content(p, t.minKind != GridTrack::MaxContent));
                growLimit[std::size_t(start)] = std::max(growLimit[std::size_t(start)], size[std::size_t(start)]);
            }
            continue;
        }
        if (t.kind == GridTrack::MinContent) {
            // A min-content track has the min-content size of its items (a min-width that is larger counts); it does not grow.
            const float own = content(p, true);  // (first: it resolves the margins)
            const float margins = isRow ? 0 : p.box->margin[1] + p.box->margin[3];
            const float c = std::max(own, isRow ? 0 : p.box->minContent + margins);
            size[std::size_t(start)] = std::max(size[std::size_t(start)], c);
            growLimit[std::size_t(start)] = std::max(growLimit[std::size_t(start)], size[std::size_t(start)]);
            continue;
        }
        // An auto track starts at the min-content size, and grows to the max-content size into free space.
        const bool minOnly = t.kind != GridTrack::MaxContent;
        if (t.kind == GridTrack::Fr) {
            // fr tracks have a minimum of their items' min-content (minmax(auto, 1fr)).
            if (!t.hasMin || t.minKind == GridTrack::Auto)
                size[std::size_t(start)] = std::max(size[std::size_t(start)], content(p, true));
            continue;
        }
        size[std::size_t(start)] = std::max(size[std::size_t(start)], content(p, minOnly));
        growLimit[std::size_t(start)] = std::max(growLimit[std::size_t(start)], content(p, false));
    }
    // Items that span several tracks: their size goes to the content-sized tracks they cover, the min-content size to
    // the sizes and the max-content size to the limits they grow to (CSS Grid 12.5). With a known width, one that
    // crosses an fr track asks for nothing: its automatic minimum size is zero (CSS Grid 6.6), and the fr tracks take
    // the free space.
    for (const Placement& p : items) {
        const int start = isRow ? p.row : p.col;
        const int span = isRow ? p.rowSpan : p.colSpan;
        if (span <= 1)
            continue;
        float have = gap * float(span - 1), haveLimit = have;
        std::vector<std::size_t> flexible;
        bool crossesFr = false, maxContentTrack = false;
        for (int k = start; k < start + span && k < int(n); ++k) {
            have += size[std::size_t(k)];
            haveLimit += std::max(size[std::size_t(k)], growLimit[std::size_t(k)]);
            crossesFr = crossesFr || tracks[std::size_t(k)].kind == GridTrack::Fr;
            maxContentTrack = maxContentTrack || tracks[std::size_t(k)].kind == GridTrack::MaxContent;
            if (trackFixed(tracks[std::size_t(k)], available) < 0 && tracks[std::size_t(k)].kind != GridTrack::Fr)
                flexible.push_back(std::size_t(k));
        }
        if (flexible.empty() || (crossesFr && available >= 0))
            continue;
        const float need = content(p, !maxContentTrack) - have;
        const float needLimit = content(p, false) - haveLimit;
        for (std::size_t k : flexible) {
            if (need > 0)
                size[k] += need / float(flexible.size());
            growLimit[k] = std::max(growLimit[k], size[k]);
            if (needLimit > 0)
                growLimit[k] += needLimit / float(flexible.size());
        }
    }
    float used = gap * float(n > 0 ? n - 1 : 0);
    for (float v : size)
        used += v;
    if (available >= 0) {
        float free = available - used;
        // Auto tracks, and minmax() tracks with a fixed maximum, grow first, equally, up to their limit.
        auto grows = [&](std::size_t i) {
            const bool limited = (tracks[i].hasMin && trackFixed(tracks[i], available) >= 0) ||
                                 tracks[i].kind == GridTrack::Auto || tracks[i].kind == GridTrack::MaxContent;
            return limited && size[i] < growLimit[i];
        };
        for (int round = 0; round < 8 && free > 0.01f; ++round) {
            std::size_t growing = 0;
            for (std::size_t i = 0; i < n; ++i)
                growing += grows(i);
            if (!growing)
                break;
            const float share = free / float(growing);
            for (std::size_t i = 0; i < n; ++i) {
                if (!grows(i))
                    continue;
                const float add = std::min(share, growLimit[i] - size[i]);
                size[i] += add;
                free -= add;
            }
        }
        if (frTotal > 0 && free > 0) {
            // fr: the leftover space by flex factor (tracks below their minimum keep it).
            float frSpace = free;
            for (std::size_t i = 0; i < n; ++i)
                if (tracks[i].kind == GridTrack::Fr)
                    frSpace += size[i];
            float unit = frSpace / std::max(frTotal, 1.f);
            for (int round = 0; round < 4; ++round) {
                float fixedMin = 0, flexFactor = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    if (tracks[i].kind != GridTrack::Fr)
                        continue;
                    if (tracks[i].value * unit < size[i])
                        fixedMin += size[i];
                    else
                        flexFactor += tracks[i].value;
                }
                const float next = flexFactor > 0 ? (frSpace - fixedMin) / std::max(flexFactor, 1.f) : unit;
                if (std::abs(next - unit) < 0.01f)
                    break;
                unit = next;
            }
            for (std::size_t i = 0; i < n; ++i)
                if (tracks[i].kind == GridTrack::Fr)
                    size[i] = std::max(size[i], tracks[i].value * unit);
        } else if (free > 0) {
            // Auto tracks share the rest.
            std::vector<std::size_t> autos;
            for (std::size_t i = 0; i < n; ++i)
                if (tracks[i].kind == GridTrack::Auto || tracks[i].kind == GridTrack::MaxContent)
                    autos.push_back(i);
            if (stretchAuto && free > 0 && !autos.empty())
                for (std::size_t i : autos)
                    size[i] += free / float(autos.size());
        }
    } else {
        for (std::size_t i = 0; i < n; ++i)
            if (tracks[i].kind == GridTrack::Auto || tracks[i].kind == GridTrack::MaxContent)
                size[i] = std::max(size[i], growLimit[i]);
        if (frTotal > 0 && !minContent) {
            // No space to fill: one fr is the most that a track or an item across fr tracks asks for, by the
            // max-content size of the item (CSS Grid 12.7.1).
            float unit = 0;
            for (std::size_t i = 0; i < n; ++i)
                if (tracks[i].kind == GridTrack::Fr)
                    unit = std::max(unit, tracks[i].value > 1 ? size[i] / tracks[i].value : size[i]);
            for (const Placement& p : items) {
                const int start = isRow ? p.row : p.col;
                const int span = isRow ? p.rowSpan : p.colSpan;
                float other = gap * float(span - 1), flex = 0;
                for (int k = start; k < start + span && k < int(n); ++k) {
                    if (tracks[std::size_t(k)].kind == GridTrack::Fr)
                        flex += tracks[std::size_t(k)].value;
                    else
                        other += size[std::size_t(k)];
                }
                if (flex > 0)
                    unit = std::max(unit, (content(p, false) - other) / std::max(flex, 1.f));
            }
            for (std::size_t i = 0; i < n; ++i)
                if (tracks[i].kind == GridTrack::Fr)
                    size[i] = std::max(size[i], tracks[i].value * unit);
        }
    }
    return size;
}

Align itemAlign(Align self, Align container)
{
    Align a = self == Align::Auto ? container : self;
    return a == Align::Normal ? Align::Stretch : a;
}

}  // namespace

void layoutGrid(LayoutContext& ctx, LayoutBox* b, const Space& inner, float& contentHeight)
{
    const ComputedStyle& s = *b->style;
    Grid g;
    place(ctx, b, inner.width, g, true);
    const float colGap = s.columnGap.isSpecified() ? std::max(0.f, s.columnGap.resolve(inner.width, 0)) : 0;
    const float rowGap = s.rowGap.isSpecified() ? std::max(0.f, s.rowGap.resolve(std::max(0.f, inner.height), 0)) : 0;

    std::vector<float> cols = sizeTracks(g.colTracks, g.items, false, inner.width, colGap,
                                         s.justifyContent == Align::Normal || s.justifyContent == Align::Stretch,
                                         [&](const Placement& p, bool min) {
                                             intrinsicWidths(ctx, p.box);
                                             resolveBoxModel(ctx, p.box, inner.width);
                                             // (An SVG with a viewBox and no size asks for the width of the grid, as in Safari.)
                                             if (p.box->kind == BoxKind::Replaced && p.box->ratioOnly && !p.box->anonymous &&
                                                 !p.box->style->width.isSpecified() && !p.box->style->height.isSpecified() && inner.width >= 0)
                                                 return inner.width;
                                             return (min ? minimumWidth(p.box) : p.box->maxContent) + p.box->margin[1] +
                                                    p.box->margin[3];
                                         });
    std::vector<float> colPos(cols.size() + 1, 0);
    for (std::size_t i = 0; i < cols.size(); ++i)
        colPos[i + 1] = colPos[i] + cols[i] + (i + 1 < cols.size() ? colGap : 0);

    // Lay out the items in their columns to know their heights.
    auto spanWidth = [&](const Placement& p) {
        const int e = std::min<int>(p.col + p.colSpan, int(cols.size()));
        return colPos[std::size_t(e)] - colPos[std::size_t(p.col)] - (e < int(cols.size()) ? colGap : 0);
    };
    for (const Placement& p : g.items) {
        LayoutBox* c = p.box;
        const float w = spanWidth(p);
        Space cs;
        cs.width = w;
        cs.height = -1;
        if (c->kind == BoxKind::Replaced && c->ratioOnly && !c->anonymous && c->style->height.hasPercent()) {
            // A percentage height of a replaced item with no size of its own (an SVG with a viewBox): the height of its
            // rows when the items do not give it (rows of a fixed size, or the one row of a grid that has a height).
            float sum = 0;
            bool fixed = true;
            const int end = std::min<int>(p.row + p.rowSpan, int(g.rowTracks.size()));
            for (int r = p.row; r < end; ++r) {
                const GridTrack& t = g.rowTracks[std::size_t(r)];
                fixed = fixed && t.kind == GridTrack::Fixed && !t.hasMin;
                sum += t.value + (r > p.row ? rowGap : 0);
            }
            if (fixed && end > p.row)
                cs.height = sum;
            else if (inner.height >= 0 && g.rowTracks.size() == 1 &&
                     (s.alignContent == Align::Normal || s.alignContent == Align::Stretch))
                cs.height = inner.height;
        }
        FloatContext floats;
        cs.floats = &floats;
        resolveBoxModel(ctx, c, w);
        const Align ja = itemAlign(c->anonymous ? Align::Auto : c->style->justifySelf, s.justifyItems);
        if (ja == Align::Stretch && (c->anonymous || !c->style->width.isSpecified()) && c->kind != BoxKind::Replaced)
            cs.forcedWidth = std::max(0.f, w - c->margin[1] - c->margin[3]);
        else
            cs.shrinkToFit = true;
        layoutItem(ctx, c, cs);
    }
    // The items on a baseline (align-self: baseline, last baseline): those of a row share one. Each gets room over it
    // (under it, for the last baseline) that puts its baseline on that of the item that needs the most.
    auto baselineOf = [&](const Placement& p, int& row, float& reach) {
        const LayoutBox* c = p.box;
        const Align aa = itemAlign(c->anonymous ? Align::Auto : c->style->alignSelf, s.alignItems);
        if (aa != Align::Baseline && aa != Align::LastBaseline)
            return false;
        // (From the margin edge to the baseline; an item without one has it at its bottom edge.)
        const bool last = aa == Align::LastBaseline;
        row = (last ? p.row + p.rowSpan - 1 : p.row) * 2 + (last ? 1 : 0);
        reach = last ? c->margin[2] + (c->lastBaseline >= 0 ? c->h - c->lastBaseline : 0) : c->margin[0] + (c->baseline >= 0 ? c->baseline : c->h);
        return true;
    };
    std::vector<float> most;  // for each row: the first baseline, then the last one
    std::vector<float> shim(g.items.size(), 0);
    for (const Placement& p : g.items) {
        int row;
        float reach;
        if (baselineOf(p, row, reach)) {
            if (most.size() <= std::size_t(row))
                most.resize(std::size_t(row) + 1, 0);
            most[std::size_t(row)] = std::max(most[std::size_t(row)], reach);
        }
    }
    for (std::size_t i = 0; i < g.items.size(); ++i) {
        int row;
        float reach;
        if (baselineOf(g.items[i], row, reach))
            shim[i] = most[std::size_t(row)] - reach;
    }
    std::vector<float> rows = sizeTracks(g.rowTracks, g.items, true, inner.height, rowGap,
                                         s.alignContent == Align::Normal || s.alignContent == Align::Stretch,
                                         [&](const Placement& p, bool) {
                                             return p.box->h + p.box->margin[0] + p.box->margin[2] + shim[std::size_t(&p - g.items.data())];
                                         });
    std::vector<float> rowPos(rows.size() + 1, 0);
    for (std::size_t i = 0; i < rows.size(); ++i)
        rowPos[i + 1] = rowPos[i] + rows[i] + (i + 1 < rows.size() ? rowGap : 0);
    const float gridWidth = colPos.back();
    const float gridHeight = rowPos.back();
    // (For getComputedStyle: grid-template-columns and grid-template-rows give the used sizes.)
    if (!cols.empty() || !rows.empty()) {
        float* tracks = ctx.arena.allocateArray<float>(cols.size() + rows.size());
        std::copy(cols.begin(), cols.end(), tracks);
        std::copy(rows.begin(), rows.end(), tracks + cols.size());
        b->gridTracks = tracks;
        b->gridColumnCount = std::uint16_t(cols.size());
        b->gridRowCount = std::uint16_t(rows.size());
    }

    // justify-content and align-content move the whole grid.
    float offsetX = 0, offsetY = 0;
    const float freeX = inner.width - gridWidth;
    if (freeX > 0) {
        if (s.justifyContent == Align::Center)
            offsetX = freeX / 2;
        else if (s.justifyContent == Align::End || s.justifyContent == Align::Right)
            offsetX = freeX;
    }
    if (inner.height >= 0 && inner.height > gridHeight) {
        const float freeY = inner.height - gridHeight;
        if (s.alignContent == Align::Center)
            offsetY = freeY / 2;
        else if (s.alignContent == Align::End)
            offsetY = freeY;
    }

    b->baseline = -1;
    bool sharedBaseline = false;
    const LayoutBox* firstItem = nullptr;  // the first item of the first row
    for (const Placement& p : g.items) {
        LayoutBox* c = p.box;
        const float x0 = colPos[std::size_t(p.col)];
        const float w = spanWidth(p);
        const int re = std::min<int>(p.row + p.rowSpan, int(rows.size()));
        const float y0 = rowPos[std::size_t(p.row)];
        const float h = rowPos[std::size_t(re)] - y0 - (re < int(rows.size()) ? rowGap : 0);
        const Align ja = itemAlign(c->anonymous ? Align::Auto : c->style->justifySelf, s.justifyItems);
        const Align aa = itemAlign(c->anonymous ? Align::Auto : c->style->alignSelf, s.alignItems);
        if (aa == Align::Stretch && (c->anonymous || !c->style->height.isSpecified()) && c->kind != BoxKind::Replaced) {
            const float target = std::max(0.f, h - c->margin[0] - c->margin[2]);
            if (std::abs(target - c->h) > 0.01f) {
                Space cs;
                cs.width = w;
                cs.height = target;
                FloatContext floats;
                cs.floats = &floats;
                cs.forcedWidth = c->w;
                cs.forcedHeight = target;
                layoutItem(ctx, c, cs);
            }
        }
        else if (!c->anonymous && c->style->height.hasPercent() && c->kind != BoxKind::Replaced) {
            // A percentage height is a part of the height of the grid area, which is known now.
            Space cs;
            cs.width = w;
            cs.height = h;
            FloatContext floats;
            cs.floats = &floats;
            cs.forcedWidth = c->w;
            layoutItem(ctx, c, cs);
        }
        float x = x0 + c->margin[3], y = y0 + c->margin[0];
        const float fx = w - c->w - c->margin[1] - c->margin[3];
        const float fy = h - c->h - c->margin[0] - c->margin[2];
        if (ja == Align::Center)
            x += fx / 2;
        else if (ja == Align::End || ja == Align::Right)
            x += fx;
        if (aa == Align::Center)
            y += fy / 2;
        else if (aa == Align::End)
            y += fy;
        else if (aa == Align::Baseline)
            y += shim[std::size_t(&p - g.items.data())];
        else if (aa == Align::LastBaseline)
            y += fy - shim[std::size_t(&p - g.items.data())];
        c->x = b->contentX() + offsetX + x;
        c->y = b->contentY() + offsetY + y;
        // The baseline of the grid: that of the items of the first row that are on a baseline, else that of its first
        // item with one.
        const bool onBaseline = aa == Align::Baseline || (aa == Align::LastBaseline && p.rowSpan == 1);
        if (p.row == 0 && onBaseline && !sharedBaseline && (aa == Align::Baseline ? c->baseline : c->lastBaseline) >= 0) {
            sharedBaseline = true;
            b->baseline = c->y + (aa == Align::Baseline ? c->baseline : c->lastBaseline);
        }
        if (b->baseline < 0 && p.row == 0 && c->baseline >= 0)
            b->baseline = c->y + c->baseline;
        if (!firstItem && p.row == 0)
            firstItem = c;
    }
    // (No item of the first row has a baseline: the bottom of the first one is the baseline, as in a flex box.)
    if (b->baseline < 0 && firstItem)
        b->baseline = firstItem->y + firstItem->h;
    b->lastBaseline = b->baseline;
    contentHeight = gridHeight;
}

void gridIntrinsicWidths(LayoutContext& ctx, LayoutBox* b, float& minContent, float& maxContent)
{
    const ComputedStyle& s = *b->style;
    Grid g;
    place(ctx, b, -1, g, false);
    const float gap = s.columnGap.isFixed() ? s.columnGap.px : 0;
    std::vector<float> mins = sizeTracks(g.colTracks, g.items, false, -1, gap, false, [&](const Placement& p, bool) {
        intrinsicWidths(ctx, p.box);
        resolveBoxModel(ctx, p.box, 0);
        return minimumWidth(p.box);
    }, true);
    std::vector<float> maxs = sizeTracks(g.colTracks, g.items, false, -1, gap, false, [&](const Placement& p, bool) {
        intrinsicWidths(ctx, p.box);
        return p.box->maxContent;
    });
    minContent = maxContent = gap * float(mins.empty() ? 0 : mins.size() - 1);
    for (float v : mins)
        minContent += v;
    for (float v : maxs)
        maxContent += v;
}

}  // namespace webkit
