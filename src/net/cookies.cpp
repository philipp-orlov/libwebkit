// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/cookies.hpp"

#include <algorithm>
#include <cstdlib>
#include <ctime>

#include "base/string.hpp"
#include "net/public_suffix.hpp"

namespace webkit {

namespace {

constexpr std::size_t kMaxCookieBytes = 4096;         // the name and the value of one cookie
constexpr std::size_t kMaxCookiesOfDomain = 180;
constexpr std::int64_t kMaxLifetime = 400 * 86400;    // seconds

std::int64_t now() { return std::int64_t(std::time(nullptr)); }

/// The host can have a Secure cookie without https: this computer.
bool isLocalHost(const Url& url) { return url.host == "localhost" || url.host == "127.0.0.1"; }

int monthOf(std::string_view m)
{
    static const char* names[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    for (int i = 0; i < 12; ++i)
        if (m.size() >= 3 && startsWithIgnoringCase(m, names[i]))
            return i;
    return -1;
}

// The cookie date algorithm of RFC 6265 5.1.1, simplified: tokens split by delimiters; time, day, month, year.
std::int64_t parseDate(std::string_view s)
{
    int hour = -1, minute = 0, second = 0, day = -1, month = -1, year = -1;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && !isAsciiAlpha(s[i]) && !isAsciiDigit(s[i]) && s[i] != ':')
            ++i;
        std::size_t start = i;
        while (i < s.size() && (isAsciiAlpha(s[i]) || isAsciiDigit(s[i]) || s[i] == ':'))
            ++i;
        std::string_view t = s.substr(start, i - start);
        if (t.empty())
            continue;
        if (hour < 0 && t.find(':') != std::string_view::npos) {
            if (std::sscanf(std::string(t).c_str(), "%d:%d:%d", &hour, &minute, &second) >= 2)
                continue;
            hour = -1;
        }
        if (isAsciiDigit(t[0])) {
            const int v = std::atoi(std::string(t).c_str());
            if (day < 0 && t.size() <= 2)
                day = v;
            else if (year < 0 && t.size() >= 2)
                year = v;
            continue;
        }
        if (month < 0)
            month = monthOf(t);
    }
    if (year >= 0 && year < 70)
        year += 2000;
    else if (year >= 70 && year < 100)
        year += 1900;
    if (day < 1 || month < 0 || year < 1601 || hour < 0)
        return -2;
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
#ifdef _WIN32
    return std::int64_t(_mkgmtime(&tm));
#else
    return std::int64_t(timegm(&tm));
#endif
}

bool domainMatches(const std::string& host, const std::string& domain)
{
    if (host == domain)
        return true;
    return host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
           host[host.size() - domain.size() - 1] == '.' && host.find_first_not_of("0123456789.") != std::string::npos;
}

bool pathMatches(const std::string& requestPath, const std::string& cookiePath)
{
    if (requestPath.compare(0, cookiePath.size(), cookiePath) != 0)
        return false;
    return requestPath.size() == cookiePath.size() || cookiePath.back() == '/' || requestPath[cookiePath.size()] == '/';
}

std::string defaultPath(const Url& url)
{
    const std::string& p = url.path;
    if (p.empty() || p[0] != '/')
        return "/";
    const std::size_t slash = p.rfind('/');
    return slash == 0 ? "/" : p.substr(0, slash);
}

}  // namespace

CookieContext cookieContextOf(std::string_view firstParty, bool forScript)
{
    CookieContext context;
    context.topLevelSite = registrableDomain(firstParty);
    context.forScript = forScript;
    return context;
}

void CookieJar::set(const Url& url, std::string_view header, bool fromScript)
{
    CookieContext context;
    context.forScript = fromScript;
    set(url, header, context);
}

std::string CookieJar::get(const Url& url, bool forScript)
{
    CookieContext context;
    context.forScript = forScript;
    return get(url, context);
}

