// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "paint/painter.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "base/string.hpp"
#include "dom/document.hpp"
#include "dom/rare.hpp"
#include "page/image_resource.hpp"
#include "svg/svg.hpp"

namespace webkit {

namespace {

RGBA rgba(Color c) { return RGBA{c.r, c.g, c.b, c.a}; }

LineStyle lineStyleOf(BorderStyle s)
{
    switch (s) {
    case BorderStyle::Dotted: return LineStyle::Dotted;
    case BorderStyle::Dashed: return LineStyle::Dashed;
    case BorderStyle::Double: return LineStyle::Double;
    default: return LineStyle::Solid;
    }
}

// Inset and outset borders are two colors: darker on one side, lighter on the other.
Color shade(Color c, float factor)
{
    auto f = [&](std::uint8_t v) { return std::uint8_t(std::clamp(float(v) * factor, 0.f, 255.f)); };
    if (c.r == 0 && c.g == 0 && c.b == 0 && factor > 1)
        return Color::rgb(118, 118, 118, c.a);
    return Color::rgb(f(c.r), f(c.g), f(c.b), c.a);
}

bool isChecked(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->checkedDirty)
        return r->checked;
    return e.hasAttribute(names::checked);
}

struct Deferred
{
    LayoutBox* box;
    float ox, oy;  ///< the origin of the box's parent frame
    int z;
    std::size_t order;
    std::uint32_t clipBegin = 0, clipCount = 0;  ///< the overflow clips around it, in Painter::clipPool_
};

#if WEBKIT_WITH_TRANSFORMS_3D
/// What a box of a space (transform-style: preserve-3d) draws, as a group of items with its matrix.
struct SpacePlane
{
    std::size_t begin, end;  ///< its items
    Matrix4 m;
    float x, y, w, h;        ///< the box
};

struct Space
{
    const LayoutBox* box;
    Matrix4 m;
    std::vector<SpacePlane>* planes;
};

/// Puts the planes in the order of the paint, the farthest first: each plane divides the others into those behind it
/// and those before it, by their middles. (Planes that go through each other are not cut.)
void orderPlanes(std::vector<std::size_t>& list, const std::vector<SpacePlane>& planes, std::vector<std::size_t>& out, int depth = 0)
{
    if (list.size() < 2) {
        out.insert(out.end(), list.begin(), list.end());
        return;
    }
    struct Point
    {
        double x, y, z;
    };
    const auto point = [&](std::size_t i, float dx, float dy) {
        const SpacePlane& p = planes[i];
        float x, y, z;
        p.m.map(p.x + p.w * dx, p.y + p.h * dy, x, y, &z);
        return Point{x, y, z};
    };
    if (depth > 40) {
        std::stable_sort(list.begin(), list.end(), [&](std::size_t a, std::size_t b) { return point(a, 0.5f, 0.5f).z < point(b, 0.5f, 0.5f).z; });
        out.insert(out.end(), list.begin(), list.end());
        return;
    }
    const std::size_t pivot = list[list.size() / 2];
    const SpacePlane& plane = planes[pivot];
    // (A box without an area has a plane too: its directions are 1 px long.)
    const float dx = plane.w > 0 ? 1 : 0, dy = plane.h > 0 ? 1 : 0;
    const Point o = point(pivot, 0, 0), a = point(pivot, dx, 0), b = point(pivot, 0, dy);
    const Point u{a.x - o.x, a.y - o.y, a.z - o.z}, v{b.x - o.x, b.y - o.y, b.z - o.z};
    Point n{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const double length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    if (length < 1e-9)
        n = Point{0, 0, 1};
    else
        n = Point{n.x / length, n.y / length, n.z / length};
    if (n.z < 0)
        n = Point{-n.x, -n.y, -n.z};
    std::vector<std::size_t> behind, same, before;
    for (const std::size_t i : list) {
        const Point c = point(i, 0.5f, 0.5f);
        const double d = (c.x - o.x) * n.x + (c.y - o.y) * n.y + (c.z - o.z) * n.z;
        (i == pivot || std::abs(d) < 0.01 ? same : d < 0 ? behind : before).push_back(i);
    }
    orderPlanes(behind, planes, out, depth + 1);
    out.insert(out.end(), same.begin(), same.end());
    orderPlanes(before, planes, out, depth + 1);
}

/// The matrix of a Transform item. False: the box is all behind the eye.
bool setMatrix(DisplayItem& item, const Matrix4& m, float x, float y, float w, float h)
{
    float px, py;
    bool seen = false;
    for (const float cx : {x, x + w})
        for (const float cy : {y, y + h})
            seen = m.map(cx, cy, px, py) || seen;
    if (!seen)
        return false;
    const float* v = m.m;
    float k = v[15];
#if defined(__APPLE__)
    // (Core Graphics has no perspective: the size that it gives to the middle of the box.)
    k = std::max(1e-4f, v[3] * (x + w / 2) + v[7] * (y + h / 2) + v[15]);
#else
    if (std::abs(v[3]) > 1e-7f || std::abs(v[7]) > 1e-7f) {
        item.p[0] = v[3], item.p[1] = v[7], item.p[2] = v[15];
        k = 1;
    }
#endif
    item.m[0] = v[0] / k, item.m[1] = v[1] / k, item.m[2] = v[4] / k, item.m[3] = v[5] / k, item.m[4] = v[12] / k, item.m[5] = v[13] / k;
    return true;
}
#endif

/// The scroll bars of a box, to paint when the context around it has painted its positioned descendants.
struct Bar
{
    ScrollThumbs thumbs;
    float x, y;  ///< the box
    bool dark;
    const ElementRare* parts;  ///< the styles of the bars of a page (::-webkit-scrollbar); null: the system's look
    std::uint32_t clipBegin = 0, clipCount = 0;  ///< the overflow clips around the bars, in Painter::clipPool_
};

class Painter
{
public:
    Painter(platform::Platform& platform, const PaintOptions& options, DisplayList& out)
        : platform_(platform), options_(options), out_(out)
    {
    }

    void paintRoot(LayoutBox* root)
    {
        // The canvas: the root's background, or the body's when the root has none.
        const ComputedStyle* canvas = root->style;
        const LayoutBox* bodyBox = nullptr;
        if (canvas->backgroundColor.transparent() && canvas->backgroundImage.none()) {
            for (LayoutBox* c = root->first; c; c = c->next) {
                if (c->element && c->element->hasTag(names::body)) {
                    bodyBox = c;
                    canvas = c->style;
                    break;
                }
            }
        }
        // (Without a background: the Canvas color of the root's color scheme.)
        const std::uint8_t base = root->style->dark ? 30 : 255;
        out_.background = !canvas->backgroundColor.transparent() ? rgba(canvas->backgroundColor)
                          : options_.transparentCanvas                  ? RGBA{0, 0, 0, 0}
                                                                        : RGBA{base, base, base, 255};
        if (canvas->backgroundColor.a > 0 && canvas->backgroundColor.a < 255) {
            // A translucent canvas color over the Canvas color.
            const float a = canvas->backgroundColor.a / 255.f;
            auto mix = [&](std::uint8_t v) { return std::uint8_t(std::lround(v * a + base * (1 - a))); };
            out_.background = RGBA{mix(canvas->backgroundColor.r), mix(canvas->backgroundColor.g), mix(canvas->backgroundColor.b), 255};
        }
        canvasStyle_ = canvas;
        canvasOwner_ = bodyBox ? bodyBox : root;
        backgroundImages(backgroundLayer(*canvas), canvas->backgroundMore, -options_.scrollX, -options_.scrollY,
                         std::max(options_.viewportWidth, root->x + root->w + root->margin[1]),
                         std::max(options_.viewportHeight, root->y + root->h + root->margin[2]), nullptr);
        paintContext(root, -options_.scrollX, -options_.scrollY);
#if WEBKIT_WITH_SELECTION
        if (const Rect* r = options_.caret)
            selectionRect(r->x - options_.scrollX, r->y - options_.scrollY, 1, r->h, root->style->dark ? RGBA{255, 255, 255, 255} : RGBA{0, 0, 0, 255});
#endif
        if (options_.viewportThumbs)
            scrollbars(*options_.viewportThumbs, 0, 0, root->style->dark, options_.viewportBarParts);
    }

private:
    // ---------------------------------------------------------------------------------- stacking ---

    static bool createsContext(const LayoutBox* b)
    {
        const ComputedStyle& s = *b->style;
        return b->isOutOfFlow() || s.position == Position::Relative || s.position == Position::Sticky ||
#if WEBKIT_WITH_TRANSFORMS_3D
               s.backfaceHidden ||
#endif
               s.opacity < 1 || s.transformed() || s.hasFilterOrClip || s.masked || (!s.zIndexAuto && flexOrGridItem(b));
    }

    // (A flex or grid item with a z-index makes a stacking context also when it is static.)
    static bool flexOrGridItem(const LayoutBox* b)
    {
        return b->parent && (b->parent->kind == BoxKind::Flex || b->parent->kind == BoxKind::Grid);
    }

    // (A box of the top layer is above every z-index of the page.)
    static int zOf(const LayoutBox* b) { return b->topLayer ? INT_MAX : b->style->zIndexAuto ? 0 : b->style->zIndex; }

    // A positioned box with z-index auto makes no stacking context: its descendants with a z-index other than 0 go in
    // the order of the context that holds it (they are painted from there, not from the box).
    static bool flatContext(const LayoutBox* b)
    {
        const ComputedStyle& s = *b->style;
#if WEBKIT_WITH_TRANSFORMS_3D
        if (s.backfaceHidden)
            return false;
#endif
        return b->parent && s.zIndexAuto && (s.position == Position::Absolute || s.position == Position::Relative) &&
               !(s.opacity < 1 || s.transformed() || s.hasFilterOrClip || s.masked || s.clipEmpty);
    }

    // The scroll offset of a box's children.
    static void scrollOf(const LayoutBox* b, float& sx, float& sy)
    {
        sx = sy = 0;
        if ((b->scrolls() || b->style->overflowX == Overflow::Clip) && b->parent && b->element)
            if (const ElementRare* r = b->element->rareIfExists()) {
                sx = r->scrollLeft;
                sy = r->scrollTop;
            }
    }

    // Puts in deferred_ the descendants of the flat context b (at ox, oy) that have a z-index other than 0.
    void hoist(LayoutBox* b, float ox, float oy)
    {
        float sx, sy;
        scrollOf(b, sx, sy);
        const bool clip = (b->scrolls() || b->style->overflowX == Overflow::Clip) && b->parent;
        if (clip) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Clip;
            item.x = ox + b->x + b->border[3];
            item.y = oy + b->y + b->border[0];
            item.w = b->w - b->border[1] - b->border[3];
            item.h = b->h - b->border[0] - b->border[2];
            radii(b, item.radii);
            clips_.push_back(Clip{b, item});
        }
        const float bx = ox + b->x - sx, by = oy + b->y - sy;
        for (LayoutBox* c = b->first; c; c = c->next) {
            if (!c->style)
                continue;
            const float cx = bx, cy = by;
            if (!c->anonymous && c->kind != BoxKind::Text && createsContext(c)) {
                if (zOf(c) != 0)
                    defer(c, cx, cy);
                else if (flatContext(c))
                    hoist(c, cx, cy);
            } else {
                hoist(c, cx, cy);
            }
        }
        if (clip)
            clips_.pop_back();
    }

    // The containing block of b, or null for the viewport's.
    static const LayoutBox* containingBlock(const LayoutBox* b)
    {
        const Position position = b->anonymous ? Position::Static : b->style->position;
        if (position != Position::Absolute && position != Position::Fixed)
            return b->parent;
        for (const LayoutBox* a = b->parent; a; a = a->parent)
            if (!a->anonymous && (a->style->transformed() || (position == Position::Absolute && a->style->position != Position::Static)))
                return a;
        return nullptr;
    }

    // Puts c (in the frame at ox, oy) in deferred_, with the overflow clips of the context's flow that apply to it:
    // those of the boxes on its chain of containing blocks.
    void defer(LayoutBox* c, float ox, float oy)
    {
        Deferred d{c, ox, oy, zOf(c), order_++};
        d.clipBegin = std::uint32_t(clipPool_.size());
        for (std::size_t i = clipBase_; i < clips_.size(); ++i) {
            const LayoutBox* a = containingBlock(c);
            while (a && a != clips_[i].box)
                a = containingBlock(a);
            if (!a)
                continue;
            clipPool_.push_back(clips_[i].item);
            ++d.clipCount;
        }
        deferred_->push_back(d);
    }

    void paintDeferred(const Deferred& d)
    {
        for (std::uint32_t i = 0; i < d.clipCount; ++i)
            out_.items.push_back(clipPool_[d.clipBegin + i]);
        paintContext(d.box, d.ox, d.oy);
        for (std::uint32_t i = 0; i < d.clipCount; ++i) {
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
    }

    // A stacking context (or a positioned box): its flow, then its positioned descendants by z-index.
    void paintContext(LayoutBox* b, float ox, float oy)
    {
        const ComputedStyle& s = *b->style;
        if (s.clipEmpty && b->isOutOfFlow())
            return;
#if WEBKIT_WITH_TRANSFORMS_3D
        Space* const outer = space_;
        const bool box = b->kind != BoxKind::Inline;
        const bool inside = box && outer && holderOf(b) == outer->box, keeps = box && s.keeps3d();
        const std::size_t firstItem = out_.items.size();
        std::vector<SpacePlane> planes;
        Space space{b, Matrix4(), inside ? outer->planes : &planes};
        if (inside || (box && s.transformed()))
            space.m = placedMatrix(b, ox + b->x, oy + b->y);
        if (inside)
            space.m = outer->m * space.m;
        bool hidden = box && s.backfaceHidden && space.m.facesAway();
        if (hidden && !keeps)
            return;
        space_ = keeps ? &space : nullptr;
#endif
        std::vector<Deferred> deferred;
        std::vector<Deferred>* saved = deferred_;
        deferred_ = &deferred;
        std::vector<Bar> bars;
        std::vector<Bar>* savedBars = bars_;
        bars_ = &bars;
        const bool flat = flatContext(b), savedFlat = inFlat_;
        inFlat_ = flat;
        const std::size_t savedClipBase = clipBase_;
        clipBase_ = clips_.size();
        int restores = 0;
        const float bx = ox + b->x, by = oy + b->y;
        if (s.opacity < 1) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Opacity;
            item.alpha = s.opacity;
            out_.items.push_back(item);
            ++restores;
        }
#if WEBKIT_WITH_TRANSFORMS_3D
        if (inside || (box && s.transformed())) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Transform;
            hidden = !setMatrix(item, space.m, bx, by, b->w, b->h) || hidden;
            out_.items.push_back(item);
            ++restores;
        } else
#endif
        if (s.transformed()) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Transform;
            s.transformMatrix(b->w, b->h, item.m);
            item.m[4] += bx - (item.m[0] * bx + item.m[2] * by);
            item.m[5] += by - (item.m[1] * bx + item.m[3] * by);
            out_.items.push_back(item);
            ++restores;
        }
#if WEBKIT_WITH_CLIP_PATH
        if (clipPathOf(b, bx, by, out_))
            ++restores;
#endif
        if (s.masked && b->kind != BoxKind::Inline) {
            // Only the part of the box that its mask covers shows: the alpha of the mask image, in the border box.
            DisplayItem item;
            item.kind = DisplayItem::Kind::Mask;
            item.inset = true;
            item.x = bx;
            item.y = by;
            item.w = b->w;
            item.h = b->h;
            const std::size_t at = out_.items.size();
            out_.items.push_back(item);
            if (const MaskStyle* m = s.mask)
                maskLayers(*m, b, bx, by);
            out_.items[at].index = std::uint32_t(out_.items.size() - at - 1);
            ++restores;
        }
#if WEBKIT_WITH_FILTERS
        const auto filterItem = [&](const FilterStyle& f, DisplayItem::Kind kind) {
            DisplayItem item;
            item.kind = kind;
            item.index = std::uint32_t(out_.filters.size());
            out_.filters.push_back(filterFor(f, item.spread));
            return item;
        };
        if (s.backdropFilter && b->kind != BoxKind::Inline) {
            DisplayItem item = filterItem(*s.backdropFilter, DisplayItem::Kind::Backdrop);
            item.x = bx;
            item.y = by;
            item.w = b->w;
            item.h = b->h;
            radii(b, item.radii);
            out_.items.push_back(item);
        }
        if (s.filter) {
            DisplayItem item = filterItem(*s.filter, DisplayItem::Kind::Filter);
            item.tiled = true;
            item.x = item.y = -1e6f;
            item.w = item.h = 2e6f;
            out_.items.push_back(item);
            ++restores;
        }
#endif
        const std::size_t start = out_.items.size();
        paintSelf(b, ox, oy);
        const std::size_t afterBackground = out_.items.size();
        paintContents(b, bx, by);
        deferred_ = saved;
        bars_ = savedBars;
        inFlat_ = savedFlat;
        clipBase_ = savedClipBase;
        // (Those with a z-index other than 0 in a flat context were put in the order of the context that holds it.)
        if (flat)
            deferred.erase(std::remove_if(deferred.begin(), deferred.end(), [](const Deferred& d) { return d.z != 0; }),
                           deferred.end());
        std::stable_sort(deferred.begin(), deferred.end(), [](const Deferred& x, const Deferred& y) {
            return x.z != y.z ? x.z < y.z : x.order < y.order;
        });
#if WEBKIT_WITH_TRANSFORMS_3D
        // The boxes in the space of this one: planes of their own, after the group of this one.
        std::vector<Deferred> apart;
        if (keeps) {
            const auto it = std::stable_partition(deferred.begin(), deferred.end(), [&](const Deferred& d) { return holderOf(d.box) != b; });
            apart.assign(it, deferred.end());
            deferred.erase(it, deferred.end());
        }
#endif
        // Negative z-index: below the flow (moved to just after the background).
        std::size_t negativeStart = out_.items.size();
        for (const Deferred& d : deferred) {
            if (d.z >= 0)
                break;
            paintDeferred(d);
        }
        if (out_.items.size() > negativeStart)
            std::rotate(out_.items.begin() + std::ptrdiff_t(afterBackground), out_.items.begin() + std::ptrdiff_t(negativeStart),
                        out_.items.end());
        for (const Deferred& d : deferred)
            if (d.z >= 0)
                paintDeferred(d);
        for (const Bar& bar : bars)
            paintBar(bar);
        (void)start;
        for (int i = 0; i < restores; ++i) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
#if WEBKIT_WITH_TRANSFORMS_3D
        if (hidden)
            out_.items.resize(firstItem);
        if (inside || keeps) {
            std::vector<SpacePlane>& all = *space.planes;
            const std::size_t own = all.size();
            if (out_.items.size() > firstItem + 2)  // (more than the Transform and its Restore)
                all.push_back(SpacePlane{firstItem, out_.items.size(), space.m, bx, by, b->w, b->h});
            const std::size_t children = all.size();
            std::size_t below = children;
            for (const Deferred& d : apart) {
                paintDeferred(d);
                if (d.z < 0)
                    below = all.size();
            }
            std::rotate(all.begin() + std::ptrdiff_t(own), all.begin() + std::ptrdiff_t(children), all.begin() + std::ptrdiff_t(below));
        }
        if (keeps && !inside) {
            std::vector<std::size_t> list(planes.size()), order;
            for (std::size_t i = 0; i < list.size(); ++i)
                list[i] = i;
            orderPlanes(list, planes, order);
            std::vector<DisplayItem> items;
            items.reserve(out_.items.size() - firstItem);
            for (const std::size_t i : order)
                items.insert(items.end(), out_.items.begin() + std::ptrdiff_t(planes[i].begin), out_.items.begin() + std::ptrdiff_t(planes[i].end));
            out_.items.resize(firstItem);
            out_.items.insert(out_.items.end(), items.begin(), items.end());
        }
        space_ = outer;
#endif
    }

    void paintChild(LayoutBox* c, float ox, float oy)
    {
        if (!c->style)
            return;
        if (!c->anonymous && c->kind != BoxKind::Text && createsContext(c) && deferred_) {
            defer(c, ox, oy);
            if (!inFlat_ && zOf(c) == 0 && flatContext(c))
                hoist(c, ox, oy);
            return;
        }
        if (c->kind == BoxKind::Inline || c->kind == BoxKind::Text || c->kind == BoxKind::LineBreak) {
            paintInline(c, ox, oy);
            return;
        }
        paintSelf(c, ox, oy);
        paintContents(c, ox + c->x, oy + c->y);
    }

    // The children of a box at (bx, by), clipped and scrolled when it is a scroll container.
    void paintContents(LayoutBox* b, float bx, float by)
    {
        const ComputedStyle& s = *b->style;
        const bool clip = (b->scrolls() || s.overflowX == Overflow::Clip) && b->parent;
        float sx = 0, sy = 0;
        if (clip) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Clip;
            item.x = bx + b->border[3];
            item.y = by + b->border[0];
            item.w = b->w - b->border[1] - b->border[3];
            item.h = b->h - b->border[0] - b->border[2];
            radii(b, item.radii);
            out_.items.push_back(item);
            clips_.push_back(Clip{b, item});
            scrollOf(b, sx, sy);
        }
        if (b->kind == BoxKind::Replaced)
            replaced(b, bx, by);
        // The label of a menu button does not go into the room of the arrows.
        const bool label = b->control == Control::Select && !clip;
        if (label) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Clip;
            item.x = bx + b->contentX(), item.y = by;
            item.w = b->contentWidth(), item.h = b->h;
            out_.items.push_back(item);
        }
        for (LayoutBox* c = b->first; c; c = c->next)
            paintChild(c, bx - sx, by - sy);
        if (label) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
        }
        if (b->element && b->element == options_.focused && options_.caretVisible)
            caret(b, bx, by);
        if (clip && b->scrolls() && b->element &&
            (options_.scrollbarsAlways || b->element == options_.scrollbarOwner || s.scrollbarWidth >= 0)) {
            // After the positioned descendants, which the context paints later: the bars are over them.
            Bar bar{scrollThumbs(*b), bx, by, s.dark, s.scrollbarWidth >= 0 ? b->element->rareIfExists() : nullptr,
                    std::uint32_t(clipPool_.size()), 0};
            for (std::size_t i = clipBase_; i < clips_.size(); ++i, ++bar.clipCount)
                clipPool_.push_back(clips_[i].item);
            if (bars_)
                bars_->push_back(bar);
            else
                paintBar(bar);
        }
        if (clip) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(item);
            clips_.pop_back();
        }
    }

    void paintBar(const Bar& bar)
    {
        for (std::uint32_t i = 0; i < bar.clipCount; ++i)
            out_.items.push_back(clipPool_[bar.clipBegin + i]);
        scrollbars(bar.thumbs, bar.x, bar.y, bar.dark, bar.parts);
        for (std::uint32_t i = 0; i < bar.clipCount; ++i) {
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
    }

    // The scroll bars of a port at (x, y). `parts`: the styles of the bars of a page.
    void scrollbars(const ScrollThumbs& thumbs, float x, float y, bool dark, const ElementRare* parts)
    {
        if (parts) {
            // Each bar has the box of ::-webkit-scrollbar and, over it, that of its track; then the thumbs.
            for (const Rect* r : {&thumbs.trackV, &thumbs.trackH}) {
                barPart(parts->barStyle, *r, x, y);
                barPart(parts->barTrackStyle, *r, x, y);
            }
            barPart(parts->barCornerStyle, thumbs.corner, x, y);
            barPart(parts->barThumbStyle, thumbs.vertical, x, y);
            barPart(parts->barThumbStyle, thumbs.horizontal, x, y);
            return;
        }
        // The bars of the system that take room: a light lane with a line at the side of the content.
        const bool room = thumbs.trackV.w > 0 || thumbs.trackH.w > 0;
        for (const Rect* r : {&thumbs.trackV, &thumbs.trackH, &thumbs.corner}) {
            if (r->w <= 0 || r->h <= 0)
                continue;
            DisplayItem lane;
            lane.kind = DisplayItem::Kind::Rect;
            lane.x = x + r->x, lane.y = y + r->y, lane.w = r->w, lane.h = r->h;
            lane.color = dark ? RGBA{43, 43, 43, 255} : RGBA{250, 250, 250, 255};
            out_.items.push_back(lane);
            if (r == &thumbs.corner)
                continue;
            DisplayItem line = lane;
            (r == &thumbs.trackV ? line.w : line.h) = 1;
            line.color = dark ? RGBA{61, 61, 61, 255} : RGBA{232, 232, 232, 255};
            out_.items.push_back(line);
        }
        for (const Rect* r : {&thumbs.vertical, &thumbs.horizontal}) {
            if (r->w <= 0)
                continue;
            DisplayItem item;
            item.kind = DisplayItem::Kind::Rect;
            item.x = x + r->x;
            item.y = y + r->y;
            item.w = r->w;
            item.h = r->h;
            for (float& v : item.radii)
                v = std::min(r->w, r->h) / 2;
            if (room)
                item.color = dark ? RGBA{107, 107, 107, 255} : RGBA{193, 193, 193, 255};
            else
                item.color = dark ? RGBA{255, 255, 255, 128} : RGBA{0, 0, 0, 128};
            out_.items.push_back(item);
        }
    }

    // A part of a scroll bar with the look of the page: the backgrounds, the shadows and the borders of its style.
    void barPart(const ComputedStyle* ps, const Rect& r, float x, float y)
    {
        if (!ps || r.w <= 0 || r.h <= 0)
            return;
        float radius[4], border[4];
        for (int i = 0; i < 4; ++i)
            border[i] = ps->usedBorder(i);
        radii(*ps, r.w, r.h, radius);
        boxDecorations(*ps, x + r.x, y + r.y, r.w, r.h, radius, border, true, true, false);
    }

    // ------------------------------------------------------------------------- backgrounds and borders ---

    void radii(const LayoutBox* b, float* out) const
    {
        radii(*b->style, b->w, b->h, out);
    }

    void radii(const ComputedStyle& s, float w, float h, float* out) const
    {
        for (int i = 0; i < 4; ++i)
            out[i] = std::max(0.f, s.radius[i].resolve(std::min(w, h), 0));
        // Radii that do not fit scale down together.
        float f = 1;
        auto fit = [&](float a, float c, float len) {
            if (a + c > len && a + c > 0)
                f = std::min(f, len / (a + c));
        };
        fit(out[0], out[1], w);
        fit(out[3], out[2], w);
        fit(out[0], out[3], h);
        fit(out[1], out[2], h);
        for (int i = 0; i < 4; ++i)
            out[i] *= f;
    }

    void paintSelf(LayoutBox* b, float ox, float oy)
    {
        const ComputedStyle& s = *b->style;
        if (b->anonymous || s.visibility != Visibility::Visible)
            return;
        const float x = ox + b->x, y = oy + b->y;
        float r[4];
        radii(b, r);
        // A row and a row group have borders only in a table with collapsed borders; the borders take no room.
        float rowBorder[4] = {0, 0, 0, 0};
        const float* border = b->border;
        if ((b->kind == BoxKind::TableRow || b->kind == BoxKind::TableRowGroup) && s.borderCollapse) {
            for (int i = 0; i < 4; ++i)
                rowBorder[i] = s.usedBorder(i);
            border = rowBorder;
        }
        const bool field = b->control == Control::TextField || b->control == Control::TextArea;
        const bool colorWell = b->control == Control::None && b->element && b->element->hasTag(names::input) &&
                               equalsIgnoringCase(b->element->attribute(names::type), "color");
        if (colorWell && !s.appearanceNone && !s.controlStyled) {
            // A color field: a light capsule, and in it a capsule of the color of its value ("#rrggbb"; else black).
            DisplayItem well;
            well.kind = DisplayItem::Kind::Rect;
            well.x = x, well.y = y, well.w = b->w, well.h = b->h;
            for (float& v : well.radii)
                v = b->h / 2;
            well.color = s.dark ? RGBA{255, 255, 255, 30} : RGBA{0, 0, 0, 12};
            out_.items.push_back(well);
            const ElementRare* rare = b->element->rareIfExists();
            const std::string value = rare && rare->valueDirty ? rare->value.str() : std::string(b->element->attribute(names::value));
            int rgb[3] = {0, 0, 0};
            if (value.size() == 7 && value[0] == '#') {
                auto hex = [](char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'f' ? (ch | 0x20) - 'a' + 10 : -1; };
                bool ok = true;
                int parsed[3];
                for (int i = 0; i < 3; ++i) {
                    const int hi = hex(value[std::size_t(1 + i * 2)]), lo = hex(value[std::size_t(2 + i * 2)]);
                    ok = ok && hi >= 0 && lo >= 0;
                    parsed[i] = hi * 16 + lo;
                }
                if (ok)
                    std::copy(parsed, parsed + 3, rgb);
            }
            DisplayItem swatch = well;
            swatch.x += 3, swatch.y += 2, swatch.w -= 6, swatch.h -= 4;
            for (float& v : swatch.radii)
                v = swatch.h / 2;
            swatch.color = RGBA{std::uint8_t(rgb[0]), std::uint8_t(rgb[1]), std::uint8_t(rgb[2]), 255};
            out_.items.push_back(swatch);
        } else if ((field || b->control == Control::Button || (b->control == Control::Select && !s.listRows)) && !s.appearanceNone &&
            !s.controlStyled) {
            // The native look of a form control that the page did not style: a rounded field with a thin line, or a
            // gray rounded button. The border and the background of its style are not drawn.
            DisplayItem shape;
            shape.kind = DisplayItem::Kind::Rect;
            shape.x = x, shape.y = y, shape.w = b->w, shape.h = b->h;
            const bool search = field && b->element && !s.appearanceTextfield && equalsIgnoringCase(b->element->attribute(names::type), "search");
            for (float& v : shape.radii)
                v = search ? b->h / 2 : field ? 5 : std::min(6.f, b->h / 2);
            if (field) {
                // The line (the values of Safari): half a px of gray; around a search field 1 px of a very light gray,
                // and none on a dark page.
                const float line = search ? 1 : 0.5f;
                shape.color = search ? (s.dark ? RGBA{0, 0, 0, 0} : RGBA{0, 0, 0, 12}) : s.dark ? RGBA{255, 255, 255, 64} : RGBA{0, 0, 0, 63};
                if (shape.color.a)
                    out_.items.push_back(shape);
                shape.x += line, shape.y += line, shape.w -= 2 * line, shape.h -= 2 * line;
                for (float& v : shape.radii)
                    v = std::max(0.f, v - line);
                shape.color = s.dark ? RGBA{30, 30, 30, 255} : RGBA{255, 255, 255, 255};
            } else {
                shape.color = s.dark ? RGBA{255, 255, 255, 63} : RGBA{0, 0, 0, 28};
            }
            out_.items.push_back(shape);
            if (s.fieldParts)
                fieldParts(b, s, x, y);
        } else {
            boxDecorations(s, x, y, b->w, b->h, r, border, true, true, b == canvasOwner_ || b->parent == nullptr);
            if (s.fieldParts && b->element && b->control == Control::TextField)
                fieldParts(b, s, x, y);  // (a field with the look of the page keeps its clear button and its arrows)
        }
        if (b->listMarkerOutside && b->marker)
            marker(b, x, y);
        if (b->control == Control::Select && !s.appearanceNone && !s.listRows && b->baseline >= 0) {
            // The arrows of a menu button (one up, one down), in the middle of the room after the text.
            const float cx = x + b->w - b->border[1] - b->padding[1] / 2, cy = y + b->h / 2;
            const float half = std::min(s.fontSize, 16.f) * 0.25f, gap = half * 0.6f;
            DisplayPath p;
            p.verbBegin = std::uint32_t(out_.pathVerbs.size());
            p.pointBegin = std::uint32_t(out_.pathPoints.size());
            for (float dir : {-1.f, 1.f}) {
                out_.pathVerbs.insert(out_.pathVerbs.end(), {DisplayPath::Move, DisplayPath::Line, DisplayPath::Line});
                out_.pathPoints.insert(out_.pathPoints.end(),
                                       {cx - half, cy + dir * gap, cx, cy + dir * (gap + half), cx + half, cy + dir * gap});
            }
            p.verbCount = 6;
            p.fill = RGBA{0, 0, 0, 0};
            p.stroke = rgba(s.color);
            p.strokeWidth = std::max(1.f, half * 0.45f);
            p.lineCap = p.lineJoin = 1;
            DisplayItem item;
            item.kind = DisplayItem::Kind::Path;
            item.index = std::uint32_t(out_.paths.size());
            item.x = cx - half, item.y = cy - gap - half, item.w = half * 2, item.h = (gap + half) * 2;
            out_.paths.push_back(p);
            out_.items.push_back(item);
        }
    }

    /// A stroked path (points are x, y pairs).
    void strokePath(std::initializer_list<DisplayPath::Verb> verbs, std::initializer_list<float> points, RGBA color, float width,
                    float x, float y, float w, float h)
    {
        DisplayPath p;
        p.verbBegin = std::uint32_t(out_.pathVerbs.size());
        p.pointBegin = std::uint32_t(out_.pathPoints.size());
        for (DisplayPath::Verb v : verbs)
            out_.pathVerbs.push_back(v);
        out_.pathPoints.insert(out_.pathPoints.end(), points);
        p.verbCount = std::uint32_t(verbs.size());
        p.fill = RGBA{0, 0, 0, 0};
        p.stroke = color;
        p.strokeWidth = width;
        p.lineCap = p.lineJoin = 1;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Path;
        item.index = std::uint32_t(out_.paths.size());
        item.x = x, item.y = y, item.w = w, item.h = h;
        out_.paths.push_back(p);
        out_.items.push_back(item);
    }

    /// The parts of the native look of a search field (a magnifying glass, and a button that clears a value) and of a
    /// number field (two arrows on a gray capsule).
    void fieldParts(const LayoutBox* b, const ComputedStyle& s, float x, float y)
    {
        const float cy = y + b->h / 2;
        const RGBA gray = s.dark ? RGBA{255, 255, 255, 150} : RGBA{0, 0, 0, 150};
        const float size = searchIconSize(s.fontSize);
        DisplayItem ring;
        ring.kind = DisplayItem::Kind::Rect;
        if (s.fieldParts & FieldGlass) {
            // The glass: a ring and a handle.
            const float left = x + b->border[3] + b->padding[3] - searchIconRoom(s.fontSize);
            const float line = std::max(1.2f, size * 0.1f), d = size * 0.8f;
            ring.x = left, ring.y = cy - size / 2, ring.w = ring.h = d;
            for (float& v : ring.radii)
                v = d / 2;
            const RGBA glass = s.dark ? RGBA{255, 255, 255, 230} : RGBA{0, 0, 0, 180};
            ring.color = glass;
            out_.items.push_back(ring);
            ring.x += line, ring.y += line, ring.w = ring.h = d - 2 * line;
            ring.color = s.dark ? RGBA{30, 30, 30, 255} : RGBA{255, 255, 255, 255};
            out_.items.push_back(ring);
            const float from = d * 0.85f, to = size - line / 2;
            strokePath({DisplayPath::Move, DisplayPath::Line}, {left + from, cy - size / 2 + from, left + to, cy - size / 2 + to}, glass, line,
                       left + from, cy - size / 2 + from, to - from, to - from);
        }
        const ElementRare* rare = b->element->rareIfExists();
        const bool empty = rare && rare->valueDirty ? rare->value.empty() : b->element->attribute(names::value).empty();
        if ((s.fieldParts & FieldClear) && !empty) {
            // The clear button: a gray disc with a cross.
            DisplayItem disc = ring;
            disc.w = disc.h = size;
            disc.x = x + b->w - b->border[1] - b->padding[1] - size, disc.y = cy - size / 2;
            for (float& v : disc.radii)
                v = size / 2;
            disc.color = gray;
            out_.items.push_back(disc);
            const float mx = disc.x + size / 2, arm = size * 0.19f;
            strokePath({DisplayPath::Move, DisplayPath::Line, DisplayPath::Move, DisplayPath::Line},
                       {mx - arm, cy - arm, mx + arm, cy + arm, mx - arm, cy + arm, mx + arm, cy - arm},
                       s.dark ? RGBA{30, 30, 30, 255} : RGBA{255, 255, 255, 255}, std::max(1.f, size * 0.12f), mx - arm, cy - arm, 2 * arm, 2 * arm);
        }
        if (s.fieldParts & FieldArrows) {
            // The arrows (the shapes of Safari): a light capsule at the end of the content box, a line across its
            // middle, an arrow above the line and one below.
            const float w = numberArrowsWidth(s.fontSize), h = std::min(b->h - 2, numberArrowsHeight(s.fontSize));
            const float f = w / 0.955f;  // (the shapes are in parts of the capsule's width: 0.955 for the 11px font)
            DisplayItem pill;
            pill.kind = DisplayItem::Kind::Rect;
            pill.w = w, pill.h = h;
            pill.x = x + b->w - b->border[1] - b->padding[1] - w, pill.y = cy - h / 2;
            for (float& v : pill.radii)
                v = f * 0.27f;
            pill.color = s.dark ? RGBA{255, 255, 255, 10} : RGBA{0, 0, 0, 12};
            out_.items.push_back(pill);
            DisplayItem bar;
            bar.kind = DisplayItem::Kind::Rect;
            bar.h = std::max(1.f, std::round(f / 11));
            bar.x = pill.x + f * 0.18f, bar.w = w - f * 0.36f, bar.y = cy - bar.h / 2;
            bar.color = s.dark ? RGBA{255, 255, 255, 40} : RGBA{0, 0, 0, 36};
            out_.items.push_back(bar);
            const float mx = pill.x + w / 2, half = f * 0.27f, tip = f * 0.39f, base = f * 0.16f;
            strokePath({DisplayPath::Move, DisplayPath::Line, DisplayPath::Line, DisplayPath::Move, DisplayPath::Line, DisplayPath::Line},
                       {mx - half, cy - base, mx, cy - tip, mx + half, cy - base, mx - half, cy + base, mx, cy + tip, mx + half, cy + base},
                       s.dark ? RGBA{255, 255, 255, 140} : RGBA{0, 0, 0, 133}, std::max(1.f, f * 0.11f), pill.x, pill.y, w, h);
        }
    }

    void boxDecorations(const ComputedStyle& s, float x, float y, float w, float h, const float* r, const float* border,
                        bool leftEdge, bool rightEdge, bool canvasPainted)
    {
        outerShadows(s.boxShadow, x, y, w, h, r);
        // A background clipped to the text shows in the text's color (clippedBackgroundColor), not as a box.
        if (!canvasPainted && s.backgroundClip != BackgroundClip::Text) {
            if (!s.backgroundColor.transparent()) {
                DisplayItem item;
                item.kind = DisplayItem::Kind::Rect;
                item.x = x;
                item.y = y;
                item.w = w;
                item.h = h;
                std::copy(r, r + 4, item.radii);
                item.color = rgba(s.backgroundColor);
                if (s.backgroundClip == BackgroundClip::PaddingBox || s.backgroundClip == BackgroundClip::ContentBox) {
                    item.x += border[3];
                    item.y += border[0];
                    item.w -= border[1] + border[3];
                    item.h -= border[0] + border[2];
                } else if ((r[0] > 0 || r[1] > 0 || r[2] > 0 || r[3] > 0) && opaqueBorders(s, border)) {
                    // Round corners under borders that hide the background: the background ends half a px inside
                    // the box, so that its color does not show at the outer edge of the borders.
                    item.x += 0.5f, item.y += 0.5f, item.w -= 1, item.h -= 1;
                    for (float& v : item.radii)
                        v = std::max(0.f, v - 0.5f);
                }
                out_.items.push_back(item);
            }
            backgroundImages(backgroundLayer(s), s.backgroundMore, x, y, w, h, r, border);
        }
        for (const Shadow* sh = s.boxShadow; sh; sh = sh->next)
            if (sh->inset)
                shadow(*sh, x, y, w, h, r);
        borders(s, x, y, w, h, r, border, leftEdge, rightEdge);
        if (s.outlineStyle != BorderStyle::None && s.outlineStyle != BorderStyle::Hidden && s.outlineWidth > 0) {
            const float o = s.outlineOffset + s.outlineWidth;
            DisplayItem item;
            item.kind = DisplayItem::Kind::Border;
            item.x = x - o;
            item.y = y - o;
            item.w = w + 2 * o;
            item.h = h + 2 * o;
            for (int i = 0; i < 4; ++i) {
                item.widths[i] = s.outlineWidth;
                item.colors[i] = rgba(s.outlineStyle == BorderStyle::Auto ? Color::rgb(0, 103, 244, 200) : s.outlineColor);
                item.styles[i] = lineStyleOf(s.outlineStyle);
                item.radii[i] = r[i] > 0 ? r[i] + o : (s.outlineStyle == BorderStyle::Auto ? 3 : 0);
            }
            out_.items.push_back(item);
        }
    }

    // Each side has a solid border of 1 px or more with no transparency.
    static bool opaqueBorders(const ComputedStyle& s, const float* border)
    {
        for (int i = 0; i < 4; ++i)
            if (border[i] < 1 || s.borderStyle[i] != BorderStyle::Solid || s.borderColor[i].a != 255)
                return false;
        return true;
    }

    void borders(const ComputedStyle& s, float x, float y, float w, float h, const float* r, const float* border,
                 bool leftEdge, bool rightEdge)
    {
        bool any = false;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Border;
        item.x = x;
        item.y = y;
        item.w = w;
        item.h = h;
        std::copy(r, r + 4, item.radii);
        for (int i = 0; i < 4; ++i) {
            float width = border[i];
            if ((i == 3 && !leftEdge) || (i == 1 && !rightEdge))
                width = 0;
            item.widths[i] = width;
            Color c = s.borderColor[i];
            const BorderStyle st = s.borderStyle[i];
            if (st == BorderStyle::Inset || st == BorderStyle::Groove)
                c = shade(c, i == 0 || i == 3 ? 0.6f : 1.4f);
            else if (st == BorderStyle::Outset || st == BorderStyle::Ridge)
                c = shade(c, i == 0 || i == 3 ? 1.4f : 0.6f);
            item.colors[i] = rgba(c);
            item.styles[i] = lineStyleOf(st);
            if (width > 0 && c.a > 0)
                any = true;
        }
        if (any)
            out_.items.push_back(item);
    }

    /// The outer shadows of a list: the first is on top, so the last is painted first.
    void outerShadows(const Shadow* sh, float x, float y, float w, float h, const float* r)
    {
        if (!sh)
            return;
        outerShadows(sh->next, x, y, w, h, r);
        if (!sh->inset)
            shadow(*sh, x, y, w, h, r);
    }

    void shadow(const Shadow& sh, float x, float y, float w, float h, const float* r)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::Shadow;
        item.x = x;
        item.y = y;
        item.w = w;
        item.h = h;
        std::copy(r, r + 4, item.radii);
        item.dx = sh.x;
        item.dy = sh.y;
        item.blur = sh.blur;
        item.spread = sh.spread;
        item.inset = sh.inset;
        item.color = rgba(sh.color);
        out_.items.push_back(item);
    }

    /// An image layer: the background's, or the mask's.
    struct Layer
    {
        const BackgroundImage& image;
        BackgroundRepeat repeat;
        const Length& positionX;
        const Length& positionY;
        BackgroundSizeKind sizeKind;
        const Length& sizeW;
        const Length& sizeH;
    };
    static Layer backgroundLayer(const ComputedStyle& s)
    {
        return Layer{s.backgroundImage, s.backgroundRepeat, s.backgroundPositionX, s.backgroundPositionY,
                     s.backgroundSizeKind, s.backgroundSizeW, s.backgroundSizeH};
    }

    /// The entry of layer `i` in a list of `count` values after the first one: -1 for the first value (a layer past
    /// the end of a list takes the value at the start again).
    static int layerEntry(int i, std::uint8_t count) { return i % (count + 1) - 1; }

    /// Layer `i` (0 is the first one) of a background or a mask.
    static Layer layerAt(const Layer& first, const MoreLayers* more, int i)
    {
        if (i == 0)
            return first;
        const int repeat = layerEntry(i, more->repeats), px = layerEntry(i, more->xs), py = layerEntry(i, more->ys),
                  size = layerEntry(i, more->sizes);
        return Layer{more->image[i - 1],
                     repeat < 0 ? first.repeat : more->repeat[repeat],
                     px < 0 ? first.positionX : more->x[px],
                     py < 0 ? first.positionY : more->y[py],
                     size < 0 ? first.sizeKind : more->sizeKind[size],
                     size < 0 ? first.sizeW : more->sizeW[size],
                     size < 0 ? first.sizeH : more->sizeH[size]};
    }

    /// The image layers of a background or a mask: the last one first, so that the first one is on top.
    void backgroundImages(const Layer& first, const MoreLayers* more, float x, float y, float w, float h, const float* r,
                          const float* border = nullptr)
    {
        for (int i = more ? more->images : 0; i >= 0; --i) {
            const Layer layer = layerAt(first, more, i);
            if (!layer.image.none())
                backgroundImage(layer, x, y, w, h, r, border);
        }
    }

    /// The layers of the mask of the box `b` at x, y, the last one first: each in its painting area (mask-clip), placed
    /// in its positioning area (mask-origin), and put on the layers under it as its mask-composite says (the last layer
    /// has none under it). No-clip is the border box here.
    void maskLayers(const MaskStyle& m, const LayoutBox* b, float x, float y)
    {
        const MoreLayers* more = m.more;
        const Layer first{m.image, m.repeat, m.positionX, m.positionY, m.sizeKind, m.sizeW, m.sizeH};
        const auto inset = [&](MaskBox box, float* out) {
            for (int k = 0; k < 4; ++k)
                out[k] = box == MaskBox::PaddingBox ? b->border[k] : box == MaskBox::ContentBox ? b->border[k] + b->padding[k] : 0;
        };
        float r[4];
        radii(b, r);
        const int last = more ? more->images : 0;
        for (int i = last; i >= 0; --i) {
            const Layer layer = layerAt(first, more, i);
            if (layer.image.none())
                continue;
            const int clip = more ? layerEntry(i, more->clips) : -1, origin = more ? layerEntry(i, more->origins) : -1,
                      composite = more ? layerEntry(i, more->composites) : -1;
            float c[4], o[4];
            inset(clip < 0 ? m.clip : more->clip[clip], c);
            inset(origin < 0 ? m.origin : more->origin[origin], o);
            // (backgroundImage takes the positioning area as insets of the painting area.)
            const float between[4] = {o[0] - c[0], o[1] - c[1], o[2] - c[2], o[3] - c[3]};
            // The painting area has the round corners of the border box, made smaller by the insets at each corner.
            const float corner[4] = {std::max(0.f, r[0] - std::max(c[0], c[3])), std::max(0.f, r[1] - std::max(c[0], c[1])),
                                     std::max(0.f, r[2] - std::max(c[2], c[1])), std::max(0.f, r[3] - std::max(c[2], c[3]))};
            const MaskComposite how = i == last ? MaskComposite::Add : composite < 0 ? m.composite : more->composite[composite];
            if (how != MaskComposite::Add) {
                // A layer of its own, put on the layers under it as a whole (also where this layer has nothing).
                DisplayItem item;
                item.kind = DisplayItem::Kind::Opacity;
                item.composite = std::uint8_t(how);
                out_.items.push_back(item);
            }
            backgroundImage(layer, x + c[3], y + c[0], b->w - c[1] - c[3], b->h - c[0] - c[2], corner, between);
            if (how != MaskComposite::Add) {
                DisplayItem item;
                item.kind = DisplayItem::Kind::Restore;
                out_.items.push_back(item);
            }
        }
    }

    void backgroundImage(const Layer& s, float x, float y, float w, float h, const float* r, const float* border = nullptr)
    {
        // The positioning area is the padding box.
        float px = x, py = y, pw = w, ph = h;
        if (border) {
            px += border[3];
            py += border[0];
            pw -= border[1] + border[3];
            ph -= border[0] + border[2];
        }
        DisplayItem clip;
        clip.kind = DisplayItem::Kind::Clip;
        clip.x = x;
        clip.y = y;
        clip.w = w;
        clip.h = h;
        if (r)
            std::copy(r, r + 4, clip.radii);
        if (const Gradient* g = s.image.gradient) {
            // A gradient has no size of its own: the positioning area's, or that of background-size.
            float tw = pw, th = ph;
            if (s.sizeKind == BackgroundSizeKind::Lengths) {
                if (s.sizeW.isSpecified())
                    tw = s.sizeW.resolve(pw, pw);
                if (s.sizeH.isSpecified())
                    th = s.sizeH.resolve(ph, ph);
            }
            if (tw <= 0 || th <= 0)
                return;
            DisplayGradient dg;
            dg.radial = g->radial;
            dg.conic = g->conic;
            dg.repeating = g->repeating;
            dg.angle = g->angle;
            if (g->toCorner) {
                // To a corner: the line of the middle color goes through the two other corners.
                const float a = std::atan2(th, tw) * 180 / float(M_PI);
                dg.angle = g->angle < 90 ? a : g->angle < 180 ? 180 - a : g->angle < 270 ? 180 + a : 360 - a;
            }
            // The length of the gradient line, for the stops that are lengths.
            const float rad = dg.angle * float(M_PI) / 180;
            if (g->radial) {
                // The center and the radii: to a side or a corner of the box, or as given.
                const float cx = g->centerX.resolve(tw, tw / 2), cy = g->centerY.resolve(th, th / 2);
                const bool closest = g->extent == 1 || g->extent == 2;
                const float left = std::abs(cx), right = std::abs(tw - cx), top = std::abs(cy), bottom = std::abs(th - cy);
                const float dx = closest ? std::min(left, right) : std::max(left, right);
                const float dy = closest ? std::min(top, bottom) : std::max(top, bottom);
                const bool side = g->extent == 1 || g->extent == 3;
                dg.cx = cx / tw;
                dg.cy = cy / th;
                if (g->extent == 4) {
                    dg.rx = g->radiusX.resolve(tw, 0);
                    dg.ry = g->circle ? dg.rx : g->radiusY.resolve(th, 0);
                } else if (g->circle) {
                    dg.rx = dg.ry = side ? (closest ? std::min(dx, dy) : std::max(dx, dy)) : std::sqrt(dx * dx + dy * dy);
                } else {
                    dg.rx = dx * (side ? 1 : std::sqrt(2.f));
                    dg.ry = dy * (side ? 1 : std::sqrt(2.f));
                }
            }
            if (g->conic) {
                dg.cx = g->centerX.resolve(tw, tw / 2) / tw;
                dg.cy = g->centerY.resolve(th, th / 2) / th;
            }
            const float line = g->radial ? std::max(dg.rx, 0.01f) : std::abs(tw * std::sin(rad)) + std::abs(th * std::cos(rad));
            // Stops without a position spread evenly between their neighbors.
            float stops[10];
            for (int i = 0; i < g->count; ++i)
                stops[i] = g->stops[i] < 0 ? -1 : std::clamp(g->stops[i] + g->stopPx[i] / line, 0.f, 1.f);
            if (stops[0] < 0)
                stops[0] = 0;
            if (stops[g->count - 1] < 0)
                stops[g->count - 1] = 1;
            for (int i = 1; i < g->count; ++i) {
                if (stops[i] >= 0) {
                    stops[i] = std::max(stops[i], stops[i - 1]);
                    continue;
                }
                int j = i;
                while (stops[j] < 0)
                    ++j;
                for (int k = i; k < j; ++k)
                    stops[k] = stops[i - 1] + (stops[j] - stops[i - 1]) * float(k - i + 1) / float(j - i + 1);
                i = j - 1;
            }
            // Colors mix with their alpha applied, so a fade to a transparent stop keeps the color of its neighbor: the
            // stop takes that color (two stops when its neighbors differ).
            for (int i = 0; i < g->count && dg.count < 10; ++i) {
                const RGBA own = rgba(g->colors[i]);
                auto add = [&](RGBA color) {
                    dg.colors[dg.count] = color;
                    dg.stops[dg.count++] = stops[i];
                };
                const RGBA* before = i > 0 && g->colors[i - 1].a > 0 ? &dg.colors[dg.count - 1] : nullptr;
                const bool after = i + 1 < g->count && g->colors[i + 1].a > 0;
                if (own.a != 0 || (!before && !after)) {
                    add(own);
                    continue;
                }
                const RGBA next = after ? rgba(g->colors[i + 1]) : RGBA{};
                if (before)
                    add(RGBA{before->r, before->g, before->b, 0});
                if (after && dg.count < 10 && !(before && before->r == next.r && before->g == next.g && before->b == next.b))
                    add(RGBA{next.r, next.g, next.b, 0});
            }
            out_.gradients.push_back(dg);
            DisplayItem item;
            item.kind = DisplayItem::Kind::Gradient;
            item.index = std::uint32_t(out_.gradients.size() - 1);
            const float ox = px + s.positionX.resolve(pw - tw, 0), oy = py + s.positionY.resolve(ph - th, 0);
            if (tw == pw && th == ph && ox == px && oy == py) {
                item.x = px;
                item.y = py;
                item.w = pw;
                item.h = ph;
                if (r)
                    std::copy(r, r + 4, item.radii);
                out_.items.push_back(item);
                return;
            }
            // Tiles in the box, as many as an image's (a limit keeps small tiles over a large box cheap).
            const bool rx = s.repeat == BackgroundRepeat::Repeat || s.repeat == BackgroundRepeat::RepeatX;
            const bool ry = s.repeat == BackgroundRepeat::Repeat || s.repeat == BackgroundRepeat::RepeatY;
            const float x0 = rx ? ox - std::ceil((ox - x) / tw) * tw : ox, y0 = ry ? oy - std::ceil((oy - y) / th) * th : oy;
            const int cols = rx ? int(std::ceil((x + w - x0) / tw)) : 1, rows = ry ? int(std::ceil((y + h - y0) / th)) : 1;
            if (cols <= 0 || rows <= 0 || cols * rows > 1024)
                return;
            out_.items.push_back(clip);
            for (int j = 0; j < rows; ++j)
                for (int i = 0; i < cols; ++i) {
                    item.x = x0 + float(i) * tw;
                    item.y = y0 + float(j) * th;
                    item.w = tw;
                    item.h = th;
                    out_.items.push_back(item);
                }
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
            return;
        }
        if (!s.image.url || !options_.image)
            return;
        std::shared_ptr<platform::Image> image = options_.image(s.image.url);
        if (!image || image->width <= 0 || image->height <= 0)
            return;
        // The tile size.
        float iw = float(image->width), ih = float(image->height);
        float tw = iw, th = ih;
        if (s.sizeKind == BackgroundSizeKind::Cover || s.sizeKind == BackgroundSizeKind::Contain) {
            const float scale = s.sizeKind == BackgroundSizeKind::Cover ? std::max(pw / iw, ph / ih)
                                                                                    : std::min(pw / iw, ph / ih);
            tw = iw * scale;
            th = ih * scale;
        } else {
            const bool wAuto = !s.sizeW.isSpecified(), hAuto = !s.sizeH.isSpecified();
            if (!wAuto)
                tw = s.sizeW.resolve(pw, iw);
            if (!hAuto)
                th = s.sizeH.resolve(ph, ih);
            if (!wAuto && hAuto)
                th = ih * tw / iw;
            else if (wAuto && !hAuto)
                tw = iw * th / ih;
        }
        if (tw <= 0 || th <= 0)
            return;
        const float ox = px + s.positionX.resolve(pw - tw, 0);
        const float oy = py + s.positionY.resolve(ph - th, 0);
        out_.images.push_back(image);
        out_.items.push_back(clip);
        DisplayItem item;
        item.kind = DisplayItem::Kind::Image;
        item.index = std::uint32_t(out_.images.size() - 1);
        item.tileW = tw;
        item.tileH = th;
        item.originX = ox;
        item.originY = oy;
        const bool rx = s.repeat == BackgroundRepeat::Repeat || s.repeat == BackgroundRepeat::RepeatX;
        const bool ry = s.repeat == BackgroundRepeat::Repeat || s.repeat == BackgroundRepeat::RepeatY;
        if (const Element* root = svg::imageRoot(*image)) {
            // Each tile draws the shapes again: a limit keeps small tiles over a large box cheap enough.
            const float x0 = rx ? ox - std::ceil((ox - x) / tw) * tw : ox, y0 = ry ? oy - std::ceil((oy - y) / th) * th : oy;
            const int cols = rx ? int(std::ceil((x + w - x0) / tw)) : 1, rows = ry ? int(std::ceil((y + h - y0) / th)) : 1;
            if (cols > 0 && rows > 0 && cols * rows <= 64)
                for (int j = 0; j < rows; ++j)
                    for (int i = 0; i < cols; ++i)
                        svg::paint(*root, x0 + float(i) * tw, y0 + float(j) * th, tw, th, out_, nullptr, &platform_);
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
            return;
        }
        item.tiled = rx || ry;
        item.x = rx ? x : ox;
        item.y = ry ? y : oy;
        item.w = rx ? w : tw;
        item.h = ry ? h : th;
        out_.items.push_back(item);
        DisplayItem restore;
        restore.kind = DisplayItem::Kind::Restore;
        out_.items.push_back(restore);
    }

    // ----------------------------------------------------------------------------------------- inline ---

    void paintInline(LayoutBox* b, float ox, float oy)
    {
        const ComputedStyle& s = *b->style;
        const float x = ox + b->x, y = oy + b->y;
        if (b->kind == BoxKind::Text) {
            if (s.visibility == Visibility::Visible)
                text(b, x, y);
            return;
        }
        if (b->kind == BoxKind::LineBreak)
            return;
        // An inline box: its pieces' backgrounds and borders, then its children.
        if (s.visibility == Visibility::Visible && !b->anonymous) {
            const float r[4] = {0, 0, 0, 0};
            for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
                const Fragment& f = b->fragments[i];
                const float left = f.first ? b->border[3] + b->padding[3] : 0;
                const float right = f.last ? b->border[1] + b->padding[1] : 0;
                (void)left;
                (void)right;
                boxDecorations(s, x + f.x, y + f.y, f.w, f.h, r, b->border, f.first, f.last, false);
            }
        }
        for (LayoutBox* c = b->first; c; c = c->next)
            paintChild(c, x, y);
    }

    void text(LayoutBox* b, float x, float y)
    {
        const ComputedStyle& s = *b->style;
        platform::Font* font = fontFor(s, platform_);
        if (!font)
            return;
        const RGBA color = s.color.a == 0 ? clippedBackgroundColor(b, rgba(s.color)) : rgba(s.color);
        for (std::uint32_t i = 0; i < b->fragmentCount; ++i) {
            const Fragment& f = b->fragments[i];
            std::string_view t(b->text + f.start, f.length);
            // Trailing spaces draw nothing.
            while (!t.empty() && t.back() == ' ' && !s.preservesSpaces())
                t.remove_suffix(1);
            std::string withEllipsis;
            if (f.ellipsis) {
                withEllipsis.assign(t);
                withEllipsis += "\xE2\x80\xA6";
                t = withEllipsis;
            }
            if (t.empty())
                continue;
#if WEBKIT_WITH_SELECTION
            if (options_.selected && b->node)
                if (const auto it = options_.selected->find(b->node); it != options_.selected->end()) {
                    const std::uint32_t from = std::max(f.start, it->second.first), to = std::min(f.start + f.length, it->second.second);
                    if (from < to) {
                        const float before = from > f.start ? measureText(*font, std::string_view(b->text + f.start, from - f.start), s) : 0;
                        const float width = to == f.start + f.length ? f.w - before : measureText(*font, std::string_view(b->text + from, to - from), s);
                        selectionRect(x + f.x + before, y + f.y, width, f.h, options_.selectionActive ? RGBA{51, 144, 255, 110} : RGBA{128, 128, 128, 90});
                    }
                }
#endif
            // (Small caps: a text item for each part, the lowercase letters as capitals in the smaller font.)
            const auto draw = [&](float tx, float ty, RGBA c) {
                float at = tx;
                const auto part = [&](std::string_view text, platform::Font& partFont, float width) {
                    DisplayItem item = textItem(&partFont, s, text, at, ty);
                    item.color = c;
                    out_.items.push_back(item);
                    at += width;
                };
                // (word-spacing: the platform draws a text item with the spaces of the font: an item for each word.)
                std::string_view rest = t;
                while (!rest.empty()) {
                    std::size_t n = rest.size();
                    if (s.wordSpacing != 0) {
                        n = std::min(rest.find(' '), rest.find("\xC2\xA0"));
                        n = n == std::string_view::npos ? rest.size() : n + (rest[n] == ' ' ? 1 : 2);
                    }
                    const std::string_view word = rest.substr(0, n);
                    if (!smallCapsParts(*font, word, s, part))
                        part(word, *font, n < rest.size() ? measureText(*font, word, s) : 0);
                    rest.remove_prefix(n);
                }
            };
            if (s.textShadow)
                draw(x + f.x + s.textShadow->x, y + f.baseline + s.textShadow->y, rgba(s.textShadow->color));
            draw(x + f.x, y + f.baseline, color);
            if (s.decorationsInEffect != DecorationNone) {
                const float thickness = std::max(1.f, s.fontSize / 16);
                const RGBA color = rgba(s.decorationColorInEffect.a ? s.decorationColorInEffect : s.color);
                auto line = [&](float ly) {
                    DisplayItem item;
                    item.kind = DisplayItem::Kind::Line;
                    item.x = x + f.x;
                    item.y = ly;
                    item.w = f.w;
                    item.h = thickness;
                    item.color = color;
                    out_.items.push_back(item);
                };
                const float base = y + f.baseline;
                if (s.decorationsInEffect & DecorationUnderline)
                    line(base + std::max(1.f, font->metrics.descent * 0.4f));
                if (s.decorationsInEffect & DecorationOverline)
                    line(base - font->metrics.ascent);
                if (s.decorationsInEffect & DecorationLineThrough)
                    line(base - font->metrics.xHeight / 2);
            }
        }
    }

