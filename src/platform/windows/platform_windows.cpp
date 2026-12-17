// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Windows platform: for now the headless one (fixed font metrics, no
// images, no drawing). A port puts its fonts, image decoder, renderer and run loop here; docs/porting.md says how.

#include "webkit/platform.hpp"

namespace webkit::platform {

Platform& defaultPlatform() { return headlessPlatform(); }

}  // namespace webkit::platform
