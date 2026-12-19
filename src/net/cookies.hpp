// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A cookie jar after RFC 6265: Set-Cookie with Domain, Path, Expires, Max-Age, Secure, HttpOnly and SameSite; the Cookie
// header for a request; document.cookie. A cookie that a third party sets is in the partition of the site of the page.
// Thread-safe: the loader's thread and the main thread both use it.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "base/url.hpp"

namespace webkit {

enum class SameSite { Lax, Strict, None };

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
    SameSite sameSite = SameSite::Lax;
    std::string partition;  ///< the site of the page under which a third party set it; only requests under that site get it
};

/// Where a request, or a script, is: the party that it has to the page in the address field.
struct CookieContext
{
    /// The registrable domain of the page in the address field when the request started. Empty: the site of the URL
    /// itself (a load that the application started).
    std::string topLevelSite;
    bool topLevelNavigation = false;  ///< the request is for the document of the main frame
    bool unsafeMethod = false;        ///< the method is not GET or HEAD
    bool forScript = false;           ///< document.cookie: no HttpOnly cookies
};

/// The context of a request, or of a script, of a page whose address field has the host `firstParty` (empty: none).
CookieContext cookieContextOf(std::string_view firstParty, bool forScript = false);

class CookieJar
{
public:
    /// A Set-Cookie header (or a document.cookie assignment, with `forScript`) for `url`.
    void set(const Url& url, std::string_view header, const CookieContext& context);
    /// The Cookie header value for `url`. A request of another site gets the cookies with SameSite=None and those of
    /// its partition; a link from another site (a navigation with GET) gets the Lax cookies too.
    std::string get(const Url& url, const CookieContext& context);
    /// The same for the first party: a load of the application, or a page of the site of `url`.
    void set(const Url& url, std::string_view header, bool fromScript = false);
    std::string get(const Url& url, bool forScript = false);
    std::vector<Cookie> all();
    /// Put a cookie in as it is (a saved jar, the cookie store of the API): it replaces one of the same domain, name,
    /// path and partition.
    void insert(Cookie cookie);
    void remove(const std::string& domain, const std::string& name, const std::string& path);
    void clear();

private:
    std::mutex mutex_;
    std::vector<Cookie> cookies_;
};

}  // namespace webkit
