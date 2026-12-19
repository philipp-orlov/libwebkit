// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Selectors Level 4, the parts pages use: type, class, id, attribute selectors with all their operators, the
// combinators, the structural and state pseudo-classes, :is, :where, :not, :has, and the pseudo-elements ::before,
// ::after, ::marker and ::placeholder. Matching runs right to left.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "base/atom.hpp"
#include "css/tokenizer.hpp"

namespace webkit {
class Element;
class AtomTable;
}

namespace webkit::css {

enum class Match : std::uint8_t
{
    Universal,
    Tag,
    Id,
    Class,
    AttrExists,
    AttrEquals,
    AttrIncludes,   // ~=
    AttrDash,       // |=
    AttrPrefix,     // ^=
    AttrSuffix,     // $=
    AttrSubstring,  // *=
    PseudoClass,
    PseudoElement,
};

enum class Pseudo : std::uint8_t
{
    None,
    Hover,
    Active,
    Focus,
    FocusVisible,
    FocusWithin,
    Visited,
    Link,
    AnyLink,
    Checked,
    Disabled,
    Enabled,
    Required,
    Optional,
    ReadOnly,
    ReadWrite,
    PlaceholderShown,
    Root,
    Empty,
    FirstChild,
    LastChild,
    OnlyChild,
    FirstOfType,
    LastOfType,
    OnlyOfType,
    NthChild,
    NthLastChild,
    NthOfType,
    NthLastOfType,
    Not,
    Is,
    Where,
    Has,
    Target,
    Scope,
    Lang,
    Defined,
    Default,
    Indeterminate,
    Valid,
    Invalid,
    Open,
    PopoverOpen,
    Fullscreen,
    Host,         ///< :host and :host(S): the shadow host, from the rules of its shadow tree
    HostContext,  ///< :host-context(S)
    Never,  ///< a pseudo-class this engine does not know: the selector matches nothing
    // Pseudo-elements.
    Before,
    After,
    Marker,
    Placeholder,
    Selection,
    FirstLine,
    FirstLetter,
    Backdrop,
    Scrollbar,  ///< ::-webkit-scrollbar
    ScrollbarThumb,   ///< ::-webkit-scrollbar-thumb
    ScrollbarTrack,   ///< ::-webkit-scrollbar-track
    ScrollbarCorner,  ///< ::-webkit-scrollbar-corner
    SliderThumb,  ///< ::-webkit-slider-thumb
    SliderTrack,  ///< ::-webkit-slider-runnable-track
    SearchCancel,      ///< ::-webkit-search-cancel-button
    SearchDecoration,  ///< ::-webkit-search-decoration
    SpinButton,        ///< ::-webkit-inner-spin-button
    Slotted,  ///< ::slotted(S): the selector matches the slot, `Selector::slotted` the element in it
    Part,     ///< ::part(names): the selector matches the host, `Selector::parts` the part names of the element
};

enum class Combinator : std::uint8_t
{
    None,
    Descendant,
    Child,
    NextSibling,
    SubsequentSibling,
};

struct Selector;
using SelectorList = std::vector<Selector>;

struct SimpleSelector
{
    Match match = Match::Universal;
    Pseudo pseudo = Pseudo::None;
    bool caseInsensitive = false;
    Atom name;          ///< tag (lower case), class, id, or attribute name
    std::string value;  ///< attribute value, or the argument of :lang()
    int a = 0;          ///< an+b of the :nth-* pseudo-classes
    int b = 0;
    std::shared_ptr<SelectorList> list;  ///< :not, :is, :where, :has, :host, and :nth-child(... of S)
};

struct Compound
{
    std::vector<SimpleSelector> simples;
    Combinator combinator = Combinator::None;  ///< how this compound relates to the one before it (to its left)
};

struct Selector
{
    std::vector<Compound> compounds;  ///< left to right
    std::uint32_t specificity = 0;    ///< ids << 20 | classes << 10 | types
    Pseudo pseudoElement = Pseudo::None;
    std::shared_ptr<SelectorList> slotted;  ///< the argument of ::slotted()
    std::vector<std::string> parts;         ///< the names of ::part()
    /// Ids, classes and tags that ancestors of the subject must have (featureHash), 0 after the last.
    std::uint32_t ancestorHashes[4] = {0, 0, 0, 0};
};

/// The hash of an id ('#'), a class ('.') or a tag ('t'), without case.
std::uint32_t featureHash(char kind, std::string_view name) noexcept;

/// The ids, classes and tags of an element's ancestors, in a Bloom filter: a selector whose ancestor hashes are not
/// all in it cannot match.
struct AncestorFilter
{
    std::uint64_t bits[8] = {0, 0, 0, 0, 0, 0, 0, 0};

    void add(std::uint32_t hash) noexcept
    {
        bits[(hash & 511) >> 6] |= std::uint64_t(1) << (hash & 63);
        bits[((hash >> 9) & 511) >> 6] |= std::uint64_t(1) << ((hash >> 9) & 63);
    }
    bool mayContain(std::uint32_t hash) const noexcept
    {
        return (bits[(hash & 511) >> 6] >> (hash & 63) & 1) && (bits[((hash >> 9) & 511) >> 6] >> ((hash >> 9) & 63) & 1);
    }
    /// Add the id, the classes and the tag of `element`.
    void addElement(const Element& element);
    bool mayMatch(const Selector& selector) const noexcept
    {
        for (std::uint32_t h : selector.ancestorHashes) {
            if (!h)
                return true;
            if (!mayContain(h))
                return false;
        }
        return true;
    }
};

/// Parse a selector list from tokens (whitespace included). False when any selector is invalid (the whole rule is
/// then dropped, as the standard says).
bool parseSelectorList(const Token* tokens, std::size_t count, AtomTable& atoms, SelectorList& out);
bool parseSelectorList(std::string_view text, AtomTable& atoms, SelectorList& out);

/// What matching needs beyond the element: the :scope element, the :target id, and for the rules of a shadow tree,
/// its host (which only :host matches; the walk up the tree goes from the top of the shadow tree to it).
struct MatchContext
{
    const Element* scope = nullptr;
    const Element* host = nullptr;
    Atom target;
    bool visitedLinks = false;
    bool insideHas = false;  ///< the selector is in the argument of a :has()
};

/// Does the selector match the element? The pseudo-element of the selector is not checked.
bool matches(const Selector& selector, const Element& element, const MatchContext& context = {});
bool matchesAny(const SelectorList& list, const Element& element, const MatchContext& context = {});

std::string serializeSelector(const Selector& selector);

}  // namespace webkit::css