void CookieJar::set(const Url& url, std::string_view header, const CookieContext& context)
{
    const bool fromScript = context.forScript;
    if (!url.isHttp() && url.scheme != "file")
        return;
    Cookie c;
    std::size_t semi = header.find(';');
    std::string_view pair = header.substr(0, semi);
    const std::size_t eq = pair.find('=');
    if (eq == std::string_view::npos) {
        c.value = std::string(trimSpace(pair));
    } else {
        c.name = std::string(trimSpace(pair.substr(0, eq)));
        c.value = std::string(trimSpace(pair.substr(eq + 1)));
    }
    if (c.name.empty() && c.value.empty())
        return;
    if (c.name.size() + c.value.size() > kMaxCookieBytes)
        return;
    c.domain = url.host;
    c.path = defaultPath(url);
    std::int64_t maxAge = 0;
    bool hasMaxAge = false;
    while (semi != std::string_view::npos) {
        const std::size_t next = header.find(';', semi + 1);
        std::string_view av = header.substr(semi + 1, next == std::string_view::npos ? std::string_view::npos : next - semi - 1);
        semi = next;
        const std::size_t e = av.find('=');
        const std::string_view key = trimSpace(av.substr(0, e));
        const std::string_view value = e == std::string_view::npos ? std::string_view() : trimSpace(av.substr(e + 1));
        if (equalsIgnoringCase(key, "expires")) {
            const std::int64_t t = parseDate(value);
            if (t != -2)
                c.expires = t;
        } else if (equalsIgnoringCase(key, "max-age")) {
            if (!value.empty() && (isAsciiDigit(value[0]) || value[0] == '-')) {
                hasMaxAge = true;
                maxAge = std::atoll(std::string(value).c_str());
            }
        } else if (equalsIgnoringCase(key, "domain")) {
            std::string d = asciiLower(value);
            if (!d.empty() && d[0] == '.')
                d.erase(0, 1);
            if (d.empty())
                continue;
            if (!domainMatches(url.host, d))
                return;
            // A public suffix cannot take cookies.
            if ((d.find('.') == std::string::npos || isPublicSuffix(d)) && d != url.host)
                return;
            c.domain = d;
            c.hostOnly = false;
        } else if (equalsIgnoringCase(key, "path")) {
            if (!value.empty() && value[0] == '/')
                c.path = std::string(value);
        } else if (equalsIgnoringCase(key, "secure")) {
            c.secure = true;
        } else if (equalsIgnoringCase(key, "httponly")) {
            c.httpOnly = true;
        } else if (equalsIgnoringCase(key, "samesite")) {
            c.sameSite = equalsIgnoringCase(value, "strict") ? SameSite::Strict
                         : equalsIgnoringCase(value, "none") ? SameSite::None
                                                             : SameSite::Lax;
        }
    }
    if (hasMaxAge)
        c.expires = maxAge <= 0 ? 0 : now() + std::min(maxAge, kMaxLifetime);
    else if (c.expires > now() + kMaxLifetime)
        c.expires = now() + kMaxLifetime;
    if (fromScript && c.httpOnly)
        return;
    if (c.secure && url.scheme != "https" && !isLocalHost(url))
        return;
    if (c.sameSite == SameSite::None && !c.secure)
        return;
    // The name prefixes: what the cookie must have to use the name.
    if (startsWithIgnoringCase(c.name, "__Secure-") && !c.secure)
        return;
    if (startsWithIgnoringCase(c.name, "__Host-") && (!c.secure || !c.hostOnly || c.path != "/"))
        return;
    // A third party (another site than the page, and not the document of the main frame): its cookie is in the
    // partition of the site of the page.
    const std::string site = registrableDomain(url.host);
    if (!context.topLevelNavigation && !context.topLevelSite.empty() && context.topLevelSite != site)
        c.partition = context.topLevelSite;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(cookies_.begin(), cookies_.end(), [&](const Cookie& o) {
        return o.name == c.name && o.domain == c.domain && o.path == c.path && o.partition == c.partition;
    });
    if (it != cookies_.end()) {
        if (fromScript && it->httpOnly)
            return;
        cookies_.erase(it);
    }
    if (c.expires >= 0 && c.expires <= now())
        return;  // an expired cookie only removes the old one
    // The limit of one domain: the oldest cookie goes out.
    const auto ofDomain = [&](const Cookie& o) { return o.domain == c.domain; };
    if (std::size_t(std::count_if(cookies_.begin(), cookies_.end(), ofDomain)) >= kMaxCookiesOfDomain)
        cookies_.erase(std::find_if(cookies_.begin(), cookies_.end(), ofDomain));
    cookies_.push_back(std::move(c));
}

std::string CookieJar::get(const Url& url, const CookieContext& context)
{
    const bool forScript = context.forScript;
    const std::string site = registrableDomain(url.host);
    const std::string& top = context.topLevelSite.empty() ? site : context.topLevelSite;
    const bool sameSite = site == top;
    // The site that the address field has for this request: of the URL itself for the document of the main frame.
    const std::string& partition = context.topLevelNavigation ? site : top;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t t = now();
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const Cookie& c) { return c.expires >= 0 && c.expires <= t; }),
                   cookies_.end());
    std::vector<const Cookie*> match;
    const std::string path = url.path.empty() ? "/" : url.path;
    for (const Cookie& c : cookies_) {
        if (c.hostOnly ? url.host != c.domain : !domainMatches(url.host, c.domain))
            continue;
        if (!pathMatches(path, c.path))
            continue;
        if (c.secure && url.scheme != "https" && !isLocalHost(url))
            continue;
        if (forScript && c.httpOnly)
            continue;
        if (!c.partition.empty()) {
            if (c.partition != partition)
                continue;
        } else if (!sameSite) {
            const bool link = context.topLevelNavigation && !context.unsafeMethod;
            if (c.sameSite == SameSite::Strict || (c.sameSite == SameSite::Lax && !link))
                continue;
        }
        match.push_back(&c);
    }
    // Longer paths first; else in creation order (the vector's order).
    std::stable_sort(match.begin(), match.end(), [](const Cookie* a, const Cookie* b) { return a->path.size() > b->path.size(); });
    std::string out;
    for (const Cookie* c : match) {
        if (!out.empty())
            out += "; ";
        if (!c->name.empty()) {
            out += c->name;
            out += '=';
        }
        out += c->value;
    }
    return out;
}

std::vector<Cookie> CookieJar::all()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cookies_;
}

void CookieJar::insert(Cookie cookie)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const Cookie& c) {
                                      return c.domain == cookie.domain && c.name == cookie.name && c.path == cookie.path &&
                                             c.partition == cookie.partition;
                                  }),
                   cookies_.end());
    if (cookie.expires >= 0 && cookie.expires <= now())
        return;
    cookies_.push_back(std::move(cookie));
}

void CookieJar::remove(const std::string& domain, const std::string& name, const std::string& path)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const Cookie& c) { return c.domain == domain && c.name == name && c.path == path; }),
                   cookies_.end());
}

void CookieJar::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookies_.clear();
}

}  // namespace webkit
