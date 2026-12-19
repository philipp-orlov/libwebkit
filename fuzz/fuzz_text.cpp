// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the text decoder (decodeText) and the Content-Type parser.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "net/loader.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size < 1)
        return 0;
    const std::string_view text(reinterpret_cast<const char*>(data) + 1, size - 1);
    // The first byte picks the charset; the input is also read as a Content-Type value.
    static const char* const charsets[] = {"", "utf-8", "windows-1252", "iso-8859-1", "utf-16le", "utf-16be", "utf-16", "koi8-r"};
    const char* charset = charsets[data[0] % (sizeof(charsets) / sizeof(charsets[0]))];
    (void)decodeText(text, charset, data[0] & 0x80);
    std::string mime, named;
    splitContentType(text, mime, named);
    return 0;
}