#if WEBKIT_WITH_SELECTION
    void selectionRect(float x, float y, float w, float h, RGBA color)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::Rect;
        item.x = x;
        item.y = y;
        item.w = w;
        item.h = h;
        item.color = color;
        out_.items.push_back(item);
    }
#endif

    /// For text of no color under a box with background-clip: text, the mean color of that box's gradient (or its
    /// background color); else `color`. The gradient itself is not cut to the glyphs.
    static RGBA clippedBackgroundColor(const LayoutBox* b, RGBA color)
    {
        for (const LayoutBox* a = b->parent; a; a = a->parent) {
            if (a->anonymous || !a->style || a->style->backgroundClip != BackgroundClip::Text)
                continue;
            const ComputedStyle& s = *a->style;
            if (const Gradient* g = s.backgroundImage.gradient; g && g->count > 0) {
                int sum[4] = {0, 0, 0, 0};
                for (int i = 0; i < g->count; ++i)
                    sum[0] += g->colors[i].r, sum[1] += g->colors[i].g, sum[2] += g->colors[i].b, sum[3] += g->colors[i].a;
                return RGBA{std::uint8_t(sum[0] / g->count), std::uint8_t(sum[1] / g->count), std::uint8_t(sum[2] / g->count),
                            std::uint8_t(sum[3] / g->count)};
            }
            return s.backgroundColor.transparent() ? color : rgba(s.backgroundColor);
        }
        return color;
    }

    DisplayItem textItem(platform::Font* font, const ComputedStyle& s, std::string_view t, float x, float baseline)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::Text;
        item.font = font;
        item.x = x;
        item.y = baseline;
        item.color = rgba(s.color);
        item.letterSpacing = s.letterSpacing;
        item.smooth = s.fontSmoothing;
        item.wordSpacing = s.wordSpacing;
        item.textOffset = std::uint32_t(out_.text.size());
        item.textLength = std::uint32_t(t.size());
        out_.text.append(t.data(), t.size());
        return item;
    }

    void marker(LayoutBox* b, float x, float y)
    {
        const ComputedStyle& s = *b->style;
        platform::Font* font = fontFor(s, platform_);
        if (!font || b->baseline < 0)
            return;
        const std::string_view m(b->marker, b->markerLength);
        const float w = measureText(*font, m, s);
        out_.items.push_back(textItem(font, s, m, x + b->contentX() - w - s.fontSize * 0.5f, y + b->baseline));
    }

    // ------------------------------------------------------------------------------- replaced, controls ---

    void replaced(LayoutBox* b, float x, float y)
    {
        const ComputedStyle& s = *b->style;
        if (s.visibility != Visibility::Visible)
            return;
        const float cx = x + b->contentX(), cy = y + b->contentY();
        const float cw = b->contentWidth(), ch = b->contentHeight();
        switch (b->control) {
        case Control::Checkbox:
        case Control::Radio: {
            const bool on = b->element && isChecked(*b->element);
            if (on) {
                DisplayItem fill;
                fill.kind = DisplayItem::Kind::Rect;
                fill.x = x;
                fill.y = y;
                fill.w = b->w;
                fill.h = b->h;
                const float r = b->control == Control::Radio ? b->w / 2 : 2;
                for (float& v : fill.radii)
                    v = r;
                fill.color = RGBA{0, 103, 244, 255};
                out_.items.push_back(fill);
                if (b->control == Control::Radio) {
                    DisplayItem dot = fill;
                    const float d = b->w * 0.4f;
                    dot.x = x + (b->w - d) / 2;
                    dot.y = y + (b->h - d) / 2;
                    dot.w = dot.h = d;
                    for (float& v : dot.radii)
                        v = d / 2;
                    dot.color = RGBA{255, 255, 255, 255};
                    out_.items.push_back(dot);
                } else {
                    // A check mark as two strokes.
                    DisplayItem a;
                    a.kind = DisplayItem::Kind::Line;
                    a.color = RGBA{255, 255, 255, 255};
                    a.h = 2;
                    a.x = x + b->w * 0.25f;
                    a.y = y + b->h * 0.5f;
                    a.w = b->w * 0.5f;
                    out_.items.push_back(a);
                }
            }
            return;
        }
        case Control::Range: {
            const RangeState range = b->element ? rangeState(*b->element) : RangeState();
            const float t = range.max > range.min ? float((range.value - range.min) / (range.max - range.min)) : 0;
            const ElementRare* rare = b->element ? b->element->rareIfExists() : nullptr;
            if (s.appearanceNone && rare && rare->thumbStyle && rare->thumbStyle->appearanceNone) {
                // A range field that the page draws: the track and the thumb are boxes with the styles of
                // ::-webkit-slider-runnable-track and ::-webkit-slider-thumb. The track is as high as the thumb
                // when it has no height, and sits in the middle; the thumb sits at the top of the track. The sizes are those
                // of the border boxes (the style sheet of Safari gives the parts box-sizing: border-box).
                auto part = [&](const ComputedStyle& ps, float px, float py, float pw, float ph) {
                    float pr[4], pb[4];
                    for (int i = 0; i < 4; ++i) {
                        pr[i] = std::min(std::max(0.f, ps.radius[i].resolve(std::min(pw, ph), 0)), std::min(pw, ph) / 2);
                        pb[i] = ps.usedBorder(i);
                    }
                    boxDecorations(ps, px, py, pw, ph, pr, pb, true, true, false);
                };
                const ComputedStyle& ts = *rare->thumbStyle;
                const float tw = ts.width.isFixed() ? ts.width.px : 0, th = ts.height.isFixed() ? ts.height.px : 0;
                const ComputedStyle* ks = rare->trackStyle;
                const float kh = ks && ks->height.isFixed() ? ks->height.px : th;
                const float ky = cy + (ch - kh) / 2;
                if (ks)
                    part(*ks, cx, ky, cw, kh);
                part(ts, cx + t * (cw - tw), ky + ts.margin[0].resolve(0, 0), tw, th);
                return;
            }
            DisplayItem track;
            track.kind = DisplayItem::Kind::Rect;
            // A track with the part before the thumb in the accent color, and a white thumb with a thin edge.
            track.x = cx;
            track.y = cy + ch / 2 - 4;
            track.w = cw;
            track.h = 8;
            for (float& v : track.radii)
                v = 4;
            track.color = s.dark ? RGBA{255, 255, 255, 50} : RGBA{229, 229, 229, 255};
            out_.items.push_back(track);
            DisplayItem thumb;
            thumb.kind = DisplayItem::Kind::Rect;
            thumb.w = 24, thumb.h = 16;
            thumb.x = cx + t * (cw - thumb.w);
            thumb.y = cy + ch / 2 - 8;
            for (float& v : thumb.radii)
                v = 8;
            DisplayItem filled = track;
            filled.w = thumb.x + thumb.w / 2 - cx;
            filled.color = RGBA{0, 103, 244, 255};
            out_.items.push_back(filled);
            thumb.color = RGBA{0, 0, 0, 40};
            out_.items.push_back(thumb);
            thumb.x += 0.5f, thumb.y += 0.5f, thumb.w -= 1, thumb.h -= 1;
            thumb.color = RGBA{255, 255, 255, 255};
            out_.items.push_back(thumb);
            return;
        }
        default:
            break;
        }
        if (b->element && b->element->ns() == Namespace::Svg && b->element->localName() == names::svg) {
            svg::paint(*b->element, cx, cy, cw, ch, out_, nullptr, &platform_, &options_.image);
            return;
        }
        if (b->element && (b->element->hasTag(names::progress) || b->element->hasTag(names::meter))) {
            // A bar in the middle of the box: 8px thick for a progress, 12px for a meter.
            const bool meter = b->element->hasTag(names::meter);
            DisplayItem track;
            track.kind = DisplayItem::Kind::Rect;
            track.x = cx;
            track.w = cw;
            track.h = std::min(ch, meter ? 12.f : 8.f);
            track.y = cy + (ch - track.h) / 2;
            for (float& v : track.radii)
                v = track.h / 2;
            track.color = s.dark ? RGBA{255, 255, 255, 50} : RGBA{229, 229, 229, 255};
            out_.items.push_back(track);
            const Element& e = *b->element;
            auto number = [&](const char* name, double fallback) {
                const Atom atom = e.document().atoms().find(name);
                double v = fallback;
                if (atom && e.hasAttribute(atom))
                    parseHtmlFloat(e.attribute(atom), v);
                return v;
            };
            const double min = meter ? number("min", 0) : 0, max = std::max(min, number("max", 1));
            const double value = std::clamp(number("value", 0), min, max);
            RGBA color{0, 103, 244, 255};
            if (meter) {
                // Green in the best part of the range, yellow next to it, red in the part after that.
                const double low = std::clamp(number("low", min), min, max), high = std::clamp(number("high", max), low, max);
                const double optimum = std::clamp(number("optimum", (min + max) / 2), min, max);
                const int rank = optimum < low    ? (value <= low ? 0 : value <= high ? 1 : 2)
                                 : optimum > high ? (value >= high ? 0 : value >= low ? 1 : 2)
                                                  : (value >= low && value <= high ? 0 : 1);
                color = rank == 0 ? RGBA{52, 199, 89, 255} : rank == 1 ? RGBA{255, 204, 0, 255} : RGBA{255, 59, 48, 255};
            }
            if (max > min && value > min) {
                DisplayItem bar = track;
                bar.w = std::max(track.h, cw * float((value - min) / (max - min)));
                bar.color = color;
                out_.items.push_back(bar);
            }
            return;
        }
        if (b->element && b->element->hasTag(names::iframe)) {
            if (const DisplayList* list = options_.frame ? options_.frame(*b->element) : nullptr)
                frameList(*list, cx, cy, cw, ch);
            return;
        }
        // A canvas has no image in its box: its picture changes after layout. So does a video: its frame, else its poster.
        const bool canvas = b->element && b->element->hasTag(names::canvas);
        const bool media = b->element && (b->element->hasTag(names::video) || b->element->hasTag(names::audio));
        // The shared pointer keeps the image while the list is drawn.
        std::shared_ptr<platform::Image> image;
        if (b->element)
            if (const ElementRare* r = b->element->rareIfExists(); r && (b->image || canvas || media))
                image = media && r->videoFrame ? r->videoFrame : r->image ? r->image->image : nullptr;
        if (!image) {
            if (media)
                mediaControls(*b->element, cx, cy, cw, ch);
            return;
        }
        // object-fit within the content box.
        float iw = float(image->width), ih = float(image->height);
        float dw = cw, dh = ch, dx = cx, dy = cy;
        if (iw > 0 && ih > 0 && s.objectFit != ObjectFit::Fill) {
            float scale = 1;
            if (s.objectFit == ObjectFit::Contain || (s.objectFit == ObjectFit::ScaleDown && (iw > cw || ih > ch)))
                scale = std::min(cw / iw, ch / ih);
            else if (s.objectFit == ObjectFit::Cover)
                scale = std::max(cw / iw, ch / ih);
            dw = iw * scale;
            dh = ih * scale;
            dx = cx + (cw - dw) / 2;
            dy = cy + (ch - dh) / 2;
        }
        const bool clipNeeded = dw > cw || dh > ch;
        if (clipNeeded) {
            DisplayItem clip;
            clip.kind = DisplayItem::Kind::Clip;
            clip.x = cx;
            clip.y = cy;
            clip.w = cw;
            clip.h = ch;
            out_.items.push_back(clip);
        }
        if (const Element* root = svg::imageRoot(*image)) {
            svg::paint(*root, dx, dy, dw, dh, out_, nullptr, &platform_);
            out_.images.push_back(image);  // the list keeps the image's document while it is drawn
        } else {
            out_.images.push_back(image);
            DisplayItem item;
            item.kind = DisplayItem::Kind::Image;
            item.index = std::uint32_t(out_.images.size() - 1);
            item.x = dx;
            item.y = dy;
            item.w = dw;
            item.h = dh;
            float r[4];
            radii(b, item.radii);
            (void)r;
            out_.items.push_back(item);
        }
        if (clipNeeded) {
            DisplayItem restore;
            restore.kind = DisplayItem::Kind::Restore;
            out_.items.push_back(restore);
        }
        if (media)
            mediaControls(*b->element, cx, cy, cw, ch);
    }

    /// The controls of a video or an audio element with the controls attribute, over its content box: a bar with the
    /// play button, the time, the track and the time that is left. A video that has no data yet shows a play mark.
    void mediaControls(const Element& e, float x, float y, float w, float h)
    {
        if (!options_.media || !e.hasAttribute(names::controls))
            return;
        const MediaControlsState state = options_.media(e);
        const bool video = e.hasTag(names::video);
        const RGBA white{255, 255, 255, 255};
        auto fill = [&](std::initializer_list<DisplayPath::Verb> verbs, std::initializer_list<float> points, float px, float py, float pw, float ph) {
            DisplayPath p;
            p.verbBegin = std::uint32_t(out_.pathVerbs.size());
            p.pointBegin = std::uint32_t(out_.pathPoints.size());
            for (DisplayPath::Verb v : verbs)
                out_.pathVerbs.push_back(v);
            out_.pathPoints.insert(out_.pathPoints.end(), points);
            p.verbCount = std::uint32_t(verbs.size());
            p.fill = white;
            p.stroke = RGBA{0, 0, 0, 0};
            DisplayItem item;
            item.kind = DisplayItem::Kind::Path;
            item.index = std::uint32_t(out_.paths.size());
            item.x = px, item.y = py, item.w = pw, item.h = ph;
            out_.paths.push_back(p);
            out_.items.push_back(item);
        };
        auto triangle = [&](float cx, float cy, float size) {
            fill({DisplayPath::Move, DisplayPath::Line, DisplayPath::Line, DisplayPath::Close},
                 {cx - size * 0.4f, cy - size * 0.5f, cx + size * 0.5f, cy, cx - size * 0.4f, cy + size * 0.5f}, cx - size * 0.5f, cy - size * 0.5f,
                 size, size);
        };
        if (video && !state.ready) {
            triangle(x + w / 2, y + h / 2, 22);
            return;
        }
        if (!state.show)
            return;
        const MediaControlsLayout c = mediaControlsLayout(x, y, w, h, video);
        if (c.bar.w < 60)
            return;
        auto rect = [&](const Rect& r, RGBA color, float radius) {
            DisplayItem item;
            item.kind = DisplayItem::Kind::Rect;
            item.x = r.x, item.y = r.y, item.w = r.w, item.h = r.h;
            item.color = color;
            for (float& v : item.radii)
                v = radius;
            out_.items.push_back(item);
        };
        rect(c.bar, video ? RGBA{30, 30, 30, 190} : RGBA{0, 0, 0, 102}, 8);
        const float cy = c.bar.y + c.bar.h / 2;
        const float bx = c.button.x + c.button.w / 2;
        if (state.paused) {
            triangle(bx, cy, 12);
        } else {
            rect(Rect{bx - 5, cy - 6, 3.5f, 12}, white, 0);
            rect(Rect{bx + 1.5f, cy - 6, 3.5f, 12}, white, 0);
        }
        // The times: mm:ss, with the hours when the file has some.
        auto clock = [](double seconds, bool hours) {
            const long t = std::isfinite(seconds) && seconds > 0 ? long(seconds) : 0;
            char text[32];
            if (hours)
                std::snprintf(text, sizeof text, "%ld:%02ld:%02ld", t / 3600, t / 60 % 60, t % 60);
            else
                std::snprintf(text, sizeof text, "%02ld:%02ld", t / 60, t % 60);
            return std::string(text);
        };
        const bool hours = std::isfinite(state.duration) && state.duration >= 3600;
        platform::FontDescription description;
        description.family = "system-ui";
        description.size = 11;
        if (platform::Font* font = platform_.fonts().font(description)) {
            auto label = [&](const std::string& t, float tx) {
                DisplayItem item;
                item.kind = DisplayItem::Kind::Text;
                item.font = font;
                item.x = tx;
                item.y = cy + 4;
                item.color = white;
                item.textOffset = std::uint32_t(out_.text.size());
                item.textLength = std::uint32_t(t.size());
                out_.text.append(t);
                out_.items.push_back(item);
            };
            label(clock(state.time, hours), c.button.x + c.button.w + 2);
            const std::string left = std::isfinite(state.duration) ? "-" + clock(std::max(0.0, state.duration - state.time), hours) : std::string("Live");
            label(left, c.bar.x + c.bar.w - 8 - (c.fullscreen.w > 0 ? 30 : 0) - font->measure(left));
        }
        if (c.fullscreen.w > 0) {
            // Four corners.
            const float fx = c.fullscreen.x + c.fullscreen.w / 2, fy = cy, s = 6, t = 1.5f, l = 4;
            for (const float dx : {-1.f, 1.f})
                for (const float dy : {-1.f, 1.f}) {
                    const float x0 = dx < 0 ? fx - s : fx + s - l, y0 = dy < 0 ? fy - s : fy + s - t;
                    rect(Rect{x0, y0, l, t}, white, 0);
                    rect(Rect{dx < 0 ? fx - s : fx + s - t, dy < 0 ? fy - s : fy + s - l, t, l}, white, 0);
                }
        }
        if (c.track.w > 8) {
            const float at = std::isfinite(state.duration) && state.duration > 0 ? float(std::clamp(state.time / state.duration, 0.0, 1.0)) : 0;
            rect(Rect{c.track.x, cy - 1.5f, c.track.w, 3}, RGBA{255, 255, 255, 90}, 1.5f);
            rect(Rect{c.track.x, cy - 1.5f, c.track.w * at, 3}, white, 1.5f);
            rect(Rect{c.track.x + c.track.w * at - 4.5f, cy - 4.5f, 9, 9}, white, 4.5f);
        }
    }

    /// The list of a frame's page in the content box x, y, w, h: its items, with their text, images, gradients and
    /// paths moved into this list.
    void frameList(const DisplayList& list, float x, float y, float w, float h)
    {
        DisplayItem clip;
        clip.kind = DisplayItem::Kind::Clip;
        clip.x = x;
        clip.y = y;
        clip.w = w;
        clip.h = h;
        out_.items.push_back(clip);
        DisplayItem move;
        move.kind = DisplayItem::Kind::Transform;
        move.m[4] = x;
        move.m[5] = y;
        out_.items.push_back(move);
        if (list.background.a) {
            DisplayItem fill;
            fill.w = w;
            fill.h = h;
            fill.color = list.background;
            out_.items.push_back(fill);
        }
        const auto text = std::uint32_t(out_.text.size()), images = std::uint32_t(out_.images.size()),
                   gradients = std::uint32_t(out_.gradients.size()), paths = std::uint32_t(out_.paths.size()),
                   filters = std::uint32_t(out_.filters.size()),
                   verbs = std::uint32_t(out_.pathVerbs.size()), points = std::uint32_t(out_.pathPoints.size());
        out_.text += list.text;
        out_.images.insert(out_.images.end(), list.images.begin(), list.images.end());
        out_.gradients.insert(out_.gradients.end(), list.gradients.begin(), list.gradients.end());
        out_.filters.insert(out_.filters.end(), list.filters.begin(), list.filters.end());
        out_.pathVerbs.insert(out_.pathVerbs.end(), list.pathVerbs.begin(), list.pathVerbs.end());
        out_.pathPoints.insert(out_.pathPoints.end(), list.pathPoints.begin(), list.pathPoints.end());
        for (DisplayPath p : list.paths) {
            p.verbBegin += verbs;
            p.pointBegin += points;
            if (p.fillGradient >= 0)
                p.fillGradient += std::int32_t(gradients);
            out_.paths.push_back(p);
        }
        for (DisplayItem item : list.items) {
            if (item.kind == DisplayItem::Kind::Text)
                item.textOffset += text;
            else if (item.kind == DisplayItem::Kind::Image)
                item.index += images;
            else if (item.kind == DisplayItem::Kind::Gradient)
                item.index += gradients;
#if WEBKIT_WITH_FILTERS
            else if (item.kind == DisplayItem::Kind::Backdrop)
                item.index += filters;
#endif
            else if (item.kind == DisplayItem::Kind::Filter)
                item.index += filters;
            else if (item.kind == DisplayItem::Kind::Path || item.kind == DisplayItem::Kind::ClipPath)
                item.index += paths;
            out_.items.push_back(item);
        }
        DisplayItem restore;
        restore.kind = DisplayItem::Kind::Restore;
        out_.items.push_back(restore);
        out_.items.push_back(restore);
    }

    void caret(LayoutBox* b, float bx, float by)
    {
        if (b->control != Control::TextField && b->control != Control::TextArea)
            return;
        const ElementRare* r = b->element->rareIfExists();
        const std::uint32_t caret = r ? r->caret : 0;
        float x = bx + b->contentX(), y = by + b->contentY();
        float h = b->style->fontSize * 1.2f;
        for (LayoutBox* t = b->first; t; t = t->next) {
            if (t->kind != BoxKind::Text)
                continue;
            if (t->placeholder) {
                if (t->fragmentCount) {
                    x = bx + t->fragments[0].x;
                    y = by + t->fragments[0].y;
                    h = t->fragments[0].h;
                }
                break;
            }
            platform::Font* font = fontFor(*t->style, platform_);
            for (std::uint32_t i = 0; i < t->fragmentCount && font; ++i) {
                const Fragment& f = t->fragments[i];
                x = bx + f.x;
                y = by + f.y;
                h = f.h;
                if (caret <= f.start + f.length) {
                    const std::uint32_t n = caret > f.start ? caret - f.start : 0;
                    x += measureText(*font, std::string_view(t->text + f.start, n), *t->style);
                    break;
                }
                x += f.w;
            }
        }
        DisplayItem item;
        item.kind = DisplayItem::Kind::Rect;
        item.x = x;
        item.y = y;
        item.w = 1;
        item.h = h;
        item.color = rgba(b->style->color);
        out_.items.push_back(item);
    }

    platform::Platform& platform_;
    const PaintOptions& options_;
    DisplayList& out_;
