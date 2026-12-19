// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Content-Security-Policy: the policies of a document and what they allow (stage 1: default-src, script-src, style-src,
// img-src, connect-src, font-src, media-src, frame-src, child-src, worker-src, object-src, base-uri, form-action), the
// source expressions, and who can have a document in a frame (frame-ancestors, and the older X-Frame-Options header).
// Not yet: report-uri, Content-Security-Policy-Report-Only, sandbox, and a check of each redirect.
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

/// The policies of one document. Each policy must allow a thing; a document with no policy allows all.
class PolicyList
{
public:
    /// The value of one Content-Security-Policy header, or the content of <meta http-equiv="Content-Security-Policy">: a
    /// list of policies with commas.
    void add(std::string_view header);
    bool empty() const { return policies_.empty(); }

    /// Can the document load `url` for `directive` ("script-src", "style-src", "img-src", "connect-src", "font-src",
    /// "media-src", "frame-src", "worker-src", "object-src", "base-uri", "form-action")? `self`: the URL of the document.
    /// `nonce`: of the element that asks. `fromScript`: script made the request or the element, not the parser
    /// ('strict-dynamic' allows that). The directive that refuses it, as the policy has it; empty when all allow it.
    std::string checkUrl(std::string_view directive, const Url& url, const Url& self, std::string_view nonce = std::string_view(),
                         bool fromScript = false) const;
    /// Can inline content run or apply? `directive`: "script-src" or "style-src". `element`: the content of a <script> or
    /// a <style> (a nonce or a hash can allow it); false for an attribute (an event handler, style="", a javascript: URL).
    std::string checkInline(std::string_view directive, bool element, std::string_view nonce, std::string_view content) const;
    /// Can script compile a string (eval, new Function, a timer with a string)?
    bool allowsEval() const;

private:
    struct Policy
    {
        std::vector<std::pair<std::string, std::vector<std::string>>> directives;  ///< the name in lower case, the sources
        /// The sources that count for `directive`: its own, or those of the directive that it falls back to. Null: none.
        const std::pair<std::string, std::vector<std::string>>* sourcesFor(std::string_view directive, bool element) const;
    };
    std::vector<Policy> policies_;
};

/// Can the response be the document of a frame? `ancestors`: the URLs of the documents above the frame, the parent
/// first. frame-ancestors decides when a policy has it; else X-Frame-Options. The error; empty when the frame can load.
std::string checkFrameAncestors(const ResourceResponse& response, const std::vector<Url>& ancestors);

}  // namespace webkit::csp
