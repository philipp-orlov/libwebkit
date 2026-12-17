// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The cascade: which declarations apply to an element (the browser's sheet, the page's sheets, the style
// attribute, !important in the order the standard gives), custom properties and var(), and the computed values.
// A style pass computes every element of the document into a fresh arena; the previous pass's arena is then free.
#pragma once

#include <memory>
#include <vector>

#include "css/parser.hpp"
#include "mem/arena.hpp"
#include "style/style.hpp"

namespace webkit {

class Document;
class Element;

struct StyleEnvironment
{
    css::MediaEnvironment media;
    float rootFontSize = 16;
    float minimumFontSize = 0;
};

class StyleResolver
{
public:
    /// `sheets`: the page's sheets in tree order (imports are followed through them).
    StyleResolver(Document& doc, const StyleEnvironment& env, mem::Arena& arena,
                  const std::vector<std::shared_ptr<css::StyleSheet>>& sheets);
    ~StyleResolver();

    /// Compute every element of the document (element->style, beforeStyle, afterStyle).
    void resolveDocument();
    /// Compute one element given its parent's style (null for the root), with its ::before and ::after.
    const ComputedStyle* resolve(Element& element, const ComputedStyle* parent);
    /// The style of text and anonymous boxes in `parent`: the inherited properties, the rest initial.
    ComputedStyle* inheritOnly(const ComputedStyle& parent);

    static const ComputedStyle& initialStyle();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

/// Copy the inherited properties of `parent` into `style` (anonymous boxes of layout).
void inheritStyle(ComputedStyle& style, const ComputedStyle& parent);

/// Is the value valid for the longhand? (Registered with the CSS parser.)
bool validateStyleValue(css::PropertyId id, const css::Token* tokens, std::size_t count);
void registerStyleValidator();

/// The transform as matrix(a, b, c, d, e, f), with percentages of a box of width x height.
std::string transformText(const Transform& transform, float width, float height);

/// getComputedStyle: the value of a property of a computed style, as text.
std::string computedValue(const ComputedStyle& style, std::string_view property);

}  // namespace webkit
