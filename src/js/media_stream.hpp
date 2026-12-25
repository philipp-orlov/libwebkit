// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The script handles of tracks (WEBKIT_WITH_MEDIA_CAPTURE), for the bindings that take or give tracks.
#pragma once

#include "media/stream.hpp"
#include "script/script.hpp"

namespace webkit {

script::Value wrapTrack(script::Context& ctx, std::shared_ptr<media::Track> track);
/// Throws a TypeError for another value.
const std::shared_ptr<media::Track>& trackOf(const script::Value& v);

}  // namespace webkit
