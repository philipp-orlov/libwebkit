// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// querySelector, querySelectorAll, matches, closest and the getElementsBy* searches. A selector that does not parse
// gives false; the bindings turn it into a SyntaxError.
#pragma once

#include <string_view>
#include <vector>

#include "dom/node.hpp"

namespace webkit {

bool querySelector(Node& root, std::string_view selectors, Element*& out);
bool querySelectorAll(Node& root, std::string_view selectors, std::vector<Element*>& out);
bool elementMatches(Element& element, std::string_view selectors, bool& out);
bool closest(Element& element, std::string_view selectors, Element*& out);

/// The descendants of `root` in tree order. "*" matches all names.
void elementsByTagName(Node& root, std::string_view name, std::vector<Element*>& out);
/// `classNames`: space-separated; an element must have all of them.
void elementsByClassName(Node& root, std::string_view classNames, std::vector<Element*>& out);
void elementsByName(Node& root, std::string_view name, std::vector<Element*>& out);

}  // namespace webkit
