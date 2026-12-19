// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the SVG path data parser (the d attribute, Path2D), and the same bytes as an SVG image file.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <vector>

#include "base/url.hpp"
#include "svg/svg.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::vector<std::uint8_t> verbs;
    std::vector<float> points;
    const std::string text(reinterpret_cast<const char*>(data), size);
    svg::pathData(text, verbs, points);
    static const Url base = Url::parse("https://example.com/image.svg");
    (void)svg::decodeImage(text, base);
    return 0;
}
