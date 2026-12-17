// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// URLs as the WHATWG URL standard parses them: special schemes, relative references against a base, dot segments,
// percent-encoding, IPv6 hosts, and non-ASCII host names in punycode. Enough for a browser's loader and for the URL
// class of scripts; the full IDNA mapping table is not applied (labels are lower-cased only).
#pragma once

#include <string>
#include <string_view>

namespace webkit {

struct Url
{
    std::string scheme;    ///< lower case, without the colon
    std::string username;
    std::string password;
    std::string host;      ///< lower case; an IPv6 address in brackets
    int port = -1;         ///< -1: the default of the scheme
    std::string path;      ///< "/a/b"; an opaque path ("mailto:x", "data:...") as it is
    std::string query;     ///< without "?"
    std::string fragment;  ///< without "#"
    bool hasAuthority = false;
    bool hasQuery = false;
    bool hasFragment = false;
    bool opaquePath = false;
    bool valid = false;

    /// Parse `input`, relative to `base` when it is not absolute. `valid` is false for a failure.
    static Url parse(std::string_view input, const Url* base = nullptr);
    static Url parse(std::string_view input, std::string_view base);

    std::string href() const;
    std::string origin() const;       ///< "https://host:port", or "null"
    std::string hostPort() const;     ///< "host" or "host:port" when the port is not the default
    std::string pathAndQuery() const; ///< what goes into an HTTP request line
    std::string withoutFragment() const;
    std::string protocol() const { return scheme + ":"; }
    std::string search() const { return hasQuery && !query.empty() ? "?" + query : ""; }
    std::string hash() const { return hasFragment && !fragment.empty() ? "#" + fragment : ""; }
    bool isSpecial() const;
    int effectivePort() const;        ///< the port, or the default of the scheme (-1 when it has none)
    bool isHttp() const { return scheme == "http" || scheme == "https"; }
    bool sameDocument(const Url& o) const { return withoutFragment() == o.withoutFragment(); }
};

int defaultPortOf(std::string_view scheme);
std::string percentDecode(std::string_view s);
/// application/x-www-form-urlencoded: space as "+", the rest of the component set percent-encoded.
std::string formUrlEncode(std::string_view s);
std::string formUrlDecode(std::string_view s);
std::string punycodeEncode(std::string_view utf8Label);

}  // namespace webkit
