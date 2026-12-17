// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A cookie jar after RFC 6265: Set-Cookie with Domain, Path, Expires, Max-Age, Secure and HttpOnly; the Cookie header
// for a request; document.cookie. Thread-safe: the loader's thread and the main thread both use it.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "base/url.hpp"

namespace webkit {

struct Cookie
{
    std::string name;
    std::string value;
    std::string domain;   ///< lower case, without a leading dot
    std::string path;
    std::int64_t expires = -1;  ///< seconds since the epoch; -1 for a session cookie
    bool hostOnly = true;
    bool secure = false;
    bool httpOnly = false;
};

class CookieJar
{
public:
    /// A Set-Cookie header (or a document.cookie assignment, with `fromScript`) for `url`.
    void set(const Url& url, std::string_view header, bool fromScript = false);
    /// The Cookie header value for `url`; `forScript` leaves out HttpOnly cookies.
    std::string get(const Url& url, bool forScript = false);
    std::vector<Cookie> all();
    /// Put a cookie in as it is (a saved jar, the cookie store of the API): it replaces one of the same domain, name
    /// and path.
    void insert(Cookie cookie);
    void remove(const std::string& domain, const std::string& name, const std::string& path);
    void clear();

private:
    std::mutex mutex_;
    std::vector<Cookie> cookies_;
};

}  // namespace webkit
