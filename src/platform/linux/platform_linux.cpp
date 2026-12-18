// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Linux platform: for now the headless one (fixed font metrics, no
// images, no drawing). A port puts its fonts, image decoder, renderer and run loop here; docs/porting.md says how.

// Performance, when the port is written (docs/porting.md, "Performance", has the measurements from macOS):
// - Opacity items carry the bounds of their content. With Cairo, clip to the bounds before cairo_push_group; with
//   Skia, give them to saveLayerAlphaf. A layer without bounds blends the full view for each small icon.
// - Keep the shaped text (PangoGlyphString, or HarfBuzz glyphs and positions) in a map of each Font, by letter
//   spacing and text, for Font::measure and for the Text items. Set the color when you draw, not in the key.
// - Keep each image as a premultiplied CAIRO_FORMAT_ARGB32 surface, made one time in decodeImage.
// - Draw the display list into the window's surface in the paint event (it holds only the items in the viewport).
//   Platform::render is for snapshots.

#include "webkit/platform.hpp"

namespace webkit::platform {

Platform& defaultPlatform() { return headlessPlatform(); }

}  // namespace webkit::platform
