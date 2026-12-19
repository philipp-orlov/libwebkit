// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the URL parser, alone and against a base URL; a result is parsed again from its href.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "base/url.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    // The input: a URL, or "<base>\n<URL>".
    const std::size_t nl = text.find('\n');
    const Url base = Url::parse(nl == std::string_view::npos ? std::string_view("https://example.com/a/b?c#d") : text.substr(0, nl));
    const Url url = Url::parse(nl == std::string_view::npos ? text : text.substr(nl + 1), base.valid ? &base : nullptr);
    if (url.valid) {
        const std::string href = url.href();
        const Url again = Url::parse(href);
        if (!again.valid)
            __builtin_trap();  // the href of a URL is a URL
        (void)url.origin();
    }
    return 0;
}