#if WEBKIT_WITH_TRANSFORMS_3D
    Space* space_ = nullptr;  ///< of the box around, when it keeps the 3D of its children
#endif
    std::vector<Deferred>* deferred_ = nullptr;
    std::vector<Bar>* bars_ = nullptr;  // the scroll bars of the boxes in the flow of the context being painted
    std::size_t order_ = 0;
    bool inFlat_ = false;  // painting the flow of a flat context
    struct Clip
    {
        const LayoutBox* box;
        DisplayItem item;
    };
    std::vector<Clip> clips_;            // the overflow clips around the box being painted, outermost first
    std::size_t clipBase_ = 0;           // clips_ from here are in the flow of the context being painted
    std::vector<DisplayItem> clipPool_;  // the clips of Deferred entries
    const ComputedStyle* canvasStyle_ = nullptr;
    const LayoutBox* canvasOwner_ = nullptr;
};

}  // namespace

ScrollThumbs scrollThumbs(float w, float h, float contentW, float contentH, float scrollX, float scrollY, bool barX, bool barY)
{
    constexpr float kThickness = 7, kMinLength = 24, kMargin = ScrollThumbs::kMargin;
    barX = barX && contentW > w + 0.5f;
    barY = barY && contentH > h + 0.5f;
    // (Where both bars are, each track ends before the other bar.)
    const float corner = barX && barY ? kThickness + kMargin : 0;
    ScrollThumbs t;
    if (barY) {
        const float track = h - 2 * kMargin - corner;
        const float length = std::min(track, std::max(kMinLength, track * h / contentH));
        t.travelY = track - length;
        t.vertical = Rect{w - kMargin - kThickness, kMargin + t.travelY * std::clamp(scrollY / (contentH - h), 0.f, 1.f), kThickness, length};
    }
    if (barX) {
        const float track = w - 2 * kMargin - corner;
        const float length = std::min(track, std::max(kMinLength, track * w / contentW));
        t.travelX = track - length;
        t.horizontal = Rect{kMargin + t.travelX * std::clamp(scrollX / (contentW - w), 0.f, 1.f), h - kMargin - kThickness, length, kThickness};
    }
    return t;
}

