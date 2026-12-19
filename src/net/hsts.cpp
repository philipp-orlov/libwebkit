// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/hsts.hpp"

#include <algorithm>
#include <cstdlib>

#include "base/string.hpp"

namespace webkit {

namespace {

/// A numeric address: a host with HSTS has a name.
bool isNumericHost(std::string_view host)
{
    return host.empty() || host.front() == '[' || host.find_first_not_of("0123456789.") == std::string_view::npos;
}

}  // namespace

void HstsList::set(const std::string& host, std::string_view header, std::int64_t now)
{
    if (isNumericHost(host))
        return;
    std::int64_t maxAge = -1;
    bool includeSubDomains = false;
    for (std::size_t at = 0; at <= header.size();) {
        const std::size_t end = std::min(header.find(';', at), header.size());
        const std::string_view directive = trimSpace(header.substr(at, end - at));
        const std::size_t equals = directive.find('=');
        const std::string name = asciiLower(trimSpace(directive.substr(0, equals)));
        if (name == "includesubdomains") {
            includeSubDomains = true;
        } else if (name == "max-age" && equals != std::string_view::npos) {
            std::string_view value = trimSpace(directive.substr(equals + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                value = value.substr(1, value.size() - 2);
            if (value.empty() || value.find_first_not_of("0123456789") != std::string_view::npos)
                return;  // (a header that is not valid changes nothing)
            maxAge = std::strtoll(std::string(value).c_str(), nullptr, 10);
        }
        at = end + 1;
    }
    if (maxAge < 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (maxAge == 0)
        entries_.erase(host);
    else
        entries_[host] = Entry{host, now + maxAge, includeSubDomains};
}

bool HstsList::has(const std::string& host, std::int64_t now) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty())
        return false;
    // The host itself, then each domain above it that includes its subdomains.
    std::string_view name = host;
    for (bool self = true;; self = false) {
        auto it = entries_.find(std::string(name));
        if (it != entries_.end() && it->second.expires > now && (self || it->second.includeSubDomains))
            return true;
        const std::size_t dot = name.find('.');
        if (dot == std::string_view::npos)
            return false;
        name = name.substr(dot + 1);
    }
}

std::vector<HstsList::Entry> HstsList::all(std::int64_t now) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Entry> out;
    for (const auto& e : entries_)
        if (e.second.expires > now)
            out.push_back(e.second);
    return out;
}

void HstsList::insert(const Entry& entry)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[entry.host] = entry;
}

void HstsList::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

}  // namespace webkit
