// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Referer header: what a request tells its server about the page that made it. The default is
// strict-origin-when-cross-origin: another origin gets only the origin of the page, and a downgrade from https gets nothing.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include "base/string.hpp"
#include "base/url.hpp"

namespace webkit {

enum class ReferrerPolicy { Default, NoReferrer, SameOrigin, Origin, StrictOrigin };

/// The policy that `text` names (a Referrer-Policy header, the content of <meta name="referrer">, a referrerpolicy
/// attribute). The last known name of a list wins; `fallback` when there is none. The policies that send more than the
/// default ("unsafe-url", "no-referrer-when-downgrade", "origin-when-cross-origin") are the default.
inline ReferrerPolicy parseReferrerPolicy(std::string_view text, ReferrerPolicy fallback)
{
    ReferrerPolicy policy = fallback;
    for (std::size_t at = 0; at <= text.size();) {
        const std::size_t end = std::min(text.find(',', at), text.size());
        const std::string name = asciiLower(trimSpace(text.substr(at, end - at)));
        if (name == "no-referrer")
            policy = ReferrerPolicy::NoReferrer;
        else if (name == "same-origin")
            policy = ReferrerPolicy::SameOrigin;
        else if (name == "origin")
            policy = ReferrerPolicy::Origin;
        else if (name == "strict-origin")
            policy = ReferrerPolicy::StrictOrigin;
        else if (name == "strict-origin-when-cross-origin" || name == "unsafe-url" || name == "no-referrer-when-downgrade" ||
                 name == "origin-when-cross-origin")
            policy = ReferrerPolicy::Default;
        at = end + 1;
    }
    return policy;
}

/// The Referer for a request from the page `from` to `to`; empty for no header.
inline std::string referrerFor(const Url& from, const Url& to, ReferrerPolicy policy = ReferrerPolicy::Default)
{
    if (!from.isHttp() || policy == ReferrerPolicy::NoReferrer)
        return {};  // (about:, data:, file: have no referrer)
    const bool downgrade = from.scheme == "https" && to.scheme != "https";
    const bool sameOrigin = from.origin() == to.origin();
    Url page = from;
    page.username.clear();
    page.password.clear();
    switch (policy) {
    case ReferrerPolicy::SameOrigin: return sameOrigin ? page.withoutFragment() : std::string();
    case ReferrerPolicy::Origin: return from.origin() + "/";
    case ReferrerPolicy::StrictOrigin: return downgrade ? std::string() : from.origin() + "/";
    default: break;
    }
    if (downgrade)
        return {};
    return sameOrigin ? page.withoutFragment() : from.origin() + "/";
}

}  // namespace webkit
