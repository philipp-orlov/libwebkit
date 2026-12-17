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
    Slotted,  ///< ::slotted(S): the selector matches the slot, `Selector::slotted` the element in it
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
};

/// Does the selector match the element? The pseudo-element of the selector is not checked.
bool matches(const Selector& selector, const Element& element, const MatchContext& context = {});
bool matchesAny(const SelectorList& list, const Element& element, const MatchContext& context = {});

std::string serializeSelector(const Selector& selector);

}  // namespace webkit::css
