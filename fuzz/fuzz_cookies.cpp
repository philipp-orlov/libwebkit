// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the cookie parser: Set-Cookie headers into a jar, then the Cookie header for a few URLs.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "base/url.hpp"
#include "net/cookies.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    static const Url urls[] = {Url::parse("https://www.example.com/a/b"), Url::parse("http://example.com/"),
                               Url::parse("https://sub.www.example.com/a"), Url::parse("https://other.org/")};
    CookieJar jar;
    // One header for each line, from the URLs in turn, as a response and as document.cookie.
    std::size_t start = 0, n = 0;
    while (start <= size) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos)
            end = size;
        CookieContext context;
        context.forScript = n % 3 == 2;
        context.topLevelSite = n % 2 ? "example.com" : "other.org";
        jar.set(urls[n % 4], text.substr(start, end - start), context);
        ++n;
        start = end + 1;
    }
    for (const Url& url : urls) {
        CookieContext context;
        context.topLevelSite = "example.com";
        (void)jar.get(url, context);
    }
    return 0;
}