ScrollThumbs roomScrollbars(float w, float h, float barW, float barH, float contentW, float contentH, float scrollX, float scrollY,
                            bool system)
{
    // (The thumb of the system: 2 px from the ends of its bar, a quarter of the bar's width from each side.)
    const float end = system ? 2 : 0;
    ScrollThumbs t;
    if (barW > 0) {
        t.trackV = Rect{w, 0, barW, h};
        const float track = h - 2 * end, side = system ? std::round(barW / 4) : 0;
        if (contentH > h + 0.5f && track > 0) {
            const float length = std::min(track, std::max(system ? 24 : barW, track * h / contentH));
            t.travelY = track - length;
            t.startY = end;
            t.vertical = Rect{w + side, end + t.travelY * std::clamp(scrollY / (contentH - h), 0.f, 1.f), barW - 2 * side, length};
        }
    }
    if (barH > 0) {
        t.trackH = Rect{0, h, w, barH};
        const float track = w - 2 * end, side = system ? std::round(barH / 4) : 0;
        if (contentW > w + 0.5f && track > 0) {
            const float length = std::min(track, std::max(system ? 24 : barH, track * w / contentW));
            t.travelX = track - length;
            t.startX = end;
            t.horizontal = Rect{end + t.travelX * std::clamp(scrollX / (contentW - w), 0.f, 1.f), h + side, length, barH - 2 * side};
        }
    }
    if (barW > 0 && barH > 0)
        t.corner = Rect{w, h, barW, barH};
    return t;
}

