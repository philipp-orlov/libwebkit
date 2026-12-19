// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/url.hpp"

#include <vector>

#include "base/string.hpp"

namespace webkit {

namespace {

bool isC0OrSpace(char c) { return static_cast<unsigned char>(c) <= 0x20; }

bool inFragmentSet(unsigned char c) { return c <= 0x1F || c > 0x7E || c == ' ' || c == '"' || c == '<' || c == '>' || c == '`'; }
bool inQuerySet(unsigned char c) { return c <= 0x1F || c > 0x7E || c == ' ' || c == '"' || c == '#' || c == '<' || c == '>'; }
bool inSpecialQuerySet(unsigned char c) { return inQuerySet(c) || c == '\''; }
bool inPathSet(unsigned char c) { return inQuerySet(c) || c == '?' || c == '^' || c == '`' || c == '{' || c == '}'; }
bool inUserinfoSet(unsigned char c)
{
    return inPathSet(c) || c == '/' || c == ':' || c == ';' || c == '=' || c == '@' || (c >= '[' && c <= ']') || c == '|';
}
bool inC0Set(unsigned char c) { return c <= 0x1F || c > 0x7E; }

template <class Set>
void encodeInto(std::string& out, std::string_view s, Set set)
{
    static const char* hex = "0123456789ABCDEF";
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (set(c)) {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += ch;
        }
    }
}

bool isSingleDot(std::string_view s) { return s == "." || equalsIgnoringCase(s, "%2e"); }
bool isDoubleDot(std::string_view s)
{
    return s == ".." || equalsIgnoringCase(s, ".%2e") || equalsIgnoringCase(s, "%2e.") || equalsIgnoringCase(s, "%2e%2e");
}

bool isWindowsDriveLetter(std::string_view s)
{
    return s.size() == 2 && isAsciiAlpha(s[0]) && (s[1] == ':' || s[1] == '|');
}

// Resolve the dot segments of `segments` given the new ones in `input`.
void appendPath(std::vector<std::string>& segments, std::string_view input, bool special, bool isFile)
{
    std::size_t i = 0;
    while (true) {
        std::size_t j = i;
        while (j < input.size() && input[j] != '/' && !(special && input[j] == '\\'))
            ++j;
        std::string_view seg = input.substr(i, j - i);
        const bool last = j >= input.size();
        if (isDoubleDot(seg)) {
            if (!segments.empty() && !(isFile && segments.size() == 1 && isWindowsDriveLetter(segments[0])))
                segments.pop_back();
            if (last)
                segments.emplace_back();
        } else if (isSingleDot(seg)) {
            if (last)
                segments.emplace_back();
        } else {
            std::string encoded;
            encodeInto(encoded, seg, inPathSet);
            segments.push_back(std::move(encoded));
        }
        if (last)
            break;
        i = j + 1;
    }
}

std::vector<std::string> splitPath(const std::string& path)
{
    std::vector<std::string> out;
    if (path.empty())
        return out;
    std::size_t i = path[0] == '/' ? 1 : 0;
    while (true) {
        std::size_t j = path.find('/', i);
        out.push_back(path.substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
    return out;
}

std::string joinPath(const std::vector<std::string>& segments)
{
    std::string out;
    for (const std::string& s : segments) {
        out += '/';
        out += s;
    }
    return out.empty() ? "/" : out;
}

bool parseIpv4Part(std::string_view s, std::uint64_t& out)
{
    if (s.empty())
        return false;
    int base = 10;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s.remove_prefix(2);
    } else if (s.size() >= 2 && s[0] == '0') {
        base = 8;
        s.remove_prefix(1);
    }
    std::uint64_t v = 0;
    for (char c : s) {
        int d = base == 16 && isAsciiHex(c) ? hexValue(c) : isAsciiDigit(c) ? c - '0' : -1;
        if (d < 0 || d >= base)
            return false;
        v = v * base + d;
        if (v > 0xFFFFFFFFull)
            return false;
    }
    out = v;
    return true;
}

// An IPv4 host in any of its legacy forms ("127.1", "0x7f.0.0.1"), normalized; false when it is not one.
bool parseIpv4(std::string_view host, std::string& out)
{
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (true) {
        std::size_t j = host.find('.', i);
        parts.push_back(host.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i));
        if (j == std::string_view::npos)
            break;
        i = j + 1;
    }
    if (!parts.empty() && parts.back().empty())
        parts.pop_back();
    if (parts.empty() || parts.size() > 4)
        return false;
    // Only a host whose last part is a number is an IPv4 address.
    std::uint64_t last;
    if (!parseIpv4Part(parts.back(), last))
        return false;
    std::uint64_t value = 0;
    for (std::size_t k = 0; k + 1 < parts.size(); ++k) {
        std::uint64_t v;
        if (!parseIpv4Part(parts[k], v) || v > 255)
            return false;
        value |= v << (8 * (3 - k));
    }
    if (last >= (1ull << (8 * (5 - parts.size()))))
        return false;
    value += last;
    out = std::to_string((value >> 24) & 255) + "." + std::to_string((value >> 16) & 255) + "." +
          std::to_string((value >> 8) & 255) + "." + std::to_string(value & 255);
    return true;
}

bool parseHost(std::string_view input, bool special, std::string& out)
{
    if (!input.empty() && input[0] == '[') {
        if (input.back() != ']')
            return false;
        out = asciiLower(input);
        return true;
    }
    if (!special) {
        out.clear();
        encodeInto(out, input, inC0Set);
        return true;
    }
    std::string decoded = percentDecode(input);
    std::string ascii;
    // Each label: lower-case ASCII, or punycode.
    std::size_t i = 0;
    while (true) {
        std::size_t j = decoded.find('.', i);
        std::string_view label = std::string_view(decoded).substr(i, j == std::string::npos ? std::string::npos : j - i);
        bool nonAscii = false;
        for (char c : label)
            if (static_cast<unsigned char>(c) >= 0x80)
                nonAscii = true;
        if (nonAscii)
            ascii += "xn--" + punycodeEncode(label);
        else
            ascii += asciiLower(label);
        if (j == std::string::npos)
            break;
        ascii += '.';
        i = j + 1;
    }
    for (char c : ascii) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || c == '#' || c == '%' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' || c == '@' ||
            c == '[' || c == '\\' || c == ']' || c == '^' || c == '|' || u == 0x7F)
            return false;
    }
    std::string v4;
    if (parseIpv4(ascii, v4))
        ascii = v4;
    out = std::move(ascii);
    return true;
}

}  // namespace

