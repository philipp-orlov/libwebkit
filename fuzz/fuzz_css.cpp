// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the CSS parser (a style sheet).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "base/url.hpp"
#include "css/parser.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string text(reinterpret_cast<const char*>(data), size);
    static const Url base = Url::parse("https://example.com/style.css");
    static AtomTable atoms;
    (void)css::parseStyleSheet(text, base, atoms);
    return 0;
}