MediaControlsLayout mediaControlsLayout(float x, float y, float w, float h, bool video)
{
    MediaControlsLayout c;
    // In a video: a bar of 31 px at the bottom, 6 px from the edges. An audio element is the bar.
    const float inset = video ? 6 : 0;
    const float height = std::min(31.f, h);
    c.bar = Rect{x + inset, y + h - inset - height, std::max(0.f, w - 2 * inset), height};
    c.button = Rect{c.bar.x + 6, c.bar.y, 30, height};
    const float times = 46;  // (the room of each time)
    c.track = Rect{c.button.x + c.button.w + times, c.bar.y, std::max(0.f, c.bar.w - 36 - 2 * times - 10), height};
    if (video && c.bar.w >= 220) {
        c.fullscreen = Rect{c.bar.x + c.bar.w - 32, c.bar.y, 26, height};
        c.track.w = std::max(0.f, c.track.w - 30);
    }
    return c;
}

ScrollThumbs scrollThumbs(const LayoutBox& b)
{
    if (b.style->scrollbarsNone)
        return ScrollThumbs{};
    auto bar = [](Overflow o) { return o == Overflow::Auto || o == Overflow::Scroll; };
    float sx = 0, sy = 0;
    if (const ElementRare* r = b.element ? b.element->rareIfExists() : nullptr) {
        sx = r->scrollLeft;
        sy = r->scrollTop;
    }
    // (A styled bar that has no room draws nothing.)
    const bool styled = b.style->scrollbarWidth >= 0;
    ScrollThumbs t = styled || b.barRight > 0 || b.barBottom > 0
                         ? roomScrollbars(b.portWidth(), b.portHeight(), b.barRight, b.barBottom, b.scrollWidth, b.scrollHeight, sx, sy, !styled)
                         : scrollThumbs(b.portWidth(), b.portHeight(), b.scrollWidth, b.scrollHeight, sx, sy, bar(b.style->overflowX),
                                        bar(b.style->overflowY));
    for (Rect* r : {&t.vertical, &t.horizontal, &t.trackV, &t.trackH, &t.corner}) {
        r->x += b.border[3];
        r->y += b.border[0];
    }
    return t;
}

