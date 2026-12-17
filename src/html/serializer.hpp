// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The HTML serialization algorithm (innerHTML, outerHTML).
#pragma once

#include <string>

#include "dom/node.hpp"

namespace webkit {

void serializeChildren(const Node& node, std::string& out);
void serializeNode(const Node& node, std::string& out);
std::string innerHtml(const Node& node);
std::string outerHtml(const Node& node);

}  // namespace webkit
