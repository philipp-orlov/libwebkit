// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The cascade: which declarations apply to an element (the browser's sheet, the page's sheets, the style
// attribute, !important in the order the standard gives), custom properties and var(), and the computed values.
// A style pass computes every element of the document into a fresh arena; the previous pass's arena is then free.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "css/parser.hpp"
#include "mem/arena.hpp"
#include "style/style.hpp"

namespace webkit {

class Document;
class Element;
class Node;
namespace platform {
class FontBackend;
}

/// The content-box size of a query container in the last layout.
struct ContainerSize
{
    float width = 0;
    float height = 0;
};
using ContainerSizes = std::unordered_map<const Element*, ContainerSize>;

/// What runs the animations and the transitions of a document: the resolver gives it the new style of each element.
class StyleAnimator
{
public:
    /// The keyframes of one animation name, for one element.
    struct Keyframes
    {
        std::vector<float> offsets;  ///< in order, 0..1
        /// The style of the element with the declarations of the keyframe (an index of `offsets`).
        std::function<const ComputedStyle*(std::size_t)> style;
    };
    using KeyframeSource = std::function<bool(std::string_view name, Keyframes& out)>;

    virtual ~StyleAnimator() = default;
    /// `style`: the new style of the element, without its animations; the animator changes it to the style to show.
    /// `keyframes` is false for a name that no @keyframes rule has.
    virtual void animate(Element& element, ComputedStyle& style, mem::Arena& arena, const KeyframeSource& keyframes) = 0;
};

struct StyleEnvironment
{
    css::MediaEnvironment media;
    float rootFontSize = 16;
    float minimumFontSize = 0;
    /// The sizes that @container rules query; a container that is not here (not laid out yet) meets no query.
    const ContainerSizes* containers = nullptr;
    StyleAnimator* animator = nullptr;
    /// For the ch and ex units (the font of the element); null: they are half of em.
    platform::FontBackend* fonts = nullptr;
};

class StyleResolver
{
public:
    /// `sheets`: the page's sheets in tree order (imports are followed through them).
    StyleResolver(Document& doc, const StyleEnvironment& env, mem::Arena& arena,
                  const std::vector<std::shared_ptr<css::StyleSheet>>& sheets);
    ~StyleResolver();

    /// Compute every element of the document (element->style, beforeStyle, afterStyle). Again with the same resolver:
    /// when no sheet and nothing of the environment changed since. The caller can reset the arena before.
    void resolveDocument();
    /// Compute one element given its parent's style (null for the root), with its ::before and ::after.
    const ComputedStyle* resolve(Element& element, const ComputedStyle* parent);
    /// The style of text and anonymous boxes in `parent`: the inherited properties, the rest initial.
    ComputedStyle* inheritOnly(const ComputedStyle& parent);

    static const ComputedStyle& initialStyle();

    /// The viewport has a new size. True when a style can be different with it (a media query has another result, a
    /// length used a viewport unit): compute all styles again. False: the styles hold, only the layout changes.
    bool viewportChanges(float width, float height);
    /// True when a sheet has @container rules: their result can change with the sizes of the last layout.
    bool usesContainerQueries() const;
    /// True when a selector tests the attribute (any case): a change of it can then change other elements.
    bool testsAttribute(std::string_view name) const;
    /// The element to compute again (resolveSubtree) because a :has() above a change can have another result: the parent
    /// of the highest element that such a :has() can be for. Null: compute the document again. None: the change alters no
    /// :has(). Call them when the tree has the change. (The change itself has its own element to compute again.)
    /// `node` came into `parent` or left it. `states`: a form control in it, the pointer or the focus counts too.
    std::optional<Element*> hasRootOfTree(const Node& node, Node& parent, bool states) const;
    /// The attribute of the element changed; `before`: its old value (null: none).
    std::optional<Element*> hasRootOfAttribute(const Element& element, Atom name, const std::string* before) const;
    /// A state of the element changed that is not in the tree (:checked, :hover...).
    std::optional<Element*> hasRootOfState(const Element& element) const;
    /// What the selectors of the sheets read of the tree around an element.
    enum Structure : std::uint8_t
    {
        ReadsEmpty = 1,     ///< :empty
        ReadsNext = 2,      ///< the combinator +
        ReadsFirst = 4,     ///< :first-child, :only-child
        ReadsLast = 8,      ///< :last-child, :only-child
        ReadsNth = 16,      ///< :nth-child(), :nth-of-type(), :first-of-type, :only-of-type
        ReadsNthLast = 32,  ///< :nth-last-child(), :nth-last-of-type(), :last-of-type, :only-of-type
        ReadsLater = 64,    ///< the combinator ~
    };
    std::uint8_t structure() const;
    /// Can a selector that reads some of `what` match `element`? (A compound that reads it needs a tag, a class or an
    /// id of the element, or needs none.) The styles of the element and of the elements below it can change then.
    bool structureReads(const Element& element, std::uint8_t what) const;
    /// What the compounds read that have a + or a ~ after them in their selector (li:first-child + li, a + b + c): a
    /// new result for an element changes its later siblings then.
    std::uint8_t structureChains() const;
    /// Compute `element` and the elements below it in the flat tree again, after a change in them. The other styles
    /// stay; the old ones stay in the arena too. False when the element is the root: then compute the document again.
    bool resolveSubtree(Element& element);
    /// The shadow trees in `node` (removed from the document) or the shadow tree `node`: forget their rules (their
    /// sheets can change before they are shown again).
    void forgetScopes(Node& node);

    struct Impl;

private:
    /// Compute the elements below `top` in the flat tree; `above` holds the ancestors of `top`.
    void resolveBelow(Element& top, const css::AncestorFilter& above);

    std::unique_ptr<Impl> impl_;
};

/// Copy the inherited properties of `parent` into `style` (anonymous boxes of layout).
void inheritStyle(ComputedStyle& style, const ComputedStyle& parent);
/// True when the boxes of a layout that was made with `before` are right for `now` too: the two styles differ at most
/// in what the painter and the pointer read (colors, backgrounds, shadows, outlines, opacity, decorations, the cursor,
/// the value of a transform). False when in doubt.
bool sameLayout(const ComputedStyle& before, const ComputedStyle& now);

/// Is the value valid for the longhand? (Registered with the CSS parser.)
bool validateStyleValue(css::PropertyId id, const css::Token* tokens, std::size_t count);
void registerStyleValidator();

/// The transform as matrix(a, b, c, d, e, f), with percentages of a box of width x height.
std::string transformText(const Transform& transform, float width, float height);

/// getComputedStyle: the value of a property of a computed style, as text.
std::string computedValue(const ComputedStyle& style, std::string_view property);
/// The names that a computed style has besides the properties the engine reads (their initial values, logical names).
std::vector<std::string_view> computedOnlyNames();
/// A used length, as getComputedStyle writes it: "12.5px".
std::string pxText(float v);
/// transform-origin in px, for a box of this size.
std::string transformOriginText(const ComputedStyle& style, float width, float height);

}  // namespace webkit