namespace {

struct CullRect
{
    float l, t, r, b;
    bool empty() const { return !(l < r && t < b); }
};

CullRect intersect(const CullRect& a, const CullRect& b)
{
    return CullRect{std::max(a.l, b.l), std::max(a.t, b.t), std::min(a.r, b.r), std::min(a.b, b.b)};
}

/// The box around the rectangle after the matrix m (x' = m0 x + m2 y + m4, y' = m1 x + m3 y + m5).
CullRect mapRect(const float m[6], const CullRect& r)
{
    CullRect out{1e30f, 1e30f, -1e30f, -1e30f};
    for (const float x : {r.l, r.r})
        for (const float y : {r.t, r.b}) {
            const float px = m[0] * x + m[2] * y + m[4], py = m[1] * x + m[3] * y + m[5];
            out.l = std::min(out.l, px), out.t = std::min(out.t, py), out.r = std::max(out.r, px), out.b = std::max(out.b, py);
        }
    return out;
}

/// Where the item can draw, in its own coordinates: not smaller than the drawing (text has no known width).
CullRect drawBounds(const DisplayList& list, const DisplayItem& it)
{
    CullRect r{it.x, it.y, it.x + it.w, it.y + it.h};
    switch (it.kind) {
    case DisplayItem::Kind::Text: {
        const float size = it.font ? it.font->description.size : 16;
        return CullRect{-1e9f, it.y - 3 * size - 4, 1e9f, it.y + 2 * size + 4};
    }
    case DisplayItem::Kind::Shadow: {
        if (it.inset)
            return r;
        const float grow = std::max(0.f, it.spread) + 3 * it.blur + 1;
        return CullRect{r.l + it.dx - grow, r.t + it.dy - grow, r.r + it.dx + grow, r.b + it.dy + grow};
    }
    case DisplayItem::Kind::Line: return CullRect{r.l - 4, r.t - 2 * it.h - 4, r.r + 4, r.b + 2 * it.h + 4};
    case DisplayItem::Kind::Path: {
        const float grow = it.index < list.paths.size() && list.paths[it.index].stroke.a ? 6 * list.paths[it.index].strokeWidth + 2 : 1;
        return CullRect{r.l - grow, r.t - grow, r.r + grow, r.b + grow};
    }
    default: return CullRect{r.l - 1, r.t - 1, r.r + 1, r.b + 1};
    }
}

/// Where the item can draw, in its own coordinates, as near to the drawing as the engine knows it.
CullRect damageBounds(const DisplayList& list, const DisplayItem& it)
{
    if (it.kind != DisplayItem::Kind::Text || !it.font)
        return drawBounds(list, it);
    const float size = it.font->description.size;
    const std::string_view text = list.textOf(it);
    float width = it.font->measure(text);
    width += std::max(0.f, it.letterSpacing) * float(text.size()) + std::max(0.f, it.wordSpacing) * float(std::count(text.begin(), text.end(), ' '));
    // (A glyph can go outside the line box of its font: an italic, a swash, a mark of a fallback font.)
    const platform::FontMetrics& f = it.font->metrics;
    return CullRect{it.x - size - 2, it.y - std::max(f.ascent, size) - size - 2, it.x + width + size + 2,
                    it.y + std::max(f.descent, size / 3) + size + 2};
}

}  // namespace

