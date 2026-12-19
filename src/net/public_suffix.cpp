// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/public_suffix.hpp"

#include <algorithm>
#include <cstring>

namespace webkit {

namespace {

bool hasRule(const std::string& rule)
{
    const char* const* end = publicSuffixRulesEnd();
    const char* const* it = std::lower_bound(publicSuffixRulesBegin(), end, rule.c_str(),
                                             [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
    return it != end && rule == *it;
}

bool isNumericHost(std::string_view host)
{
    return host.empty() || host.front() == '[' || host.find_first_not_of("0123456789.") == std::string_view::npos;
}

/// The start of the public suffix of `host` in it; 0 when the host is a public suffix itself.
std::size_t publicSuffixStart(std::string_view host)
{
    // The longest rule wins, and an exception wins over all: go from the whole host to its last label.
    for (std::size_t at = 0;;) {
        const std::string_view suffix = host.substr(at);
        const std::size_t dot = suffix.find('.');
        if (hasRule("!" + std::string(suffix)))
            return dot == std::string_view::npos ? at : at + dot + 1;  // (the suffix is the rule without its first label)
        if (hasRule(std::string(suffix)))
            return at;
        if (dot == std::string_view::npos)
            return at;  // (a top-level domain that the list does not know: the rule "*")
        if (hasRule("*." + std::string(suffix.substr(dot + 1))))
            return at;
        at += dot + 1;
    }
}

}  // namespace

std::string registrableDomain(std::string_view host)
{
    if (isNumericHost(host) || host.find('.') == std::string_view::npos)
        return std::string(host);
    const std::size_t suffix = publicSuffixStart(host);
    if (suffix == 0)
        return std::string(host);
    const std::size_t dot = host.rfind('.', suffix - 2);
    return std::string(dot == std::string_view::npos ? host : host.substr(dot + 1));
}

bool isPublicSuffix(std::string_view host)
{
    if (isNumericHost(host))
        return false;
    if (host.find('.') == std::string_view::npos)
        return hasRule(std::string(host));  // (a name of one label like "localhost" is not on the list)
    return publicSuffixStart(host) == 0;
}

}  // namespace webkit
