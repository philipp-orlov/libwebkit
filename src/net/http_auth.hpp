// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The login of HTTP (WEBKIT_WITH_HTTP_AUTH): Basic (RFC 7617) and Digest (RFC 7616: MD5 and SHA-256, qop auth). The
// network thread uses it. No store keeps the names and the passwords: they go with the fetcher.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace webkit {

/// A challenge of a WWW-Authenticate header.
struct HttpChallenge
{
    std::string scheme;  ///< lower case
    std::map<std::string, std::string> parameters;  ///< names in lower case, values without quotes
    std::string parameter(const std::string& name) const
    {
        const auto it = parameters.find(name);
        return it == parameters.end() ? std::string() : it->second;
    }
};

/// The challenges of a header value: there can be more than one, with commas.
std::vector<HttpChallenge> parseChallenges(std::string_view value);
/// The strongest challenge that the engine can answer: Digest with SHA-256, Digest with MD5, Basic. None: nullopt.
std::optional<HttpChallenge> chooseChallenge(const std::vector<HttpChallenge>& challenges);

/// A name and a password for a realm of an origin.
struct HttpLogin
{
    HttpChallenge challenge;
    std::string user, password;
    std::string path;     ///< the folder of the first request: the requests under it send the login with no challenge
    unsigned count = 0;   ///< Digest: the requests with this nonce
};

/// The value of the Authorization header. `target`: the path and the query. `cnonce`: the random text of a Digest.
std::string authorizationFor(HttpLogin& login, const std::string& method, const std::string& target, const std::string& cnonce);

/// The logins of a fetcher: by origin and realm.
class HttpLogins
{
public:
    /// The login that a request to `path` sends before a challenge; null: none.
    HttpLogin* forPath(const std::string& origin, const std::string& path);
    HttpLogin* find(const std::string& origin, const std::string& realm);
    void set(const std::string& origin, HttpLogin login);
    void remove(const std::string& origin, const std::string& realm) { logins_.erase({origin, realm}); }

private:
    std::map<std::pair<std::string, std::string>, HttpLogin> logins_;
};

}  // namespace webkit
