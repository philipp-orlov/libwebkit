// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "net/loader.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

/// The file name of a Content-Disposition value: filename* (RFC 5987, UTF-8 or ISO-8859-1) before filename. Without a
/// folder; empty when there is none.
std::string dispositionFilename(std::string_view disposition);

/// A download of `response`: its body comes from response.stream, or is response.body when there is no stream. `name`
/// (the download attribute) goes before the name of Content-Disposition.
std::shared_ptr<Download> makeDownload(ResourceResponse&& response, const std::string& name, platform::RunLoop& mainLoop);

}  // namespace webkit
