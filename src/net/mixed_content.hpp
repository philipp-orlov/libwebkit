// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Mixed content: a request with http (or ws) from a page with https. Pictures and media go to https; all other requests
// do not start. This computer (localhost, 127.x.x.x, ::1) is not mixed content.
#pragma once

#include <string_view>

#include "base/url.hpp"

namespace webkit {

enum class MixedContent { Allow, Upgrade, Block };

/// True for a name or a numeric address of this computer: "localhost", "x.localhost", "127.0.0.1", "[::1]".
inline bool isLoopbackHost(std::string_view host)
{
    constexpr std::string_view suffix = ".localhost";
    if (host == "localhost" || host == "[::1]" || (host.size() > suffix.size() && host.substr(host.size() - suffix.size()) == suffix))
        return true;
    return host.rfind("127.", 0) == 0 && host.find_first_not_of("0123456789.") == std::string_view::npos;
}

/// What the page `page` does with a request for `url`. `destination`: as Sec-Fetch-Dest names it.
inline MixedContent mixedContentFor(const Url& page, const Url& url, std::string_view destination)
{
    if (page.origin().rfind("https://", 0) != 0)  // (also a blob: of a page with https)
        return MixedContent::Allow;
    if ((url.scheme != "http" && url.scheme != "ws") || isLoopbackHost(url.host))
        return MixedContent::Allow;
    return destination == "image" || destination == "audio" || destination == "video" ? MixedContent::Upgrade : MixedContent::Block;
}

}  // namespace webkit
