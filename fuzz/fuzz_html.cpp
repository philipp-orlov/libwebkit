// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: the HTML parser, then the serializer of what it built.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "dom/document.hpp"
#include "html/parser.hpp"
#include "html/serializer.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    Ref<Document> doc(new Document());
    {
        HtmlParser parser(*doc, false);
        // In two parts: a tag or a character reference can end in the next part.
        parser.append(text.substr(0, size / 2));
        parser.append(text.substr(size / 2));
        parser.finish();
        while (!parser.done())
            parser.run();
    }
    (void)outerHtml(*doc);
    return 0;
}
