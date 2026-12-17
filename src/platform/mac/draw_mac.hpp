// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Drawing a display list with Core Graphics: for the view (view_mac.mm) and for snapshots (platform_mac.mm).
#pragma once

#include <CoreGraphics/CoreGraphics.h>

#include "webkit/display_list.hpp"

namespace webkit::platform {

/// Draw `list` into `context`, whose user space is CSS px with y down.
void drawDisplayList(CGContextRef context, const DisplayList& list);

}  // namespace webkit::platform
