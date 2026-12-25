// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A picture that a page loads (<img>, CSS backgrounds, list images). Elements and style share it by URL.
#pragma once

#include <memory>
#include <string>

#include "webkit/platform.hpp"

namespace webkit {

struct ImageResource
{
    std::string url;
    std::shared_ptr<platform::Image> image;
    bool loading = false;
    bool failed = false;
    bool foreign = false;  ///< of another origin, which does not let this one read it: a canvas with it gives no pixels
};

}  // namespace webkit
