// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/blocklist.hpp"

#include "base/string.hpp"

namespace webkit {

Blocklist::Blocklist(std::string_view text)
{
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos)
            end = text.size();
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        line = trimSpace(line.substr(0, line.find('#')));
        if (!line.empty())
            hosts_.insert(asciiLower(line));
    }
}

bool Blocklist::blocks(std::string_view host) const
{
    while (!host.empty()) {
        if (hosts_.count(std::string(host)))
            return true;
        const std::size_t dot = host.find('.');
        if (dot == std::string_view::npos)
            return false;
        host.remove_prefix(dot + 1);
    }
    return false;
}

const Blocklist& Blocklist::trackers()
{
    // (Never destroyed: threads of the network can ask it while the program ends.)
    static const Blocklist* const list = new Blocklist([] {
        std::string text;
        for (const char* const* piece = trackerHostsBegin(); piece != trackerHostsEnd(); ++piece)
            text += *piece;
        return text;
    }());
    return *list;
}

}  // namespace webkit
