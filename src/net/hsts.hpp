// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// HTTP Strict Transport Security (RFC 6797): the hosts that said, in a response with https, that requests to them
// must use https. Thread-safe: the loader's thread and the main thread both use it.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace webkit {

class HstsList
{
public:
    struct Entry
    {
        std::string host;
        std::int64_t expires = 0;  ///< seconds since the epoch
        bool includeSubDomains = false;
    };

    /// A Strict-Transport-Security header of an https response from `host`. `now`: seconds since the epoch.
    void set(const std::string& host, std::string_view header, std::int64_t now);
    /// True when requests to `host` must use https.
    bool has(const std::string& host, std::int64_t now) const;
    /// The entries that are not over (to save them), and one of them back.
    std::vector<Entry> all(std::int64_t now) const;
    void insert(const Entry& entry);
    void clear();

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

}  // namespace webkit
