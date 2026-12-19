// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Content-Security-Policy: the source expressions of a policy, and who can have a document in a frame (the directive
// frame-ancestors, and the older X-Frame-Options header).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "base/url.hpp"
#include "net/loader.hpp"

namespace webkit::csp {

/// Does the source expression allow `url`? `self`: the URL of the document that has the policy. The expressions:
/// 'none', 'self', *, a scheme ("https:"), a host with an optional scheme, port and path ("https://*.example.com:*/dir/").
/// The keywords for inline content ('unsafe-inline', a nonce, a hash) allow no URL.
bool matchesSource(std::string_view source, const Url& url, const Url& self);

/// The sources of the directive `name` in the policy `policy` (the value of one header). False when the policy does not
/// have the directive.
bool directive(std::string_view policy, std::string_view name, std::vector<std::string>& sources);

/// Can the response be the document of a frame? `ancestors`: the URLs of the documents above the frame, the parent
/// first. frame-ancestors decides when a policy has it; else X-Frame-Options. The error; empty when the frame can load.
std::string checkFrameAncestors(const ResourceResponse& response, const std::vector<Url>& ancestors);

}  // namespace webkit::csp
