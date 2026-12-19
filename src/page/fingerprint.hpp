// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Strict fingerprint protection (WebViewConfiguration::strictFingerprintProtection): the fonts of the system that a page
// can use are a fixed list that every macOS has, and the canvas pixels that script reads have a pattern of each site.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "webkit/platform.hpp"

namespace webkit {

/// `base` with fonts that only take the fixed list of system fonts, the generic families and the web fonts. It lives as
/// long as the program.
platform::Platform& strictPlatform(platform::Platform& base);

/// The font-family list without the families that are not on the fixed list (the web fonts of `webFont` stay).
std::string commonFontFamilies(std::string_view list, bool (*webFont)(const std::string& lowerName, void* data), void* data);

/// Change the lowest bit of some color values of the RGBA pixels of the rectangle at (`x`, `y`), `width` wide, in a
/// pattern of `site` that stays the same in one run of the program.
void addCanvasNoise(std::uint8_t* rgba, int x, int y, int width, int height, std::string_view site);

}  // namespace webkit
