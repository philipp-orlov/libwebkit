// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Drawing a display list with Core Graphics: for the view (view_mac.mm) and for snapshots (platform_mac.mm).
#pragma once

#include <CoreGraphics/CoreGraphics.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit::platform {

/// Draw `list` into `context`, whose user space is CSS px with y down.
void drawDisplayList(CGContextRef context, const DisplayList& list);
/// The same for a part of the list: `items` are from displayItemsIn(list, ...), and the clip of the context is that part.
void drawDisplayItems(CGContextRef context, const DisplayList& list, const std::vector<DisplayItem>& items);

/// An image of the platform from `image`; it takes the reference.
std::shared_ptr<Image> makeImage(CGImageRef image);
/// Video and audio (media_mac.mm): Platform::createMediaPlayer and Platform::canPlayMedia.
std::unique_ptr<MediaPlayer> createMacMediaPlayer(const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers);
std::string canPlayMacMedia(std::string_view type);

}  // namespace webkit::platform
