// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the WebM demuxer. The file in one part and in parts of 1 to 64 bytes gives the same frames, and each
// frame is in the file.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "platform/webm.hpp"

using namespace webkit::platform;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size < 1)
        return 0;
    const std::size_t part = data[0] % 64 + 1;
    const std::string_view file(reinterpret_cast<const char*>(data) + 1, size - 1);
    webm::Demuxer whole, parts;
    whole.append(file);
    for (std::size_t i = 0; i < file.size() && !parts.failed(); i += part)
        parts.append(file.substr(i, part));
    if (whole.failed() != parts.failed() || whole.frames().size() != parts.frames().size() || whole.tracks().size() != parts.tracks().size())
        __builtin_trap();
    for (const webm::Frame& f : whole.frames())
        if (f.offset + f.size > whole.size() || whole.bytes(f).size() != f.size)
            __builtin_trap();
    return 0;
}
