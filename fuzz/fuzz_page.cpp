// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libFuzzer target: a whole page on the headless platform: parse, style, layout and paint (no script: a page that never ends
// would stop the fuzzer).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "webkit/webkit.hpp"

using namespace webkit;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static WebViewConfiguration config = [] {
        WebViewConfiguration c;
        c.platform = &platform::headlessPlatform();
        c.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        c.javaScriptEnabled = false;
        return c;
    }();
    WebView view(config);
    view.setFrame(800, 600);
    view.loadHTMLString(std::string(reinterpret_cast<const char*>(data), size), "http://fuzz.test/");
    platform::RunLoop& loop = config.platform->runLoop();
    for (int i = 0; i < 20 && view.isLoading(); ++i) {  // (a subresource of a data: URL loads on the run loop)
        loop.addTimer(1, [&] { loop.stop(); });
        loop.run();
    }
    (void)view.displayList();
    return 0;
}