int defaultPortOf(std::string_view scheme)
{
    if (scheme == "http" || scheme == "ws")
        return 80;
    if (scheme == "https" || scheme == "wss")
        return 443;
    if (scheme == "ftp")
        return 21;
    return -1;
}

static bool isSpecialScheme(std::string_view s)
{
    return s == "http" || s == "https" || s == "ws" || s == "wss" || s == "ftp" || s == "file";
}

bool Url::isSpecial() const { return isSpecialScheme(scheme); }

int Url::effectivePort() const { return port >= 0 ? port : defaultPortOf(scheme); }

std::string percentDecode(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isAsciiHex(s[i + 1]) && isAsciiHex(s[i + 2])) {
            out += char(hexValue(s[i + 1]) * 16 + hexValue(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string formUrlEncode(std::string_view s)
{
    std::string out;
    static const char* hex = "0123456789ABCDEF";
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == ' ')
            out += '+';
        else if (isAsciiAlpha(ch) || isAsciiDigit(ch) || c == '*' || c == '-' || c == '.' || c == '_')
            out += ch;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string formUrlDecode(std::string_view s)
{
    std::string plus(s);
    for (char& c : plus)
        if (c == '+')
            c = ' ';
    return percentDecode(plus);
}

std::string punycodeEncode(std::string_view utf8Label)
{
    std::vector<std::uint32_t> input;
    for (std::size_t i = 0; i < utf8Label.size();) {
        std::uint32_t cp = nextCodePoint(utf8Label, i);
        // A simple case mapping of the Latin-1, Greek and Cyrillic capitals; the IDNA table does more.
        if ((cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) || (cp >= 0x391 && cp <= 0x3AB))
            cp += 0x20;
        else if (cp >= 0x410 && cp <= 0x42F)
            cp += 0x20;
        else if (cp >= 0x400 && cp <= 0x40F)
            cp += 0x50;
        else if (cp < 0x80)
            cp = static_cast<unsigned char>(toAsciiLower(char(cp)));
        input.push_back(cp);
    }
    const std::uint32_t base = 36, tmin = 1, tmax = 26, skew = 38, damp = 700;
    std::string out;
    std::uint32_t n = 128, delta = 0, bias = 72;
    std::size_t h = 0;
    for (std::uint32_t c : input)
        if (c < 0x80) {
            out += char(c);
            ++h;
        }
    const std::size_t b = h;
    if (b > 0)
        out += '-';
    auto digit = [](std::uint32_t d) { return char(d < 26 ? 'a' + d : '0' + d - 26); };
    auto adapt = [&](std::uint32_t d, std::size_t points, bool first) {
        d = first ? d / damp : d / 2;
        d += d / std::uint32_t(points);
        std::uint32_t k = 0;
        while (d > ((base - tmin) * tmax) / 2) {
            d /= base - tmin;
            k += base;
        }
        return k + (base - tmin + 1) * d / (d + skew);
    };
    while (h < input.size()) {
        std::uint32_t m = 0xFFFFFFFF;
        for (std::uint32_t c : input)
            if (c >= n && c < m)
                m = c;
        delta += (m - n) * std::uint32_t(h + 1);
        n = m;
        for (std::uint32_t c : input) {
            if (c < n)
                ++delta;
            if (c == n) {
                std::uint32_t q = delta;
                for (std::uint32_t k = base;; k += base) {
                    std::uint32_t t = k <= bias ? tmin : k >= bias + tmax ? tmax : k - bias;
                    if (q < t)
                        break;
                    out += digit(t + (q - t) % (base - t));
                    q = (q - t) / (base - t);
                }
                out += digit(q);
                bias = adapt(delta, h + 1, h == b);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    return out;
}

Url Url::parse(std::string_view input, std::string_view base)
{
    Url b = parse(base, nullptr);
    return parse(input, b.valid ? &b : nullptr);
}

Url Url::parse(std::string_view raw, const Url* base)
{
    Url url;
    // Leading and trailing C0 controls and spaces go; tabs and newlines inside go too.
    while (!raw.empty() && isC0OrSpace(raw.front()))
        raw.remove_prefix(1);
    while (!raw.empty() && isC0OrSpace(raw.back()))
        raw.remove_suffix(1);
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw)
        if (c != '\t' && c != '\n' && c != '\r')
            clean += c;
    std::string_view s = clean;

    // The scheme.
    std::size_t colon = std::string_view::npos;
    if (!s.empty() && isAsciiAlpha(s[0])) {
        std::size_t i = 1;
        while (i < s.size() && (isAsciiAlpha(s[i]) || isAsciiDigit(s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.'))
            ++i;
        if (i < s.size() && s[i] == ':')
            colon = i;
    }

    std::string_view rest;
    bool relative = false;
    if (colon != std::string_view::npos) {
        url.scheme = asciiLower(s.substr(0, colon));
        rest = s.substr(colon + 1);
        // "http:foo" with a base of the same special scheme is relative.
        if (url.isSpecial() && url.scheme != "file" && base && base->scheme == url.scheme &&
            (rest.empty() || (rest[0] != '/' && rest[0] != '\\'))) {
            relative = true;
        }
    } else {
        if (!base)
            return url;
        url.scheme = base->scheme;
        rest = s;
        relative = true;
    }

    const bool special = url.isSpecial();
    auto isSlash = [&](char c) { return c == '/' || (special && c == '\\'); };

    // Split off the fragment and the query of what remains.
    auto takeQueryAndFragment = [&](std::string_view& part) {
        std::size_t hashAt = part.find('#');
        if (hashAt != std::string_view::npos) {
            url.hasFragment = true;
            encodeInto(url.fragment, part.substr(hashAt + 1), inFragmentSet);
            part = part.substr(0, hashAt);
        }
        std::size_t q = part.find('?');
        if (q != std::string_view::npos) {
            url.hasQuery = true;
            encodeInto(url.query, part.substr(q + 1), special ? inSpecialQuerySet : inQuerySet);
            part = part.substr(0, q);
        }
    };

    auto parseAuthority = [&](std::string_view& part) -> bool {
        std::size_t end = 0;
        while (end < part.size() && !isSlash(part[end]) && part[end] != '?' && part[end] != '#')
            ++end;
        std::string_view authority = part.substr(0, end);
        part = part.substr(end);
        std::size_t at = authority.rfind('@');
        if (at != std::string_view::npos) {
            std::string_view userinfo = authority.substr(0, at);
            std::size_t c = userinfo.find(':');
            encodeInto(url.username, userinfo.substr(0, c), inUserinfoSet);
            if (c != std::string_view::npos)
                encodeInto(url.password, userinfo.substr(c + 1), inUserinfoSet);
            authority = authority.substr(at + 1);
        }
        std::string_view hostPart = authority;
        std::size_t portColon = std::string_view::npos;
        if (!authority.empty() && authority[0] == '[') {
            std::size_t close = authority.find(']');
            if (close == std::string_view::npos)
                return false;
            if (close + 1 < authority.size() && authority[close + 1] == ':')
                portColon = close + 1;
        } else {
            portColon = authority.find(':');  // (the port starts at the first colon: "h:1:2" has no valid port)
        }
        if (portColon != std::string_view::npos) {
            hostPart = authority.substr(0, portColon);
            std::string_view portText = authority.substr(portColon + 1);
            if (!portText.empty()) {
                long p = 0;
                for (char c : portText) {
                    if (!isAsciiDigit(c))
                        return false;
                    p = p * 10 + (c - '0');
                    if (p > 65535)
                        return false;
                }
                url.port = int(p) == defaultPortOf(url.scheme) ? -1 : int(p);
            }
        }
        if (hostPart.empty() && special && url.scheme != "file")
            return false;
        if (!parseHost(hostPart, special, url.host))
            return false;
        if (url.scheme == "file" && url.host == "localhost")
            url.host.clear();
        url.hasAuthority = true;
        return true;
    };

    std::vector<std::string> segments;
    if (!relative) {
        std::string_view part = rest;
        takeQueryAndFragment(part);
        if (special || (part.size() >= 2 && part[0] == '/' && part[1] == '/')) {
            if (special) {
                while (!part.empty() && isSlash(part[0]))
                    part.remove_prefix(1);
                if (url.scheme == "file" && rest.size() >= 2 && isSlash(rest[0]) && isSlash(rest[1]) && rest.size() >= 3 &&
                    isSlash(rest[2])) {
                    // "file:///path": an empty host.
                    url.hasAuthority = true;
                    appendPath(segments, part, true, true);
                    url.path = joinPath(segments);
                    url.valid = true;
                    return url;
                }
            } else {
                part.remove_prefix(2);
            }
            if (!parseAuthority(part))
                return Url();
            if (!part.empty() && isSlash(part[0]))
                part.remove_prefix(1);
            else if (part.empty() && !special) {
                url.valid = true;
                return url;
            }
            appendPath(segments, part, special, url.scheme == "file");
            url.path = joinPath(segments);
        } else if (!part.empty() && part[0] == '/') {
            appendPath(segments, part.substr(1), false, false);
            url.path = joinPath(segments);
        } else {
            url.opaquePath = true;
            encodeInto(url.path, part, inC0Set);
        }
        url.valid = true;
        return url;
    }

    // Relative to the base.
    if (base->opaquePath && !(rest.size() && rest[0] == '#'))
        return Url();
    url.scheme = base->scheme;
    std::string_view part = rest;
    if (part.size() >= 2 && isSlash(part[0]) && isSlash(part[1])) {
        takeQueryAndFragment(part);
        part.remove_prefix(2);
        if (!parseAuthority(part))
            return Url();
        if (!part.empty() && isSlash(part[0]))
            part.remove_prefix(1);
        appendPath(segments, part, special, url.scheme == "file");
        url.path = joinPath(segments);
        url.valid = true;
        return url;
    }
    url.username = base->username;
    url.password = base->password;
    url.host = base->host;
    url.port = base->port;
    url.hasAuthority = base->hasAuthority;
    url.opaquePath = base->opaquePath;
    if (part.empty()) {
        url.path = base->path;
        url.hasQuery = base->hasQuery;
        url.query = base->query;
        url.valid = true;
        return url;
    }
    if (part[0] == '#') {
        url.path = base->path;
        url.hasQuery = base->hasQuery;
        url.query = base->query;
        takeQueryAndFragment(part);
        url.valid = true;
        return url;
    }
    takeQueryAndFragment(part);
    if (rest[0] == '?') {
        url.path = base->path;
        url.valid = true;
        return url;
    }
    if (isSlash(part.empty() ? 0 : part[0])) {
        appendPath(segments, part.substr(1), special, url.scheme == "file");
    } else {
        segments = splitPath(base->path);
        if (!segments.empty())
            segments.pop_back();
        appendPath(segments, part, special, url.scheme == "file");
    }
    url.path = joinPath(segments);
    url.valid = true;
    return url;
}

std::string Url::hostPort() const
{
    if (port >= 0)
        return host + ":" + std::to_string(port);
    return host;
}

std::string Url::pathAndQuery() const
{
    std::string out = path.empty() ? "/" : path;
    if (hasQuery) {
        out += '?';
        out += query;
    }
    return out;
}

std::string Url::withoutFragment() const
{
    if (!valid)
        return std::string();
    std::string out = scheme + ":";
    if (hasAuthority) {
        out += "//";
        if (!username.empty() || !password.empty()) {
            out += username;
            if (!password.empty())
                out += ":" + password;
            out += "@";
        }
        out += hostPort();
    } else if (!opaquePath && path.size() >= 2 && path[0] == '/' && path[1] == '/') {
        out += "/.";
    }
    out += path;
    if (hasQuery)
        out += "?" + query;
    return out;
}

std::string Url::href() const
{
    std::string out = withoutFragment();
    if (valid && hasFragment)
        out += "#" + fragment;
    return out;
}

std::string Url::origin() const
{
    if (scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" || scheme == "ftp")
        return scheme + "://" + hostPort();
    if (scheme == "blob") {
        Url inner = parse(path);
        if (inner.valid && inner.isHttp())
            return inner.origin();
    }
    return "null";
}

}  // namespace webkit
