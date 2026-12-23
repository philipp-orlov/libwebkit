// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/http_auth.hpp"

#include <cstdint>
#include <cstdio>

#include <http/base64.hpp>

#include "base/string.hpp"
#include "hash/digests.hpp"
#include "hash/md5.hpp"

namespace webkit {

namespace {

bool isTokenChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c != '\0' && std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos);
}

std::string hex(const std::uint8_t* data, std::size_t size)
{
    std::string out;
    for (std::size_t i = 0; i < size; ++i) {
        out += "0123456789abcdef"[data[i] >> 4];
        out += "0123456789abcdef"[data[i] & 15];
    }
    return out;
}

std::string digest(bool sha256, const std::string& text)
{
    std::uint8_t out[32];
    if (sha256) {
        hash::Sha256 h;
        h.update(text.data(), text.size());
        h.finish(out);
        return hex(out, 32);
    }
    hash::Md5 h;
    h.update(text.data(), text.size());
    h.finish(out);
    return hex(out, 16);
}

std::string quotedText(std::string_view s)
{
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out + "\"";
}

/// The algorithm of a Digest without "-sess": "md5", "sha-256", or empty for one that the engine does not have.
std::string algorithmOf(const HttpChallenge& c, bool& session)
{
    std::string name = asciiLower(c.parameter("algorithm"));
    session = name.size() > 5 && name.compare(name.size() - 5, 5, "-sess") == 0;
    if (session)
        name.resize(name.size() - 5);
    return name.empty() ? "md5" : name == "md5" || name == "sha-256" ? name : std::string();
}

/// The list of a qop has "auth".
bool hasAuth(const std::string& qop)
{
    std::size_t i = 0;
    while (i <= qop.size()) {
        const std::size_t end = std::min(qop.find(',', i), qop.size());
        std::string_view word = std::string_view(qop).substr(i, end - i);
        while (!word.empty() && word.front() == ' ')
            word.remove_prefix(1);
        while (!word.empty() && word.back() == ' ')
            word.remove_suffix(1);
        if (equalsIgnoringCase(word, "auth"))
            return true;
        i = end + 1;
    }
    return false;
}

int strength(const HttpChallenge& c)
{
    if (c.scheme == "basic")
        return 1;
    if (c.scheme != "digest" || c.parameter("nonce").empty())
        return 0;
    const std::string qop = c.parameter("qop");
    if (!qop.empty() && !hasAuth(qop))
        return 0;
    bool session = false;
    const std::string algorithm = algorithmOf(c, session);
    return algorithm.empty() ? 0 : algorithm == "sha-256" ? 3 : 2;
}

}  // namespace

std::vector<HttpChallenge> parseChallenges(std::string_view s)
{
    std::vector<HttpChallenge> out;
    std::size_t i = 0;
    const auto spaces = [&] {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
            ++i;
    };
    const auto token = [&] {
        const std::size_t start = i;
        while (i < s.size() && isTokenChar(s[i]))
            ++i;
        return std::string(s.substr(start, i - start));
    };
    while (i < s.size()) {
        spaces();
        if (i < s.size() && s[i] == ',') {
            ++i;
            continue;
        }
        const std::string name = token();
        if (name.empty())
            break;
        spaces();
        if (i < s.size() && s[i] == '=' && !out.empty()) {
            // A parameter of the last challenge.
            ++i;
            spaces();
            std::string value;
            if (i < s.size() && s[i] == '"') {
                for (++i; i < s.size() && s[i] != '"'; ++i) {
                    if (s[i] == '\\' && i + 1 < s.size())
                        ++i;
                    value += s[i];
                }
                if (i < s.size())
                    ++i;
            } else {
                value = token();
            }
            out.back().parameters.emplace(asciiLower(name), value);
        } else {
            HttpChallenge c;
            c.scheme = asciiLower(name);
            out.push_back(std::move(c));
            // (The token68 of another scheme, "Negotiate abc==": the engine does not use it.)
            const std::size_t at = i;
            const std::string word = token();
            std::size_t end = i;
            while (end < s.size() && (s[end] == '=' || s[end] == '/'))
                ++end;
            const bool token68 = !word.empty() && (end == s.size() || s[end] == ',') ;
            i = token68 ? end : at;
        }
    }
    return out;
}

std::optional<HttpChallenge> chooseChallenge(const std::vector<HttpChallenge>& challenges)
{
    const HttpChallenge* best = nullptr;
    for (const HttpChallenge& c : challenges)
        if (strength(c) > (best ? strength(*best) : 0))
            best = &c;
    return best ? std::optional<HttpChallenge>(*best) : std::nullopt;
}

std::string authorizationFor(HttpLogin& login, const std::string& method, const std::string& target, const std::string& cnonce)
{
    const HttpChallenge& c = login.challenge;
    if (c.scheme == "basic") {
        const std::string text = login.user + ":" + login.password;
        return "Basic " + http::base64Encode(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    }
    bool session = false;
    const bool sha256 = algorithmOf(c, session) == "sha-256";
    const std::string realm = c.parameter("realm"), nonce = c.parameter("nonce");
    const bool qop = !c.parameter("qop").empty();
    char nc[9];
    std::snprintf(nc, sizeof nc, "%08x", ++login.count);
    std::string a1 = digest(sha256, login.user + ":" + realm + ":" + login.password);
    if (session)
        a1 = digest(sha256, a1 + ":" + nonce + ":" + cnonce);
    const std::string a2 = digest(sha256, method + ":" + target);
    const std::string response = digest(sha256, a1 + ":" + nonce + ":" + (qop ? std::string(nc) + ":" + cnonce + ":auth:" : std::string()) + a2);
    std::string out = "Digest username=" + quotedText(login.user) + ", realm=" + quotedText(realm) + ", nonce=" + quotedText(nonce) + ", uri=" + quotedText(target) +
                      ", response=\"" + response + "\"";
    if (!c.parameter("algorithm").empty())
        out += ", algorithm=" + c.parameter("algorithm");
    if (!c.parameter("opaque").empty())
        out += ", opaque=" + quotedText(c.parameter("opaque"));
    if (qop)
        out += ", qop=auth, nc=" + std::string(nc);
    if (qop || session)
        out += ", cnonce=\"" + cnonce + "\"";
    return out;
}

HttpLogin* HttpLogins::forPath(const std::string& origin, const std::string& path)
{
    HttpLogin* best = nullptr;
    for (auto it = logins_.lower_bound({origin, std::string()}); it != logins_.end() && it->first.first == origin; ++it)
        if (path.compare(0, it->second.path.size(), it->second.path) == 0 && (!best || it->second.path.size() > best->path.size()))
            best = &it->second;
    return best;
}

HttpLogin* HttpLogins::find(const std::string& origin, const std::string& realm)
{
    const auto it = logins_.find({origin, realm});
    return it == logins_.end() ? nullptr : &it->second;
}

void HttpLogins::set(const std::string& origin, HttpLogin login)
{
    const std::string realm = login.challenge.parameter("realm");
    logins_[{origin, realm}] = std::move(login);
}

}  // namespace webkit
