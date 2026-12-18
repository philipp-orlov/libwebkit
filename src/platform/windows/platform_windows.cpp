// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Windows platform: for now the headless one (fixed font metrics, no
// images, no drawing). A port puts its fonts, image decoder, renderer and run loop here; docs/porting.md says how.

// Performance, when the port is written (docs/porting.md, "Performance", has the measurements from macOS):
// - Opacity items carry the bounds of their content. With Direct2D, give them to PushLayer as contentBounds, with
//   the alpha as the opacity. A layer without bounds blends the full view for each small icon.
// - Keep the shaped text (an IDWriteTextLayout, or the glyph run of IDWriteTextAnalyzer) in a map of each Font, by
//   letter spacing and text, for Font::measure and for the Text items. Give the color as the brush when you draw.
// - Keep each image as an ID2D1Bitmap of the render target (make it again when the target is lost).
// - Draw the display list into the window's render target in WM_PAINT (it holds only the items in the viewport).
//   Platform::render is for snapshots.

#include "webkit/platform.hpp"

namespace webkit::platform {

Platform& defaultPlatform() { return headlessPlatform(); }

}  // namespace webkit::platform