namespace {

#if WEBKIT_WITH_TRANSFORMS_3D
/// Where the content of a Transform with a perspective shows, in the coordinates around it.
CullRect shownRect(const DisplayItem& it)
{
    PlaneBounds part, shown;
    if (!perspectiveBounds(it, PlaneBounds{it.x, it.y, it.x + it.w, it.y + it.h}, part, shown))
        return CullRect{0, 0, 0, 0};
    return CullRect{shown.l - 1, shown.t - 1, shown.r + 1, shown.b + 1};
}
#endif

/// The cull pass over `items` in place, for the part `area` of the viewport of `list`.
void cullItems(const DisplayList& list, std::vector<DisplayItem>& items, const CullRect& area)
{
    struct Group
    {
        std::size_t opener;  // in the output
        CullRect clip;       // the state before the group, in the coordinates of the viewport
        float m[6];
        CullRect bounds;     // of what the group draws, in the coordinates of the viewport
        bool draws;
    };
    std::vector<Group> groups;
#if WEBKIT_WITH_TRANSFORMS_3D
    int measured = 0;  // the groups with a perspective around the item: the bounds of what they draw count
#endif
    CullRect clip = area;
    float m[6] = {1, 0, 0, 1, 0, 0};
    CullRect bounds{1e30f, 1e30f, -1e30f, -1e30f};
    bool draws = false;
    std::size_t out = 0;
    const std::size_t count = items.size();
    auto keep = [&](std::size_t i) {
        if (out != i)
            items[out] = items[i];
        ++out;
    };
    auto drew = [&](const CullRect& where) {
        draws = true;
        bounds = CullRect{std::min(bounds.l, where.l), std::min(bounds.t, where.t), std::max(bounds.r, where.r), std::max(bounds.b, where.b)};
    };
    for (std::size_t i = 0; i < count; ++i) {
        const DisplayItem it = items[i];
        switch (it.kind) {
        case DisplayItem::Kind::Clip:
        case DisplayItem::Kind::ClipPath:
        case DisplayItem::Kind::Opacity:
        case DisplayItem::Kind::Transform:
        case DisplayItem::Kind::Filter:
        case DisplayItem::Kind::Mask: {
            Group g{out, clip, {m[0], m[1], m[2], m[3], m[4], m[5]}, bounds, draws};
            CullRect inner = clip;
            if (it.kind == DisplayItem::Kind::Clip || it.kind == DisplayItem::Kind::Filter || (it.kind == DisplayItem::Kind::Mask && it.w > 0))
                inner = intersect(clip, mapRect(m, CullRect{it.x, it.y, it.x + it.w, it.y + it.h}));
            const bool hidden = inner.empty() || (it.kind == DisplayItem::Kind::Opacity && it.alpha <= 0);
            if (hidden) {
                // Nothing in the group shows: to after its Restore.
                std::size_t depth = 1;
                while (depth > 0 && ++i < count) {
                    const DisplayItem::Kind k = items[i].kind;
                    if (k == DisplayItem::Kind::Restore)
                        --depth;
                    else if (k == DisplayItem::Kind::Clip || k == DisplayItem::Kind::ClipPath || k == DisplayItem::Kind::Opacity ||
                             k == DisplayItem::Kind::Transform || k == DisplayItem::Kind::Mask || k == DisplayItem::Kind::Filter)
                        ++depth;
                }
                break;
            }
            groups.push_back(g);
            keep(i);
            // (A filter can move what is outside the view into it: all of the group stays.)
            clip = it.kind == DisplayItem::Kind::Filter ? CullRect{-1e30f, -1e30f, 1e30f, 1e30f} : inner;
            bounds = CullRect{1e30f, 1e30f, -1e30f, -1e30f};
            draws = false;
#if WEBKIT_WITH_TRANSFORMS_3D
            if (it.kind == DisplayItem::Kind::Transform && it.hasPerspective()) {
                // (All of the group stays, in its own coordinates; the Restore measures it.)
                const float n[6] = {1, 0, 0, 1, 0, 0};
                std::copy(n, n + 6, m);
                clip = CullRect{-1e30f, -1e30f, 1e30f, 1e30f};
                ++measured;
            } else
#endif
            if (it.kind == DisplayItem::Kind::Transform) {
                const float n[6] = {m[0] * it.m[0] + m[2] * it.m[1], m[1] * it.m[0] + m[3] * it.m[1], m[0] * it.m[2] + m[2] * it.m[3],
                                    m[1] * it.m[2] + m[3] * it.m[3], m[0] * it.m[4] + m[2] * it.m[5] + m[4],
                                    m[1] * it.m[4] + m[3] * it.m[5] + m[5]};
                std::copy(n, n + 6, m);
            } else if (it.kind == DisplayItem::Kind::Mask) {
                // The items that draw the mask stay as they are.
                for (std::size_t k = std::min<std::size_t>(it.index, count - i - 1); k > 0; --k)
                    keep(++i);
            }
            break;
        }
        case DisplayItem::Kind::Restore: {
            if (groups.empty()) {
                keep(i);
                break;
            }
            const Group g = groups.back();
            groups.pop_back();
#if WEBKIT_WITH_TRANSFORMS_3D
            if (items[g.opener].kind == DisplayItem::Kind::Transform && items[g.opener].hasPerspective())
                --measured;
#endif
            if (!draws) {
                out = g.opener;  // (the group draws nothing: it goes)
            } else {
                DisplayItem& opener = items[g.opener];
                const bool ownArea = opener.kind == DisplayItem::Kind::Filter && opener.tiled;
                if (opener.kind == DisplayItem::Kind::Opacity || ownArea) {
                    // The bounds of the layer, in the coordinates at the Opacity item.
                    const float det = g.m[0] * g.m[3] - g.m[1] * g.m[2];
                    opener.w = opener.h = 0;
                    if (std::abs(det) > 1e-6f) {
                        const float inv[6] = {g.m[3] / det, -g.m[1] / det, -g.m[2] / det, g.m[0] / det,
                                              (g.m[2] * g.m[5] - g.m[3] * g.m[4]) / det, (g.m[1] * g.m[4] - g.m[0] * g.m[5]) / det};
                        const CullRect local = mapRect(inv, bounds);
                        opener.x = std::floor(local.l);
                        opener.y = std::floor(local.t);
                        opener.w = std::ceil(local.r) - opener.x;
                        opener.h = std::ceil(local.b) - opener.y;
                        if (ownArea) {
                            const float reach = std::ceil(opener.spread);
                            opener.x -= reach, opener.y -= reach;
                            opener.w += 2 * reach, opener.h += 2 * reach;
                        }
                    }
                }
                keep(i);
            }
            CullRect inner = bounds;
            const bool innerDraws = draws;
            clip = g.clip;
            std::copy(g.m, g.m + 6, m);
            if (innerDraws && items[g.opener].kind == DisplayItem::Kind::Filter) {
                // (What a filter shows is in its area.)
                const DisplayItem& f = items[g.opener];
                inner = intersect(clip, mapRect(m, CullRect{f.x, f.y, f.x + f.w, f.y + f.h}));
            }
#if WEBKIT_WITH_TRANSFORMS_3D
            if (DisplayItem& it = items[g.opener]; innerDraws && it.kind == DisplayItem::Kind::Transform && it.hasPerspective()) {
                it.x = std::floor(inner.l), it.y = std::floor(inner.t);
                it.w = std::ceil(inner.r) - it.x, it.h = std::ceil(inner.b) - it.y;
                inner = intersect(clip, mapRect(m, shownRect(it)));
                if (inner.empty()) {
                    out = g.opener;
                    bounds = g.bounds;
                    draws = g.draws;
                    break;
                }
            }
#endif
            bounds = g.bounds;
            draws = g.draws;
            if (innerDraws)
                drew(inner);
            break;
        }
        default: {
#if WEBKIT_WITH_TRANSFORMS_3D
            const CullRect where = intersect(clip, mapRect(m, measured ? damageBounds(list, it) : drawBounds(list, it)));
#else
            const CullRect where = intersect(clip, mapRect(m, drawBounds(list, it)));
#endif
            if (where.empty())
                break;
            keep(i);
            drew(where);
            break;
        }
        }
    }
    items.resize(out);
}

// ------------------------------------------------------------------------------------------------ damage ---

std::uint64_t mix(std::uint64_t h, std::uint64_t v)
{
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

std::uint64_t bits(float f)
{
    std::uint32_t u;
    std::memcpy(&u, &f, sizeof u);
    return u;
}

std::uint64_t bits(RGBA c) { return std::uint64_t(c.r) | std::uint64_t(c.g) << 8 | std::uint64_t(c.b) << 16 | std::uint64_t(c.a) << 24; }

/// A position in 64ths of a px: two paints of one box at other scroll offsets round to the same number.
std::uint64_t quantum(float v) { return std::uint64_t(std::llround(double(v) * 64)); }

std::uint64_t mixBytes(std::uint64_t h, const char* p, std::size_t n)
{
    for (; n >= 8; p += 8, n -= 8) {
        std::uint64_t v;
        std::memcpy(&v, p, 8);
        h = mix(h, v);
    }
    std::uint64_t v = n;
    std::memcpy(&v, p, n);  // (n < 8: the top byte keeps the count)
    return mix(h, v);
}

std::uint64_t gradientKey(std::uint64_t h, const DisplayList& list, std::uint32_t index)
{
    if (index >= list.gradients.size())
        return mix(h, 0xBAD);
    const DisplayGradient& g = list.gradients[index];
    h = mix(h, std::uint64_t(g.radial) | std::uint64_t(g.conic) << 1 | std::uint64_t(g.repeating) << 2 | std::uint64_t(g.count) << 8);
    h = mix(h, bits(g.angle) | bits(g.cx) << 32);
    h = mix(h, bits(g.cy) | bits(g.rx) << 32);
    h = mix(h, bits(g.ry));
    for (int i = 0; i < g.count && i < 10; ++i)
        h = mix(h, bits(g.colors[i]) | bits(g.stops[i]) << 32);
    return h;
}

/// The path, with its points as distances from (anchorX, anchorY); null: from its first point.
std::uint64_t pathKey(std::uint64_t h, const DisplayList& list, std::uint32_t index, const float* anchor)
{
    if (index >= list.paths.size())
        return mix(h, 0xBAD);
    const DisplayPath& p = list.paths[index];
    h = mix(h, bits(p.fill) | bits(p.stroke) << 32);
    h = mix(h, bits(p.strokeWidth) | std::uint64_t(p.evenOdd) << 32 | std::uint64_t(p.lineCap) << 40 | std::uint64_t(p.lineJoin) << 48 |
                   std::uint64_t(p.dashCount) << 56);
    for (int i = 0; i < p.dashCount && i < 6; ++i)
        h = mix(h, bits(p.dashes[i]));
    h = mix(h, bits(p.dashOffset));
    if (p.fillGradient >= 0)
        h = gradientKey(h, list, std::uint32_t(p.fillGradient));
    if (std::size_t(p.verbBegin) + p.verbCount > list.pathVerbs.size())
        return mix(h, 0xBAD);
    h = mixBytes(h, reinterpret_cast<const char*>(list.pathVerbs.data()) + p.verbBegin, p.verbCount);
    std::size_t points = 0;
    for (std::uint32_t i = 0; i < p.verbCount; ++i) {
        const std::uint8_t v = list.pathVerbs[p.verbBegin + i];
        points += v == DisplayPath::Cubic ? 3 : v == DisplayPath::Close ? 0 : 1;
    }
    if (points == 0 || p.pointBegin + points * 2 > list.pathPoints.size())
        return h;
    const float* pt = &list.pathPoints[p.pointBegin];
    const float ax = anchor ? anchor[0] : pt[0], ay = anchor ? anchor[1] : pt[1];
    for (std::size_t i = 0; i < points; ++i)
        h = mix(h, quantum(pt[2 * i] - ax) ^ quantum(pt[2 * i + 1] - ay) << 32);
    return h;
}

/// What the item draws and where: its place is that of its origin on the view after `m`, moved by (moveX, moveY).
std::uint64_t itemKey(const DisplayList& list, const DisplayItem& it, const float m[6], float moveX, float moveY)
{
    std::uint64_t h = mix(0x51ED270B, std::uint64_t(it.kind));
    if (it.kind == DisplayItem::Kind::Restore)
        return h;
    if (it.kind == DisplayItem::Kind::Opacity)
        return mix(h, bits(it.alpha) | std::uint64_t(it.composite) << 32);  // (its rectangle is a hint from the cull pass)
    h = mix(h, bits(m[0]) | bits(m[1]) << 32);
    h = mix(h, bits(m[2]) | bits(m[3]) << 32);
#if WEBKIT_WITH_TRANSFORMS_3D
    if (it.kind == DisplayItem::Kind::Transform && it.hasPerspective()) {
        for (const float v : it.m)
            h = mix(h, bits(v));
        for (const float v : it.p)
            h = mix(h, bits(v));
        return mix(h, quantum(m[4] + moveX) ^ quantum(m[5] + moveY) << 32);
    }
#endif
    if (it.kind == DisplayItem::Kind::Transform)
        return h;  // (the items inside have the place)
    float ox = it.x, oy = it.y;
    if (it.kind == DisplayItem::Kind::ClipPath) {
        // (The place of a clip path is that of its first point.)
        if (it.index >= list.paths.size() || list.paths[it.index].pointBegin + 2 > list.pathPoints.size())
            return mix(h, 0xBAD);
        ox = list.pathPoints[list.paths[it.index].pointBegin];
        oy = list.pathPoints[list.paths[it.index].pointBegin + 1];
    }
    h = mix(h, quantum(m[0] * ox + m[2] * oy + m[4] + moveX));
    h = mix(h, quantum(m[1] * ox + m[3] * oy + m[5] + moveY));
    if (it.kind == DisplayItem::Kind::ClipPath)
        return pathKey(h, list, it.index, nullptr);
    h = mix(h, bits(it.w) | bits(it.h) << 32);
    h = mix(h, bits(it.radii[0]) | bits(it.radii[1]) << 32);
    h = mix(h, bits(it.radii[2]) | bits(it.radii[3]) << 32);
    switch (it.kind) {
    case DisplayItem::Kind::Rect: return mix(h, bits(it.color));
    case DisplayItem::Kind::Border:
        for (int i = 0; i < 4; ++i)
            h = mix(h, bits(it.widths[i]) | bits(it.colors[i]) << 32), h = mix(h, std::uint64_t(it.styles[i]));
        return h;
    case DisplayItem::Kind::Text:
        h = mix(h, reinterpret_cast<std::uintptr_t>(it.font));
        h = mix(h, bits(it.color) | std::uint64_t(it.smooth) << 32);
        h = mix(h, bits(it.letterSpacing) | bits(it.wordSpacing) << 32);
        if (std::size_t(it.textOffset) + it.textLength > list.text.size())
            return mix(h, 0xBAD);
        return mixBytes(h, list.text.data() + it.textOffset, it.textLength);
    case DisplayItem::Kind::Image:
        h = mix(h, it.index < list.images.size() ? reinterpret_cast<std::uintptr_t>(list.images[it.index].get()) : 0xBAD);
        if (it.tiled) {
            h = mix(h, bits(it.tileW) | bits(it.tileH) << 32);
            h = mix(h, quantum(it.originX - it.x) ^ quantum(it.originY - it.y) << 32);
        }
        return h;
    case DisplayItem::Kind::Gradient: return gradientKey(h, list, it.index);
    case DisplayItem::Kind::Shadow:
        h = mix(h, bits(it.color) | std::uint64_t(it.inset) << 32);
        h = mix(h, bits(it.dx) | bits(it.dy) << 32);
        return mix(h, bits(it.blur) | bits(it.spread) << 32);
    case DisplayItem::Kind::Line: return mix(h, bits(it.color) | std::uint64_t(it.lineStyle) << 32);
    case DisplayItem::Kind::Path: {
        const float anchor[2] = {it.x, it.y};
        return pathKey(h, list, it.index, anchor);
    }
    case DisplayItem::Kind::Mask: return mix(h, std::uint64_t(it.inset) | std::uint64_t(it.index) << 8);
#if WEBKIT_WITH_FILTERS
    case DisplayItem::Kind::Backdrop:
#endif
    case DisplayItem::Kind::Filter: {
        if (it.index >= list.filters.size())
            return mix(h, 0xBAD);
        const DisplayFilter& f = list.filters[it.index];
        h = mix(h, std::uint64_t(f.linear) | std::uint64_t(f.primitives.size()) << 8);
        for (const DisplayFilter::Primitive& p : f.primitives) {
            h = mix(h, std::uint64_t(p.type) | std::uint64_t(p.mode) << 8 | std::uint64_t(p.bounded) << 16 | std::uint64_t(bits(p.color)) << 32);
            h = mix(h, std::uint64_t(std::uint32_t(p.in)) | std::uint64_t(std::uint32_t(p.in2)) << 32);
            h = mix(h, std::uint64_t(p.begin) | std::uint64_t(p.count) << 32);
            for (const float v : p.v)
                h = mix(h, bits(v));
            h = mix(h, bits(p.x) | bits(p.y) << 32);
            h = mix(h, bits(p.w) | bits(p.h) << 32);
        }
        for (const float v : f.values)
            h = mix(h, bits(v));
        return h;
    }
    default: return h;
    }
}

struct DamageEntry
{
    std::uint64_t key;
    CullRect where;  // on the view, inside the clip
};

/// The drawing items of the list in order: each with a key of all that decides its pixels (the item, its place, and
/// the groups around it), and with the part of the view it can draw on. (moveX, moveY) moves everything.
void damageEntries(const DisplayList& list, float moveX, float moveY, std::vector<DamageEntry>& out)
{
    struct Group
    {
        CullRect clip;
        float m[6];
        std::uint64_t context;
        bool filtered;
        CullRect area;
    };
    std::vector<Group> groups;
    // In a filter: a change of an item can change all of the area of the filter.
    bool filtered = false;
    CullRect area{0, 0, 0, 0};
    CullRect clip{moveX, moveY, list.width + moveX, list.height + moveY};
    float m[6] = {1, 0, 0, 1, 0, 0};
    std::uint64_t context = 1;
    const std::vector<DisplayItem>& items = list.items;
    const std::size_t count = items.size();
    for (std::size_t i = 0; i < count; ++i) {
        const DisplayItem& it = items[i];
        switch (it.kind) {
        case DisplayItem::Kind::Clip:
        case DisplayItem::Kind::ClipPath:
        case DisplayItem::Kind::Opacity:
        case DisplayItem::Kind::Transform:
        case DisplayItem::Kind::Filter:
        case DisplayItem::Kind::Mask: {
            groups.push_back(Group{clip, {m[0], m[1], m[2], m[3], m[4], m[5]}, context, filtered, area});
            context = mix(context, itemKey(list, it, m, moveX, moveY));
            if (it.kind == DisplayItem::Kind::Clip || it.kind == DisplayItem::Kind::Filter || (it.kind == DisplayItem::Kind::Mask && it.w > 0)) {
                CullRect r = mapRect(m, CullRect{it.x, it.y, it.x + it.w, it.y + it.h});
                clip = intersect(clip, CullRect{r.l + moveX, r.t + moveY, r.r + moveX, r.b + moveY});
            }
            if (it.kind == DisplayItem::Kind::Filter && !filtered) {
                filtered = true;
                area = clip;
            }
#if WEBKIT_WITH_TRANSFORMS_3D
            if (it.kind == DisplayItem::Kind::Transform && it.hasPerspective()) {
                // (As a filter: a change in it can change all that it shows.)
                if (!filtered) {
                    const CullRect r = mapRect(m, shownRect(it));
                    filtered = true;
                    area = intersect(clip, CullRect{r.l + moveX, r.t + moveY, r.r + moveX, r.b + moveY});
                }
                break;
            }
#endif
            if (it.kind == DisplayItem::Kind::Transform) {
                const float n[6] = {m[0] * it.m[0] + m[2] * it.m[1], m[1] * it.m[0] + m[3] * it.m[1], m[0] * it.m[2] + m[2] * it.m[3],
                                    m[1] * it.m[2] + m[3] * it.m[3], m[0] * it.m[4] + m[2] * it.m[5] + m[4],
                                    m[1] * it.m[4] + m[3] * it.m[5] + m[5]};
                std::copy(n, n + 6, m);
            } else if (it.kind == DisplayItem::Kind::Mask) {
                // The items that draw the mask are a part of what the group is.
                for (std::size_t k = std::min<std::size_t>(it.index, count - i - 1); k > 0; --k) {
                    ++i;
                    context = mix(context, itemKey(list, items[i], m, moveX, moveY));
                    if (items[i].kind == DisplayItem::Kind::Transform)
                        for (const float v : items[i].m)
                            context = mix(context, bits(v));  // (the walk does not follow the transforms of a mask)
                }
            }
            break;
        }
        case DisplayItem::Kind::Restore: {
            if (groups.empty())
                break;
            const Group& g = groups.back();
            clip = g.clip;
            std::copy(g.m, g.m + 6, m);
            context = g.context;
            filtered = g.filtered;
            area = g.area;
            groups.pop_back();
            break;
        }
        default: {
            CullRect r = mapRect(m, damageBounds(list, it));
            r = filtered ? area : intersect(clip, CullRect{r.l + moveX, r.t + moveY, r.r + moveX, r.b + moveY});
            if (r.empty())
                break;  // (it draws nothing)
            std::uint64_t key = mix(context, itemKey(list, it, m, moveX, moveY));
#if WEBKIT_WITH_FILTERS
            if (it.kind == DisplayItem::Kind::Backdrop) {
                // It shows what is under it: that is a part of its key.
                const float reach = it.spread * std::max(std::hypot(m[0], m[1]), std::hypot(m[2], m[3])) + 1;
                for (const DamageEntry& under : out)
                    if (!intersect(under.where, CullRect{r.l - reach, r.t - reach, r.r + reach, r.b + reach}).empty())
                        key = mix(key, under.key);
            }
#endif
            out.push_back(DamageEntry{key, r});
            break;
        }
        }
    }
}

}  // namespace

#if WEBKIT_WITH_TRANSFORMS_3D
bool perspectiveBounds(const DisplayItem& it, const PlaneBounds& r, PlaneBounds& part, PlaneBounds& shown)
{
    // The corners, cut at the line where the picture would be 64 times as large.
    const float near = 1 / 64.f, corner[4][2] = {{r.l, r.t}, {r.r, r.t}, {r.r, r.b}, {r.l, r.b}};
    const auto depth = [&](const float* p) { return it.p[0] * p[0] + it.p[1] * p[1] + it.p[2]; };
    part = shown = PlaneBounds{1e30f, 1e30f, -1e30f, -1e30f};
    const auto add = [&](float x, float y) {
        const float p[2] = {x, y}, w = depth(p);
        const float sx = (it.m[0] * x + it.m[2] * y + it.m[4]) / w, sy = (it.m[1] * x + it.m[3] * y + it.m[5]) / w;
        part = PlaneBounds{std::min(part.l, x), std::min(part.t, y), std::max(part.r, x), std::max(part.b, y)};
        shown = PlaneBounds{std::min(shown.l, sx), std::min(shown.t, sy), std::max(shown.r, sx), std::max(shown.b, sy)};
    };
    for (int i = 0; i < 4; ++i) {
        const float *a = corner[i], *b = corner[(i + 1) % 4], wa = depth(a), wb = depth(b);
        if (wa >= near)
            add(a[0], a[1]);
        if ((wa < near) != (wb < near)) {
            // (A little to the side that shows: the division has no 0.)
            const float t = std::clamp((near - wa) / (wb - wa), 0.f, 1.f);
            const float x = a[0] + (b[0] - a[0]) * t, y = a[1] + (b[1] - a[1]) * t, p[2] = {x, y};
            if (depth(p) > near / 2)
                add(x, y);
        }
    }
    return part.l < part.r && part.t < part.b;
}
#endif

void cullDisplayList(DisplayList& list) { cullItems(list, list.items, CullRect{0, 0, list.width, list.height}); }

void displayItemsIn(const DisplayList& list, const DamageRect& area, std::vector<DisplayItem>& out)
{
    out = list.items;
    cullItems(list, out, intersect(CullRect{0, 0, list.width, list.height}, CullRect{area.x, area.y, area.x + area.w, area.y + area.h}));
#if WEBKIT_WITH_FILTERS
    // (What a backdrop-filter in the area shows comes from outside the area too.)
    if (std::any_of(out.begin(), out.end(), [](const DisplayItem& i) { return i.kind == DisplayItem::Kind::Backdrop; }))
        out = list.items;
#endif
}

void addDamage(Damage& damage, DamageRect rect)
{
    if (!(rect.w > 0 && rect.h > 0))
        return;
    std::vector<DamageRect>& rects = damage.rects;
    const auto join = [](const DamageRect& a, const DamageRect& b) {
        const float l = std::min(a.x, b.x), t = std::min(a.y, b.y);
        return DamageRect{l, t, std::max(a.x + a.w, b.x + b.w) - l, std::max(a.y + a.h, b.y + b.h) - t};
    };
    // Rectangles that are 8 px or less apart become one (one more round for each that grew), when the one adds little
    // area: a tall bar and a wide strip that touch at a corner stay two (the scroll bar and the new part of a scroll
    // are not all of the view).
    const auto little = [&](const DamageRect& a, const DamageRect& b) {
        const DamageRect u = join(a, b);
        const float areas = a.w * a.h + b.w * b.h;
        return u.w * u.h - areas <= std::max(1024.f, areas / 4);
    };
    for (bool grew = true; grew;) {
        grew = false;
        for (std::size_t i = 0; i < rects.size(); ++i) {
            const DamageRect& o = rects[i];
            if (rect.x <= o.x + o.w + 8 && o.x <= rect.x + rect.w + 8 && rect.y <= o.y + o.h + 8 && o.y <= rect.y + rect.h + 8 && little(rect, o)) {
                rect = join(rect, o);
                rects.erase(rects.begin() + std::ptrdiff_t(i));
                grew = true;
                break;
            }
        }
    }
    rects.push_back(rect);
    // At most 8: the two that make the smallest new area become one.
    while (rects.size() > 8) {
        std::size_t a = 0, b = 1;
        float least = 1e30f;
        for (std::size_t i = 0; i < rects.size(); ++i)
            for (std::size_t k = i + 1; k < rects.size(); ++k) {
                const DamageRect u = join(rects[i], rects[k]);
                const float more = u.w * u.h - rects[i].w * rects[i].h - rects[k].w * rects[k].h;
                if (more < least)
                    least = more, a = i, b = k;
            }
        const DamageRect u = join(rects[a], rects[b]);
        rects.erase(rects.begin() + std::ptrdiff_t(b));
        rects.erase(rects.begin() + std::ptrdiff_t(a));
        addDamage(damage, u);
    }
}

void diffDisplayLists(const DisplayList& before, const DisplayList& now, float moveX, float moveY, Damage& out)
{
    out = Damage();
    if (before.width != now.width || before.height != now.height || std::memcmp(&before.background, &now.background, sizeof(RGBA)) != 0)
        return;
    if (std::abs(moveX) >= now.width || std::abs(moveY) >= now.height)
        return;
    out.all = false;
    out.scrollX = moveX;
    out.scrollY = moveY;
    const CullRect view{0, 0, now.width, now.height};
    const auto damage = [&](const CullRect& where) {
        // To whole px, with one more for the soft edges.
        const CullRect r = intersect(view, CullRect{std::floor(where.l) - 1, std::floor(where.t) - 1, std::ceil(where.r) + 1, std::ceil(where.b) + 1});
        if (!r.empty())
            addDamage(out, DamageRect{r.l, r.t, r.r - r.l, r.b - r.t});
    };
    // What the moved picture does not have.
    if (moveX > 0)
        damage(CullRect{0, 0, moveX, now.height});
    else if (moveX < 0)
        damage(CullRect{now.width + moveX, 0, now.width, now.height});
    if (moveY > 0)
        damage(CullRect{0, 0, now.width, moveY});
    else if (moveY < 0)
        damage(CullRect{0, now.height + moveY, now.width, now.height});
    std::vector<DamageEntry> old, cur;
    damageEntries(before, moveX, moveY, old);
    damageEntries(now, 0, 0, cur);
    // The entries with the same key, in the same order, drew the same pixels. For each new entry: the next old entry
    // with its key, after the last match. The entries without a partner are the damage.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> index(old.size());
    for (std::size_t i = 0; i < old.size(); ++i)
        index[i] = {old[i].key, std::uint32_t(i)};
    std::sort(index.begin(), index.end());
    std::size_t next = 0;
    for (const DamageEntry& e : cur) {
        if (next < old.size() && old[next].key == e.key) {
            ++next;  // (the usual case: the lists go in step)
            continue;
        }
        const auto found = std::lower_bound(index.begin(), index.end(), std::pair<std::uint64_t, std::uint32_t>{e.key, std::uint32_t(next)});
        if (found == index.end() || found->first != e.key) {
            damage(e.where);
            continue;
        }
        for (; next < found->second; ++next)
            damage(old[next].where);
        ++next;
    }
    for (; next < old.size(); ++next)
        damage(old[next].where);
}

void paintDocument(LayoutBox* root, platform::Platform& platform, const PaintOptions& options, DisplayList& out)
{
    out.clear();
    out.width = options.viewportWidth;
    out.height = options.viewportHeight;
    if (!root)
        return;
    Painter(platform, options, out).paintRoot(root);
}

}  // namespace webkit
