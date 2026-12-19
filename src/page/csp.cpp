// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/csp.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "base/string.hpp"
#include "hash/digests.hpp"

namespace webkit::csp {

namespace {

std::string base64(const std::uint8_t* bytes, std::size_t size)
{
    static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < size; i += 3) {
        const std::uint32_t n = (std::uint32_t(bytes[i]) << 16) | (i + 1 < size ? std::uint32_t(bytes[i + 1]) << 8 : 0) |
                                (i + 2 < size ? std::uint32_t(bytes[i + 2]) : 0);
        out += kDigits[(n >> 18) & 63];
        out += kDigits[(n >> 12) & 63];
        out += i + 1 < size ? kDigits[(n >> 6) & 63] : '=';
        out += i + 2 < size ? kDigits[n & 63] : '=';
    }
    return out;
}

/// Is the source 'sha256-...' (or sha384, sha512) the hash of `content`?
bool hashMatches(std::string_view source, std::string_view content)
{
    if (source.size() < 10 || source.front() != '\'' || source.back() != '\'')
        return false;
    source = source.substr(1, source.size() - 2);
    const std::size_t dash = source.find('-');
    if (dash == std::string_view::npos)
        return false;
    const std::string algorithm = asciiLower(source.substr(0, dash));
    std::string wanted(source.substr(dash + 1));
    std::replace(wanted.begin(), wanted.end(), '-', '+');  // (the URL form of base64)
    std::replace(wanted.begin(), wanted.end(), '_', '/');
    std::uint8_t digest[64];
    std::size_t size = 0;
    if (algorithm == "sha256") {
        hash::Sha256 h;
        h.update(content.data(), content.size());
        h.finish(digest);
        size = 32;
    } else if (algorithm == "sha384" || algorithm == "sha512") {
        size = algorithm == "sha384" ? 48 : 64;
        hash::Sha512 h(size);
        h.update(content.data(), content.size());
        h.finish(digest);
    } else {
        return false;
    }
    return base64(digest, size) == wanted;
}

bool isNonce(std::string_view source) { return source.size() > 8 && startsWithIgnoringCase(source, "'nonce-") && source.back() == '\''; }
bool isHash(std::string_view source)
{
    return startsWithIgnoringCase(source, "'sha256-") || startsWithIgnoringCase(source, "'sha384-") || startsWithIgnoringCase(source, "'sha512-");
}
bool nonceMatches(std::string_view source, std::string_view nonce)
{
    return !nonce.empty() && isNonce(source) && source.substr(7, source.size() - 8) == nonce;
}
bool has(const std::vector<std::string>& sources, std::string_view keyword)
{
    return std::any_of(sources.begin(), sources.end(), [&](const std::string& s) { return equalsIgnoringCase(s, keyword); });
}

/// The directive as the message of a violation shows it.
std::string shown(const std::pair<std::string, std::vector<std::string>>& directive)
{
    std::string out = directive.first;
    for (const std::string& s : directive.second)
        out += " " + s;
    return out;
}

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

void PolicyList::add(std::string_view header)
{
    for (std::size_t at = 0; at <= header.size();) {
        const std::size_t end = std::min(header.find(',', at), header.size());
        const std::string_view policy = header.substr(at, end - at);
        at = end + 1;
        Policy made;
        for (std::size_t from = 0; from <= policy.size();) {
            const std::size_t stop = std::min(policy.find(';', from), policy.size());
            const std::string_view text = trimSpace(policy.substr(from, stop - from));
            from = stop + 1;
            const std::string name = asciiLower(text.substr(0, text.find_first_of(" \t\n\f\r")));
            const bool known = std::any_of(made.directives.begin(), made.directives.end(), [&](const auto& d) { return d.first == name; });
            std::vector<std::string> sources;
            if (!name.empty() && !known && directive(text, name, sources))  // (the first directive of a name counts)
                made.directives.emplace_back(name, std::move(sources));
        }
        if (!made.directives.empty())
            policies_.push_back(std::move(made));
    }
}

const std::pair<std::string, std::vector<std::string>>* PolicyList::Policy::sourcesFor(std::string_view directive, bool element) const
{
    // The order in which a directive falls back to another one.
    std::vector<std::string_view> order;
    if (directive == "script-src" || directive == "style-src") {
        order = {directive == "script-src" ? (element ? "script-src-elem" : "script-src-attr") : (element ? "style-src-elem" : "style-src-attr"),
                 directive, "default-src"};
    } else if (directive == "frame-src") {
        order = {"frame-src", "child-src", "default-src"};
    } else if (directive == "worker-src") {
        order = {"worker-src", "child-src", "script-src", "default-src"};
    } else if (directive == "base-uri" || directive == "form-action") {
        order = {directive};
    } else {
        order = {directive, "default-src"};
    }
    for (std::string_view name : order)
        for (const auto& d : directives)
            if (d.first == name)
                return &d;
    return nullptr;
}

std::string PolicyList::checkUrl(std::string_view directive, const Url& url, const Url& self, std::string_view nonce, bool fromScript) const
{
    const bool script = directive == "script-src" || directive == "worker-src";
    for (const Policy& policy : policies_) {
        const auto* list = policy.sourcesFor(directive, true);
        if (!list)
            continue;
        const std::vector<std::string>& sources = list->second;
        const bool byNonce = (script || directive == "style-src") &&
                             std::any_of(sources.begin(), sources.end(), [&](const std::string& s) { return nonceMatches(s, nonce); });
        bool allowed = byNonce;
        if (!allowed && script && has(sources, "'strict-dynamic'")) {
            allowed = fromScript;  // (the sources for hosts do not count; script that runs can load more script)
        } else if (!allowed) {
            allowed = std::any_of(sources.begin(), sources.end(), [&](const std::string& s) { return matchesSource(s, url, self); });
        }
        if (!allowed)
            return shown(*list);
    }
    return std::string();
}

std::string PolicyList::checkInline(std::string_view directive, bool element, std::string_view nonce, std::string_view content) const
{
    for (const Policy& policy : policies_) {
        const auto* list = policy.sourcesFor(directive, element);
        if (!list)
            continue;
        const std::vector<std::string>& sources = list->second;
        bool allowed = false;
        if (element)
            allowed = std::any_of(sources.begin(), sources.end(),
                                  [&](const std::string& s) { return nonceMatches(s, nonce) || hashMatches(s, content); });
        // 'unsafe-inline' does not count in a list that has a nonce or a hash, or 'strict-dynamic'.
        const bool strict = std::any_of(sources.begin(), sources.end(), [](const std::string& s) { return isNonce(s) || isHash(s); }) ||
                            (directive == "script-src" && has(sources, "'strict-dynamic'"));
        if (!allowed && !strict)
            allowed = has(sources, "'unsafe-inline'");
        if (!allowed)
            return shown(*list);
    }
    return std::string();
}

bool PolicyList::allowsEval() const
{
    for (const Policy& policy : policies_) {
        const auto* list = policy.sourcesFor("script-src", true);
        if (list && !has(list->second, "'unsafe-eval'"))
            return false;
    }
    return true;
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
