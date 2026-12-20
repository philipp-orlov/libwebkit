// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The hosts of trackers: a request of a third party to one of them, or to a host under one of them, can be blocked.
// The bundled list comes from EasyPrivacy (src/net/tracker_hosts.cpp, made by tools/make_blocklist.py); a new list comes
// with a new version of the engine, never from the network.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>

namespace webkit {

class Blocklist
{
public:
    /// One host for each line; '#' starts a comment.
    explicit Blocklist(std::string_view text);
    /// True when `host` or one of its parent domains is in the list.
    bool blocks(std::string_view host) const;
    std::size_t size() const { return hosts_.size(); }
    /// The bundled list of trackers, made at the first use; it stays until the process ends.
    static const Blocklist& trackers();

private:
    std::unordered_set<std::string> hosts_;
};

// The text of the bundled list, in pieces (tracker_hosts.cpp).
const char* const* trackerHostsBegin();
const char* const* trackerHostsEnd();

}  // namespace webkit
