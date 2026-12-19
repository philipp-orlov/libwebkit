// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/csp.hpp"

#include <algorithm>
#include <cstdlib>

#include "base/string.hpp"

namespace webkit::csp {

namespace {

/// Does a scheme of a source allow the scheme of a URL? http allows https, and ws allows wss.
bool schemeAllows(std::string_view source, const std::string& scheme)
{
    return source == scheme || (source == "http" && scheme == "https") || (source == "ws" && scheme == "wss");
}

}  // namespace

bool matchesSource(std::string_view source, const Url& url, const Url& self)
{
    source = trimSpace(source);
    if (source.empty() || source.front() == '\'') {
        // A keyword: only 'self' is about a URL.
        return equalsIgnoringCase(source, "'self'") && url.origin() == self.origin() && url.origin() != "null";
    }
    const bool network = url.scheme == "http" || url.scheme == "https" || url.scheme == "ws" || url.scheme == "wss";
    if (source == "*")
        return network;
    if (source.back() == ':' && source.find('/') == std::string_view::npos)
        return schemeAllows(asciiLower(source.substr(0, source.size() - 1)), url.scheme);
    if (!network)
        return false;
    // A host source: [scheme "://"] host [":" port] [path].
    std::string scheme;
    if (const std::size_t at = source.find("://"); at != std::string_view::npos) {
        scheme = asciiLower(source.substr(0, at));
        source.remove_prefix(at + 3);
    }
    std::string_view path;
    if (const std::size_t slash = source.find('/'); slash != std::string_view::npos) {
        path = source.substr(slash);
        source = source.substr(0, slash);
    }
    std::string_view port;
    if (const std::size_t colon = source.rfind(':'); colon != std::string_view::npos && source.find(']', colon) == std::string_view::npos) {
        port = source.substr(colon + 1);
        source = source.substr(0, colon);
    }
    const std::string host = asciiLower(source);
    // (A source without a scheme has the scheme of the page, and its WebSocket scheme.)
    const bool schemeOk = !scheme.empty() ? schemeAllows(scheme, url.scheme)
                          : !self.isHttp() || schemeAllows(self.scheme, url.scheme) || url.scheme == "wss" ||
                                (url.scheme == "ws" && self.scheme == "http");
    if (!schemeOk)
        return false;
    if (host.rfind("*.", 0) == 0) {
        const std::string_view rest = std::string_view(host).substr(1);  // ".example.com"
        if (url.host.size() <= rest.size() || url.host.compare(url.host.size() - rest.size(), rest.size(), rest) != 0)
            return false;
    } else if (host != "*" && host != url.host) {
        return false;
    }
    if (port.empty()) {
        if (url.effectivePort() != defaultPortOf(url.scheme))
            return false;
    } else if (port != "*" && std::atoi(std::string(port).c_str()) != url.effectivePort()) {
        return false;
    }
    if (path.empty() || path == "/")
        return true;
    const std::string urlPath = percentDecode(url.path);
    const std::string wanted = percentDecode(path);
    return wanted.back() == '/' ? urlPath.compare(0, wanted.size(), wanted) == 0 : urlPath == wanted;
}

bool directive(std::string_view policy, std::string_view name, std::vector<std::string>& sources)
{
    for (std::size_t at = 0; at <= policy.size();) {
        const std::size_t end = std::min(policy.find(';', at), policy.size());
        std::string_view text = trimSpace(policy.substr(at, end - at));
        at = end + 1;
        const std::size_t space = text.find_first_of(" \t\n\f\r");
        if (!equalsIgnoringCase(text.substr(0, space), name))
            continue;
        sources.clear();
        text = space == std::string_view::npos ? std::string_view() : text.substr(space);
        while (!(text = trimSpace(text)).empty()) {
            const std::size_t stop = std::min(text.find_first_of(" \t\n\f\r"), text.size());
            sources.emplace_back(text.substr(0, stop));
            text.remove_prefix(stop);
        }
        return true;  // (the first directive of a name counts)
    }
    return false;
}

std::string checkFrameAncestors(const ResourceResponse& response, const std::vector<Url>& ancestors)
{
    bool hasPolicy = false;
    for (const auto& h : response.headers) {
        if (!equalsIgnoringCase(h.first, "content-security-policy"))
            continue;
        // (A header can hold a list of policies with commas. Each one must allow the frame.)
        for (std::size_t at = 0; at <= h.second.size();) {
            const std::size_t end = std::min(h.second.find(',', at), h.second.size());
            std::vector<std::string> sources;
            if (directive(std::string_view(h.second).substr(at, end - at), "frame-ancestors", sources)) {
                hasPolicy = true;
                for (const Url& ancestor : ancestors) {
                    const bool allowed = std::any_of(sources.begin(), sources.end(),
                                                     [&](const std::string& s) { return matchesSource(s, ancestor, response.url); });
                    if (!allowed)
                        return "the frame-ancestors directive of its Content-Security-Policy does not allow " + ancestor.origin();
                }
            }
            at = end + 1;
        }
    }
    if (hasPolicy)
        return std::string();  // (frame-ancestors wins over X-Frame-Options)
    for (const auto& h : response.headers) {
        if (!equalsIgnoringCase(h.first, "x-frame-options"))
            continue;
        for (std::size_t at = 0; at <= h.second.size();) {
            const std::size_t end = std::min(h.second.find(',', at), h.second.size());
            const std::string_view value = trimSpace(std::string_view(h.second).substr(at, end - at));
            if (equalsIgnoringCase(value, "deny"))
                return "its X-Frame-Options header is DENY";
            if (equalsIgnoringCase(value, "sameorigin")) {
                for (const Url& ancestor : ancestors)
                    if (ancestor.origin() != response.url.origin())
                        return "its X-Frame-Options header is SAMEORIGIN, and " + ancestor.origin() + " is another origin";
            }
            at = end + 1;
        }
    }
    return std::string();
}

}  // namespace webkit::csp
