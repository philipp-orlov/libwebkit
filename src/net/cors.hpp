// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Cross-origin resource sharing for the requests of script (fetch, XMLHttpRequest): the headers that script cannot set,
// the requests that need a preflight, and the checks of a response before script can read it.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "base/string.hpp"
#include "net/loader.hpp"

namespace webkit::cors {

/// A request header that script cannot set: the engine makes it, or it changes how the connection works.
inline bool isForbiddenRequestHeader(std::string_view name)
{
    static const std::string_view names[] = {"accept-charset", "accept-encoding", "access-control-request-headers",
                                             "access-control-request-method", "connection", "content-length", "cookie", "cookie2",
                                             "date", "dnt", "expect", "host", "keep-alive", "origin", "referer", "te", "trailer",
                                             "transfer-encoding", "upgrade", "user-agent", "via"};
    const std::string lower = asciiLower(name);
    for (std::string_view n : names)
        if (lower == n)
            return true;
    return lower.rfind("sec-", 0) == 0 || lower.rfind("proxy-", 0) == 0;
}

/// A method that needs no preflight.
inline bool isSimpleMethod(std::string_view method) { return method == "GET" || method == "HEAD" || method == "POST"; }

/// A request header that needs no preflight.
inline bool isSimpleRequestHeader(std::string_view name, std::string_view value)
{
    const std::string lower = asciiLower(name);
    if (value.size() > 128)
        return false;
    if (lower == "accept" || lower == "accept-language" || lower == "content-language")
        return true;
    if (lower != "content-type")
        return false;
    const std::string type = asciiLower(trimSpace(value.substr(0, value.find(';'))));
    return type == "application/x-www-form-urlencoded" || type == "multipart/form-data" || type == "text/plain";
}

/// True when the list `header` ("a, b") has `item` or, with `star`, "*".
inline bool listHas(std::string_view header, std::string_view item, bool star)
{
    for (std::size_t at = 0; at <= header.size();) {
        const std::size_t end = std::min(header.find(',', at), header.size());
        const std::string_view one = trimSpace(header.substr(at, end - at));
        if (equalsIgnoringCase(one, item) || (star && one == "*"))
            return true;
        at = end + 1;
    }
    return false;
}

/// Can script of `origin` read the response? The error; empty when it can.
inline std::string checkResponse(const ResourceResponse& response, const std::string& origin, bool credentials)
{
    const std::string allowed = response.header("access-control-allow-origin");
    if (allowed.empty())
        return "the response has no Access-Control-Allow-Origin header";
    if (allowed == "*" ? credentials : allowed != origin)
        return "the Access-Control-Allow-Origin header \"" + allowed + "\" does not allow the origin " + origin;
    if (credentials && response.header("access-control-allow-credentials") != "true")
        return "the response does not allow credentials (Access-Control-Allow-Credentials)";
    return std::string();
}

/// Does the response of a preflight allow the request? `headers`: the names of its headers that are not simple.
inline std::string checkPreflight(const ResourceResponse& response, const std::string& origin, bool credentials, const std::string& method,
                                  const std::vector<std::string>& headers)
{
    if (!response.ok())
        return response.status == 0 ? "the preflight request failed" : "the preflight response has the status " + std::to_string(response.status);
    if (std::string error = checkResponse(response, origin, credentials); !error.empty())
        return error;
    if (!isSimpleMethod(method) && !listHas(response.header("access-control-allow-methods"), method, !credentials))
        return "the preflight response does not allow the method " + method;
    const std::string allowed = response.header("access-control-allow-headers");
    for (const std::string& name : headers)
        if (!listHas(allowed, name, !credentials && !equalsIgnoringCase(name, "authorization")))
            return "the preflight response does not allow the header " + name;
    return std::string();
}

/// Leave only the response headers that script of another origin can see.
inline void filterResponseHeaders(ResourceResponse& response, bool credentials)
{
    static const std::string_view safe[] = {"cache-control", "content-language", "content-length", "content-type", "expires",
                                            "last-modified", "pragma"};
    const std::string exposed = response.header("access-control-expose-headers");
    auto hidden = [&](const std::pair<std::string, std::string>& h) {
        for (std::string_view s : safe)
            if (equalsIgnoringCase(h.first, s))
                return false;
        return !listHas(exposed, h.first, !credentials);
    };
    response.headers.erase(std::remove_if(response.headers.begin(), response.headers.end(), hidden), response.headers.end());
}

}  // namespace webkit::cors
