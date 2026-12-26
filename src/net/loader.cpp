// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "net/loader.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

#include <http/base64.hpp>
#include <http/client.hpp>
#include <http/dns.hpp>
#include <net/io_loop.hpp>

#ifdef WEBKIT_WITH_ZIP
#include <zip/zip.hpp>
#endif

#include "base/string.hpp"
#include "net/blocklist.hpp"
#include "net/cookies.hpp"
#include "net/hsts.hpp"
#if WEBKIT_WITH_HTTP_AUTH
#include "crypt/random.hpp"
#include "net/http_auth.hpp"
#endif
#include "net/public_suffix.hpp"
#include "net/tracking_params.hpp"
#include "webkit/platform.hpp"

namespace webkit {

namespace {

constexpr std::size_t kMaxBody = std::size_t(512) << 20;
constexpr int kMaxRedirects = 20;

/// Tracker blocking: the request goes from a third party to a host of its list, and is no top-level navigation.
bool blockedAsTracker(const ResourceRequest& rq)
{
    if (!rq.trackers || rq.topLevelNavigation || !rq.url.isHttp() || !rq.trackers->blocks(rq.url.host))
        return false;
    return rq.firstParty.empty() || registrableDomain(rq.firstParty) != registrableDomain(rq.url.host);
}

/// With WEBKIT_REQUEST_LOG in the environment: one line on stderr for each request that goes to the network.
void logRequest(const std::string& method, const Url& url)
{
    static const bool logRequests = std::getenv("WEBKIT_REQUEST_LOG") != nullptr;
    if (logRequests)
        std::fprintf(stderr, "[request] %s %s\n", method.c_str(), url.href().c_str());
}

}  // namespace

void splitContentType(std::string_view value, std::string& mime, std::string& charset)
{
    const std::size_t semi = value.find(';');
    mime = asciiLower(trimSpace(value.substr(0, semi)));
    if (semi == std::string_view::npos)
        return;
    std::string_view params = value.substr(semi + 1);
    std::size_t at = 0;
    while (at < params.size()) {
        std::size_t next = params.find(';', at);
        std::string_view p = trimSpace(params.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (startsWithIgnoringCase(p, "charset=")) {
            std::string_view v = trimSpace(p.substr(8));
            if (v.size() >= 2 && (v.front() == '"' || v.front() == '\''))
                v = v.substr(1, v.size() - 2);
            charset = asciiLower(v);
        }
        if (next == std::string_view::npos)
            break;
        at = next + 1;
    }
}

namespace {

std::string decodeBase64(std::string_view s)
{
    std::string out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+' || c == '-')
            v = 62;
        else if (c == '/' || c == '_')
            v = 63;
        else
            continue;
        acc = (acc << 6) | std::uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += char((acc >> bits) & 0xFF);
        }
    }
    return out;
}

ResourceResponse dataUrl(const Url& url)
{
    ResourceResponse r;
    r.url = url;
    std::string all = url.path + (url.hasQuery ? "?" + url.query : "");
    const std::size_t comma = all.find(',');
    if (comma == std::string::npos) {
        r.error = "bad data: URL";
        return r;
    }
    std::string meta = all.substr(0, comma);
    const bool base64 = meta.size() >= 7 && equalsIgnoringCase(std::string_view(meta).substr(meta.size() - 7), ";base64");
    if (base64)
        meta.resize(meta.size() - 7);
    splitContentType(meta.empty() ? "text/plain;charset=US-ASCII" : meta, r.mimeType, r.charset);
    if (r.mimeType.empty())
        r.mimeType = "text/plain";
    std::string data = percentDecode(std::string_view(all).substr(comma + 1));
    r.body = base64 ? decodeBase64(data) : std::move(data);
    r.status = 200;
    r.statusText = "OK";
    return r;
}

ResourceResponse fileUrl(const Url& url)
{
    ResourceResponse r;
    r.url = url;
    const std::string path = percentDecode(url.path);
#ifdef _WIN32
    // (file:///C:/dir/a.html is the file C:/dir/a.html; the path is UTF-8, which only the wide API of Windows reads.)
    const bool drive = path.size() >= 3 && path[0] == '/' && std::isalpha(static_cast<unsigned char>(path[1])) && path[2] == ':';
    std::ifstream in(std::filesystem::u8path(drive ? path.substr(1) : path), std::ios::binary);
#else
    std::ifstream in(path, std::ios::binary);
#endif
    if (!in) {
        r.error = "cannot open " + path;
        return r;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    r.body = ss.str();
    r.mimeType = mimeTypeForPath(path);
    r.status = 200;
    r.statusText = "OK";
    return r;
}

bool decodeBody(std::string_view encoding, std::string& body, std::string& error)
{
    const std::string e = asciiLower(trimSpace(encoding));
    if (e.empty() || e == "identity")
        return true;
#ifdef WEBKIT_WITH_ZIP
    zip::Format format;
    if (e == "gzip" || e == "x-gzip")
        format = zip::Format::Gzip;
    else if (e == "deflate")
        format = zip::Format::Auto;
    else if (e == "br" && zip::brotliAvailable())
        format = zip::Format::Brotli;
    else if (e == "zstd" && zip::zstdAvailable())
        format = zip::Format::Zstd;
    else {
        error = "unknown content encoding " + e;
        return false;
    }
    zip::Options options;
    options.maxOutput = kMaxBody;
    std::string out;
    if (zip::inflate(format, body, out, options) == zip::Status::Error) {
        // deflate is zlib by the standard, raw by some servers.
        out.clear();
        if (e != "deflate" || zip::inflate(zip::Format::Raw, body, out, options) == zip::Status::Error) {
            error = "bad " + e + " data";
            return false;
        }
    }
    body = std::move(out);
    return true;
#else
    error = "no decoder for " + e;
    return false;
#endif
}

std::string acceptEncoding()
{
#ifdef WEBKIT_WITH_ZIP
    std::string s = "gzip, deflate";
    if (zip::brotliAvailable())
        s += ", br";
    return s;
#else
    return "identity";
#endif
}

}  // namespace

std::string ResourceResponse::header(std::string_view name) const
{
    for (const auto& h : headers)
        if (equalsIgnoringCase(h.first, name))
            return h.second;
    return {};
}

std::string mimeTypeForPath(std::string_view path)
{
    static const std::pair<const char*, const char*> types[] = {
        {".html", "text/html"},       {".htm", "text/html"},        {".xhtml", "application/xhtml+xml"},
        {".css", "text/css"},         {".js", "text/javascript"},   {".mjs", "text/javascript"},
        {".json", "application/json"}, {".txt", "text/plain"},      {".xml", "text/xml"},
        {".svg", "image/svg+xml"},    {".png", "image/png"},        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},      {".gif", "image/gif"},        {".webp", "image/webp"},
        {".ico", "image/x-icon"},     {".bmp", "image/bmp"},        {".avif", "image/avif"},
        {".woff", "font/woff"},       {".woff2", "font/woff2"},     {".ttf", "font/ttf"},
        {".otf", "font/otf"},         {".pdf", "application/pdf"},
    };
    const std::size_t dot = path.rfind('.');
    if (dot != std::string_view::npos) {
        const std::string ext = asciiLower(path.substr(dot));
        for (const auto& t : types)
            if (ext == t.first)
                return t.second;
    }
    return "application/octet-stream";
}

bool refusedByNosniff(const ResourceResponse& response, bool script)
{
    if (!equalsIgnoringCase(trimSpace(response.header("x-content-type-options")), "nosniff"))
        return false;
    const std::string& type = response.mimeType;
    if (!script)
        return type != "text/css";
    static const std::string_view types[] = {"text/javascript", "application/javascript", "application/x-javascript", "text/ecmascript",
                                             "application/ecmascript", "application/x-ecmascript", "text/x-javascript", "text/x-ecmascript",
                                             "text/jscript", "text/livescript"};
    for (std::string_view t : types)
        if (type == t)
            return false;
    return type.rfind("text/javascript1.", 0) != 0;
}

std::string decodeText(std::string_view bytes, std::string_view charset, bool html)
{
    auto utf16 = [&](std::string_view b, bool little) {
        std::string out;
        for (std::size_t i = 0; i + 1 < b.size(); i += 2) {
            std::uint32_t u = little ? std::uint8_t(b[i]) | std::uint8_t(b[i + 1]) << 8 : std::uint8_t(b[i]) << 8 | std::uint8_t(b[i + 1]);
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < b.size()) {
                const std::uint32_t lo = little ? std::uint8_t(b[i + 2]) | std::uint8_t(b[i + 3]) << 8
                                                : std::uint8_t(b[i + 2]) << 8 | std::uint8_t(b[i + 3]);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
            }
            appendUtf8(out, u >= 0xD800 && u < 0xE000 ? 0xFFFD : u);
        }
        return out;
    };
    if (bytes.size() >= 3 && bytes.substr(0, 3) == "\xEF\xBB\xBF")
        return sanitizeUtf8(bytes.substr(3));
    if (bytes.size() >= 2 && bytes.substr(0, 2) == "\xFF\xFE")
        return utf16(bytes.substr(2), true);
    if (bytes.size() >= 2 && bytes.substr(0, 2) == "\xFE\xFF")
        return utf16(bytes.substr(2), false);
    std::string cs = asciiLower(charset);
    if (cs.empty() && html) {
        // <meta charset=x> or <meta http-equiv content="...; charset=x"> in the first 1024 bytes.
        const std::string head = asciiLower(bytes.substr(0, 1024));
        std::size_t at = head.find("charset=");
        if (at != std::string::npos) {
            at += 8;
            while (at < head.size() && (head[at] == '"' || head[at] == '\'' || head[at] == ' '))
                ++at;
            std::size_t end = at;
            while (end < head.size() && (isAsciiAlpha(head[end]) || isAsciiDigit(head[end]) || head[end] == '-' || head[end] == '_'))
                ++end;
            cs = head.substr(at, end - at);
        }
    }
    if (cs == "utf-16le" || cs == "utf-16")
        return utf16(bytes, true);
    if (cs == "utf-16be")
        return utf16(bytes, false);
    if (cs == "iso-8859-1" || cs == "latin1" || cs == "windows-1252" || cs == "cp1252" || cs == "us-ascii" ||
        cs == "ascii" || cs == "iso8859-1" || cs == "l1") {
        // The web reads all of them as windows-1252.
        static const std::uint16_t high[32] = {0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                               0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D,   0x017D, 0x8F,
                                               0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                               0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178};
        std::string out;
        out.reserve(bytes.size());
        for (char ch : bytes) {
            const std::uint8_t c = std::uint8_t(ch);
            appendUtf8(out, c >= 0x80 && c < 0xA0 ? high[c - 0x80] : c);
        }
        return out;
    }
    return sanitizeUtf8(bytes);
}

// The network thread: an IoLoop with an http::Client.
namespace {

struct TestNetwork
{
    std::vector<std::pair<std::string, std::string>> hostAddresses;
    std::string caFile;
};

TestNetwork& testNetwork()
{
    static TestNetwork n;
    return n;
}

}  // namespace

void Loader::setTestNetwork(std::vector<std::pair<std::string, std::string>> hostAddresses, std::string caFile)
{
    testNetwork() = TestNetwork{std::move(hostAddresses), std::move(caFile)};
}


struct NetworkFetcher::Network
{
    net::IoLoop loop;
    std::unique_ptr<http::Client> client;
    std::thread thread;
    std::unordered_map<std::uint64_t, std::uint64_t> active;  ///< load id → http id; on the network thread only
    std::unordered_map<std::uint64_t, std::uint64_t> sockets;  ///< WebSocket id → http id; on the network thread only

#if WEBKIT_WITH_HTTP_AUTH
    HttpLogins logins;  ///< (all three on the network thread only)
    /// The loads that wait for a login of the user, by origin and realm: one question for all of them.
    std::map<std::pair<std::string, std::string>, std::vector<std::pair<std::uint64_t, std::function<void(bool)>>>> asking;
    std::set<std::uint64_t> waiting;  ///< the ids of these loads, without the canceled ones

    /// The user answered (`ok`): the loads go on.
    void answered(const std::pair<std::string, std::string>& space, bool ok)
    {
        const auto it = asking.find(space);
        if (it == asking.end())
            return;
        const auto loads = std::move(it->second);
        asking.erase(it);
        for (const auto& [id, go] : loads)
            go(waiting.erase(id) > 0 && ok);
    }
#endif

    Url doh;  ///< the resolver of DNS over HTTPS; not valid: the system resolver

    Network(const std::string& dohUrl, const std::string& dohAddress) : loop(4096, 4096)
    {
        // HTTP/2 where the server takes it (ALPN): the requests to one origin share one connection.
        http::ClientOptions options;
        options.http2 = true;
        options.hostAddresses = testNetwork().hostAddresses;
        options.caFile = testNetwork().caFile;
        if (!dohUrl.empty()) {
            doh = Url::parse(dohUrl);
            if (doh.valid && (doh.scheme == "https" || doh.scheme == "http") && !doh.host.empty()) {
                // The name of the resolver has the address of the configuration; the other names go to the resolver.
                // (Later on the loop: the hook runs inside the client.)
                options.hostAddresses.emplace_back(doh.host, dohAddress);
                options.resolve = [this](const std::string& host, std::function<void(int, std::string)> done) {
                    loop.post([this, host, done = std::move(done)] { dohLookup(host, http::kDnsTypeA, done); });
                };
            } else {
                // (A resolver address that is not valid: no load gets a name, rather than one that goes to the system.)
                options.resolve = [](const std::string&, std::function<void(int, std::string)> done) {
                    done(EHOSTUNREACH, "the address of the encrypted DNS resolver is not valid");
                };
            }
        }
        client = std::make_unique<http::Client>(loop, std::move(options));
        thread = std::thread([this] { loop.run(); });
    }

    /// Ask the resolver for the records of `type` of `host` (GET with ?dns=, RFC 8484); after A comes AAAA.
    void dohLookup(const std::string& host, int type, std::function<void(int, std::string)> done)
    {
        const std::string query = http::dnsQuery(host, type);
        if (query.empty()) {
            done(EHOSTUNREACH, "not a valid host name");
            return;
        }
        std::string encoded = http::base64Encode(reinterpret_cast<const std::uint8_t*>(query.data()), query.size());
        for (char& ch : encoded)
            ch = ch == '+' ? '-' : ch == '/' ? '_' : ch;
        while (!encoded.empty() && encoded.back() == '=')
            encoded.pop_back();
        http::ClientRequest request;
        request.host = doh.host;
        request.port = std::uint16_t(doh.effectivePort());
        request.tls = doh.scheme == "https";
        request.target = (doh.path.empty() ? "/" : doh.path) + "?" + (doh.query.empty() ? "" : doh.query + "&") + "dns=" + encoded;
        request.headers = {{"Accept", "application/dns-message"}};
        request.timeout = std::chrono::milliseconds(10000);
        auto status = std::make_shared<int>(0);
        auto body = std::make_shared<std::string>();
        http::ClientHandlers handlers;
        handlers.onHead = [status](http::ClientResponseHead&& head) { *status = head.status; };
        handlers.onBody = [body](std::string_view chunk) {
            if (body->size() < 65536)
                body->append(chunk);
        };
        handlers.onEnd = [this, host, type, done, status, body] {
            const std::vector<std::string> addresses = *status == 200 ? http::dnsAddresses(*body, type) : std::vector<std::string>();
            if (!addresses.empty())
                done(0, addresses.front());
            else if (type == http::kDnsTypeA)
                dohLookup(host, http::kDnsTypeAAAA, done);
            else
                done(EHOSTUNREACH, "the encrypted DNS resolver has no address for the name");
        };
        handlers.onError = [done](int code, std::string message) { done(code, "the encrypted DNS resolver did not answer: " + message); };
        client->request(std::move(request), std::move(handlers));
    }

    ~Network()
    {
        loop.post([this] {
#if WEBKIT_WITH_HTTP_AUTH
            while (!asking.empty())
                answered(asking.begin()->first, false);
#endif
            client.reset();
            loop.stop();
        });
        thread.join();
    }
};

Loader::Loader(platform::RunLoop& mainLoop, std::shared_ptr<ResourceFetcher> fetcher)
    : main_(mainLoop), fetcher_(std::move(fetcher)), alive_(std::make_shared<bool>(true)),
      pending_(std::make_shared<std::unordered_map<std::uint64_t, std::function<void(ResourceResponse&&)>>>()),
      sockets_(std::make_shared<std::unordered_map<std::uint64_t, WebSocketEvents>>())
{
    userAgent_ = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko)";
}

Loader::~Loader()
{
    *alive_ = false;
    pending_->clear();
#if WEBKIT_WITH_EVENT_STREAMS
    for (const auto& s : *streams_)
        fetcher_->cancel(s.first);
    streams_->clear();
#endif
    for (const auto& s : *sockets_)
        closeWebSocket(s.first, 1001, {});
    sockets_->clear();
}

void Loader::setUserAgent(std::string userAgent) { userAgent_ = std::move(userAgent); }

namespace {

/// The id of a load, the same in no two loaders: loaders share a network thread.
std::uint64_t newLoadId()
{
    static std::atomic<std::uint64_t> next{0};
    return ++next;
}

struct Exchange
{
    std::uint64_t id;
    ResourceRequest request;
    ResourceResponse response;
    std::string encoding;
    int redirects = 0;
    std::function<void(ResourceResponse&&)> done;
    std::shared_ptr<BodyStream> stream;  ///< the body goes here (streamIf), and done has run
#if WEBKIT_WITH_EVENT_STREAMS
    bool streamed = false;               ///< the body goes to request.onBody, and done has run
#endif
#if WEBKIT_WITH_HTTP_AUTH
    std::optional<HttpChallenge> challenge;  ///< of this response, when a login can answer it
    std::string sentUser, sentPassword;      ///< the login that the last request had
    bool sent = false;
    bool triedUrl = false;                   ///< the login of the URL ("https://name:password@host/")
    int failures = 0;
    int attempts = 0;                        ///< the requests again with a known login
#endif
};

#if WEBKIT_WITH_HTTP_AUTH
/// A login goes only with a navigation of the main frame and to the site of the page: a third party cannot know the
/// user by it, and its question would look as one of the page.
bool canAuthenticate(const ResourceRequest& rq)
{
    if (!rq.credentials || !(rq.topLevelNavigation || rq.firstParty.empty() || registrableDomain(rq.firstParty) == registrableDomain(rq.url.host)))
        return false;
    for (const auto& h : rq.headers)
        if (equalsIgnoringCase(h.first, "authorization"))
            return false;
    return true;
}

std::string randomHex()
{
    std::uint8_t bytes[16];
    crypto::randomBytes(bytes, sizeof bytes);
    std::string out;
    for (const std::uint8_t b : bytes) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}
#endif

}  // namespace

namespace {

#if WEBKIT_WITH_EVENT_STREAMS
/// A body that a page reads as it comes: events, and lines of JSON.
bool isEventStream(const std::string& mimeType)
{
    return mimeType == "text/event-stream" || mimeType == "application/x-ndjson" || mimeType == "application/ndjson" || mimeType == "application/jsonl";
}
#endif

std::string referrerPolicyName(ReferrerPolicy policy)
{
    switch (policy) {
    case ReferrerPolicy::NoReferrer: return "no-referrer";
    case ReferrerPolicy::SameOrigin: return "same-origin";
    case ReferrerPolicy::Origin: return "origin";
    case ReferrerPolicy::StrictOrigin: return "strict-origin";
    default: return std::string();
    }
}

FetchRequest toFetch(ResourceRequest&& rq, const std::string& userAgent)
{
    FetchRequest f;
    f.url = rq.url.href();
    f.method = std::move(rq.method);
    f.headers = std::move(rq.headers);
    f.body = std::move(rq.body);
    f.referrer = std::move(rq.referrer);
    f.referrerPolicy = referrerPolicyName(rq.referrerPolicy);
    f.userAgent = userAgent;
    f.credentials = rq.credentials;
    f.firstParty = std::move(rq.firstParty);
    f.topLevelNavigation = rq.topLevelNavigation;
    f.sameOriginRedirects = rq.sameOriginRedirects;
    f.navigation = rq.navigation;
    f.timeoutMs = rq.timeoutMs;
    f.stream = rq.stream;
#if WEBKIT_WITH_EVENT_STREAMS
    f.onBody = std::move(rq.onBody);
#endif
    return f;
}

ResourceResponse fromFetch(FetchResponse&& f)
{
    ResourceResponse r;
    r.url = Url::parse(f.url);
    r.status = f.status;
    r.statusText = std::move(f.statusText);
    r.headers = std::move(f.headers);
    r.mimeType = std::move(f.mimeType);
    r.charset = std::move(f.charset);
    if (r.mimeType.empty())
        splitContentType(r.header("content-type"), r.mimeType, r.charset);
    r.body = std::move(f.body);
    r.error = std::move(f.error);
    r.referrer = std::move(f.referrer);
    r.tlsVersion = std::move(f.tlsVersion);
    r.tlsIssuer = std::move(f.tlsIssuer);
    r.redirected = f.redirected;
    r.downloaded = f.downloaded;
#if WEBKIT_WITH_EVENT_STREAMS
    r.streamed = f.streamed;
#endif
    r.stream = std::move(f.stream);
    r.streamKeep = std::move(f.streamKeep);
    return r;
}

ResourceRequest fromFetch(FetchRequest&& f)
{
    ResourceRequest rq;
    rq.url = Url::parse(f.url);
    rq.method = std::move(f.method);
    rq.headers = std::move(f.headers);
    rq.body = std::move(f.body);
    rq.referrer = std::move(f.referrer);
    rq.referrerPolicy = parseReferrerPolicy(f.referrerPolicy, ReferrerPolicy::Default);
    rq.userAgent = std::move(f.userAgent);
    rq.credentials = f.credentials;
    rq.firstParty = std::move(f.firstParty);
    rq.topLevelNavigation = f.topLevelNavigation;
    rq.sameOriginRedirects = f.sameOriginRedirects;
    rq.navigation = f.navigation;
    rq.timeoutMs = f.timeoutMs;
    rq.stream = f.stream;
#if WEBKIT_WITH_EVENT_STREAMS
    rq.onBody = std::move(f.onBody);
#endif
    if (f.stream == FetchRequest::Stream::Always)
        rq.streamIf = [](const ResourceResponse&) { return true; };
    else if (f.stream == FetchRequest::Stream::UnlessShown)
        rq.streamIf = [](const ResourceResponse& head) { return !canShowResponse(head); };
    return rq;
}

FetchResponse toFetch(ResourceResponse&& r)
{
    FetchResponse f;
    f.url = r.url.href();
    f.status = r.status;
    f.statusText = std::move(r.statusText);
    f.headers = std::move(r.headers);
    f.mimeType = std::move(r.mimeType);
    f.charset = std::move(r.charset);
    f.body = std::move(r.body);
    f.error = std::move(r.error);
    f.referrer = std::move(r.referrer);
    f.tlsVersion = std::move(r.tlsVersion);
    f.tlsIssuer = std::move(r.tlsIssuer);
    f.redirected = r.redirected;
    f.downloaded = r.downloaded;
#if WEBKIT_WITH_EVENT_STREAMS
    f.streamed = r.streamed;
#endif
    f.stream = std::move(r.stream);
    f.streamKeep = std::move(r.streamKeep);
    return f;
}

/// The URLs that the page answers itself; the others go to the fetcher.
bool isLocal(const Url& url) { return !url.isHttp() && url.scheme != "file"; }

}  // namespace

std::uint64_t Loader::load(ResourceRequest request, std::function<void(ResourceResponse&&)> done)
{
    const std::uint64_t id = newLoadId();
    auto alive = alive_;
    auto pending = pending_;
    pending->emplace(id, std::move(done));
    platform::RunLoop& mainLoop = main_;
#if WEBKIT_WITH_EVENT_STREAMS
    auto streams = streams_;
    if (request.onBody) {
        streams->emplace(id, std::move(request.onBody));
        request.onBody = [&mainLoop, alive, streams, id](std::string&& piece, bool end, const std::string& error) {
            mainLoop.post([alive, streams, id, piece = std::move(piece), end, error]() mutable {
                auto it = *alive ? streams->find(id) : streams->end();
                if (it == streams->end())
                    return;
                const auto onBody = it->second;  // (a copy: what it runs may cancel the load)
                if (end)
                    streams->erase(it);
                onBody(std::move(piece), end, error);
            });
        };
    }
#endif
    // `finish` runs on the main loop: it drops canceled loads.
#if WEBKIT_WITH_EVENT_STREAMS
    auto finish = [this, alive, pending, streams, id, blocked = trackerBlocked_](ResourceResponse&& r) {
#else
    auto finish = [this, alive, pending, id, blocked = trackerBlocked_](ResourceResponse&& r) {
#endif
        if (!*alive)
            return;
        if (r.stream && !r.streamKeep)
            r.streamKeep = fetcher_;  // (here, on the main thread: the network thread must not be the last to hold it)
        auto it = pending->find(id);
        if (it == pending->end())
            return;
        if (r.status == 0 && r.error == "blocked") {
            logRequest("BLOCKED", r.url);
            if (*blocked)
                (*blocked)(r.url.host);
        }
        std::function<void(ResourceResponse&&)> done = std::move(it->second);
        pending->erase(it);
#if WEBKIT_WITH_SERVICE_WORKERS
        declines_->erase(id);
#endif
#if WEBKIT_WITH_EVENT_STREAMS
        if (!r.streamed)
            streams->erase(id);
#endif
        done(std::move(r));
    };
    if (!request.blocked.empty()) {
        ResourceResponse r;
        r.url = request.url;
        r.error = request.blocked;
        mainLoop.post([finish, r = std::move(r)]() mutable { finish(std::move(r)); });
        return id;
    }
    if (isLocal(request.url)) {
        mainLoop.post([finish, r = localResponse(request.url)]() mutable { finish(std::move(r)); });
        return id;
    }
    const auto fetch = [this, &mainLoop, finish, id](ResourceRequest&& rq) {
        fetcher_->fetch(id, toFetch(std::move(rq), userAgent_), [&mainLoop, finish](FetchResponse&& f) {
            mainLoop.post([finish, r = fromFetch(std::move(f))]() mutable { finish(std::move(r)); });
        });
    };
#if WEBKIT_WITH_SERVICE_WORKERS
    if (request.url.isHttp() && !request.skipServiceWorker) {
        const bool canDecline = bool(request.declined);
        if (canDecline)
            declines_->emplace(id, std::exchange(request.declined, nullptr));
        const auto kept = std::make_shared<ResourceRequest>(std::move(request));
#if WEBKIT_WITH_EVENT_STREAMS
        const auto network = [pending, declines = declines_, streams, id, kept, fetch, canDecline] {
#else
        const auto network = [pending, declines = declines_, id, kept, fetch, canDecline] {
#endif
            const auto it = pending->find(id);
            if (it == pending->end())
                return;  // (canceled)
            if (canDecline) {
                const auto declined = std::move(declines->at(id));
                declines->erase(id);
                pending->erase(it);
#if WEBKIT_WITH_EVENT_STREAMS
                streams->erase(id);
#endif
                declined();
            } else {
                fetch(std::move(*kept));
            }
        };
        if (intercept_ && intercept_(kept, [alive, network, finish](ResourceResponse* r) {
                if (!*alive)
                    return;
                if (r)
                    finish(std::move(*r));
                else
                    network();
            }))
            return id;
        if (canDecline)
            mainLoop.post([alive, network] {
                if (*alive)
                    network();
            });
        else
            fetch(std::move(*kept));
        return id;
    }
#endif
    fetch(std::move(request));
    return id;
}

ResourceResponse Loader::loadNow(ResourceRequest request)
{
    if (!request.blocked.empty()) {
        ResourceResponse r;
        r.url = request.url;
        r.error = request.blocked;
        return r;
    }
    if (isLocal(request.url))
        return localResponse(request.url);
    auto result = std::make_shared<std::promise<ResourceResponse>>();
    std::future<ResourceResponse> done = result->get_future();
    fetcher_->fetch(newLoadId(), toFetch(std::move(request), userAgent_),
                    [result](FetchResponse&& f) { result->set_value(fromFetch(std::move(f))); });
    return done.get();
}

void Loader::addBlob(const std::string& url, std::string type, std::string bytes)
{
    blobs_[url] = {std::move(type), std::move(bytes)};
}

void Loader::removeBlob(const std::string& url) { blobs_.erase(url); }

ResourceResponse Loader::localResponse(const Url& url) const
{
    ResourceResponse r;
    if (url.scheme == "data") {
        r = dataUrl(url);
    } else if (url.scheme == "blob") {
        r.url = url;
        auto it = blobs_.find(url.withoutFragment());
        if (it == blobs_.end()) {
            r.error = "no blob at this URL";
        } else {
            r.status = 200;
            r.statusText = "OK";
            splitContentType(it->second.first, r.mimeType, r.charset);
            r.body = it->second.second;
            if (!it->second.first.empty())
                r.headers.emplace_back("Content-Type", it->second.first);
            r.headers.emplace_back("Content-Length", std::to_string(r.body.size()));
        }
    } else if (url.scheme == "about") {
        r.url = url;
        r.status = 200;
        r.mimeType = "text/html";
    } else {
        r.url = url;
        r.error = "unsupported URL scheme " + url.scheme;
    }
    return r;
}

bool canShowResponse(const ResourceResponse& response)
{
    const std::string mime = asciiLower(response.mimeType);
    const std::string disposition = asciiLower(response.header("content-disposition"));
    return disposition.rfind("attachment", 0) != 0 &&
           (mime.empty() || mime == "text/html" || mime == "application/xhtml+xml" || mime.rfind("text/", 0) == 0 ||
            mime.rfind("image/", 0) == 0 || mime == "application/json" || mime == "application/javascript" ||
            mime == "application/xml" || mime.find("+json") != std::string::npos || mime.find("+xml") != std::string::npos);
}

// ------------------------------------------------------------------------------------------ network fetcher ---

NetworkFetcher::NetworkFetcher(platform::RunLoop& mainLoop, CookieJar& cookies, HstsList* hsts, std::string dohUrl, std::string dohAddress,
                               std::function<std::shared_ptr<const Blocklist>()> trackers)
    : main_(mainLoop), cookies_(cookies), hsts_(hsts), dohUrl_(std::move(dohUrl)), dohAddress_(std::move(dohAddress)),
      trackers_(std::move(trackers))
{
}

NetworkFetcher::~NetworkFetcher() = default;

void NetworkFetcher::fetch(std::uint64_t id, FetchRequest request, std::function<void(FetchResponse&&)> done)
{
    ResourceRequest rq = fromFetch(std::move(request));
    if (trackers_)
        rq.trackers = trackers_();
    if (blockedAsTracker(rq) || !rq.url.valid || (!rq.url.isHttp() && rq.url.scheme != "file")) {
        ResourceResponse r;
        r.url = rq.url;
        r.error = rq.url.valid && (rq.url.isHttp() || rq.url.scheme == "file") ? "blocked" : "unsupported URL " + rq.url.href();
        done(toFetch(std::move(r)));
        return;
    }
    if (rq.url.scheme == "file") {
        done(toFetch(fileUrl(rq.url)));
        return;
    }
    send(id, std::move(rq), [done = std::move(done)](ResourceResponse&& r) { done(toFetch(std::move(r))); });
}

void NetworkFetcher::send(std::uint64_t id, ResourceRequest request, std::function<void(ResourceResponse&&)> done)
{
    network();
    auto ex = std::make_shared<Exchange>();
    ex->id = id;
    ex->request = std::move(request);
    ex->done = std::move(done);
    Network* network = net_.get();
    platform::RunLoop* mainLoop = &main_;
    CookieJar* cookies = &cookies_;
    HstsList* hsts = hsts_;
    const std::string userAgent = ex->request.userAgent;
#if WEBKIT_WITH_HTTP_AUTH
    const auto authenticate = authenticate_;
    const std::weak_ptr<Network> weak = net_;
#endif
    // One hop: send the request, then follow a redirect or finish.
    auto send = std::make_shared<std::function<void()>>();
#if WEBKIT_WITH_HTTP_AUTH
    *send = [ex, network, mainLoop, cookies, hsts, userAgent, send, authenticate, weak]() {
#else
    *send = [ex, network, mainLoop, cookies, hsts, userAgent, send]() {
#endif
        if (Url& to = ex->request.url; hsts && to.scheme == "http" && hsts->has(to.host, std::time(nullptr))) {
            // HSTS: the host said that requests to it must use https.
            to.scheme = "https";
            if (to.port == 80)
                to.port = -1;
        }
        if (ex->redirects > 0 && blockedAsTracker(ex->request)) {
            // A redirect to a tracker.
            ResourceResponse& r = ex->response;
            r.url = ex->request.url;
            r.status = 0;
            r.error = "blocked";
            r.body.clear();
            network->loop.post([send] { *send = nullptr; });  // (not here: this function is *send)
            ex->done(std::move(r));
            return;
        }
        const ResourceRequest& rq = ex->request;
        const Url& u = rq.url;
        http::ClientRequest req;
        req.method = rq.method;
        req.host = u.host.size() > 2 && u.host.front() == '[' ? u.host.substr(1, u.host.size() - 2) : u.host;
        req.tls = u.scheme == "https";
        req.port = std::uint16_t(u.effectivePort());
        req.target = u.pathAndQuery();
        req.body = rq.body;
        req.timeout = std::chrono::milliseconds(rq.timeoutMs);
        bool hasAccept = false, hasLanguage = false;
        for (const auto& h : rq.headers) {
            hasAccept |= equalsIgnoringCase(h.first, "accept");
            hasLanguage |= equalsIgnoringCase(h.first, "accept-language");
            req.headers.push_back(h);
        }
        if (!hasAccept)
            req.headers.emplace_back("Accept", "*/*");
        if (!hasLanguage)
            req.headers.emplace_back("Accept-Language", "en-US,en;q=0.9");
        req.headers.emplace_back("User-Agent", userAgent);
#if WEBKIT_WITH_EVENT_STREAMS
        // (An encoded body is decoded whole: events ask for a plain one.)
        const bool events = rq.onBody && std::any_of(rq.headers.begin(), rq.headers.end(), [](const auto& h) {
            return equalsIgnoringCase(h.first, "accept") && h.second.find("text/event-stream") != std::string::npos;
        });
        req.headers.emplace_back("Accept-Encoding", events ? "identity" : acceptEncoding());
#else
        req.headers.emplace_back("Accept-Encoding", acceptEncoding());
#endif
        // Global Privacy Control: the user does not allow the sale or the sharing of their data. (No DNT header: it is
        // out of use.)
        req.headers.emplace_back("Sec-GPC", "1");
        // The Referer, for this hop: a redirect to another origin gets less.
        ex->response.referrer = rq.referrer.empty() ? std::string() : referrerFor(Url::parse(rq.referrer), u, rq.referrerPolicy);
        if (!ex->response.referrer.empty())
            req.headers.emplace_back("Referer", ex->response.referrer);
        // The party of the request to the page in the address field, for the cookies.
        CookieContext context = cookieContextOf(rq.firstParty);
        context.topLevelNavigation = rq.topLevelNavigation;
        context.unsafeMethod = rq.method != "GET" && rq.method != "HEAD";
        if (rq.credentials) {
            const std::string c = cookies->get(u, context);
            if (!c.empty())
                req.headers.emplace_back("Cookie", c);
        }
#if WEBKIT_WITH_HTTP_AUTH
        ex->sent = false;
        if (canAuthenticate(rq))
            if (HttpLogin* login = network->logins.forPath(u.origin(), u.path)) {
                req.headers.emplace_back("Authorization", authorizationFor(*login, req.method, req.target, randomHex()));
                ex->sent = true;
                ex->sentUser = login->user;
                ex->sentPassword = login->password;
            }
#endif
        // One order for the headers of each request, so that the order tells nothing about the request: Accept,
        // Sec-Fetch-Site, Sec-Fetch-Mode, Sec-Fetch-Dest, Origin, Content-Type, Range, Accept-Language, User-Agent,
        // Referer, Accept-Encoding, Cookie, Sec-GPC, then the other headers of the page in their order. (libhttp adds
        // Host, Content-Length and Connection at the end.) A name in this list gets its usual case.
        static const char* const kOrder[] = {"Accept",     "Sec-Fetch-Site", "Sec-Fetch-Mode", "Sec-Fetch-Dest", "Origin",
                                             "Content-Type", "Range",        "Accept-Language", "User-Agent",   "Referer",
                                             "Accept-Encoding", "Cookie",    "Sec-GPC"};
        const auto rank = [](std::string& name) {
            for (std::size_t i = 0; i < std::size(kOrder); ++i)
                if (equalsIgnoringCase(name, kOrder[i])) {
                    name = kOrder[i];
                    return i;
                }
            return std::size(kOrder);
        };
        std::vector<std::pair<std::size_t, std::pair<std::string, std::string>>> ranked;
        for (auto& h : req.headers)
            ranked.emplace_back(rank(h.first), std::move(h));
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        req.headers.clear();
        for (auto& h : ranked)
            req.headers.push_back(std::move(h.second));
        ex->response.body.clear();
        ex->response.headers.clear();
        http::ClientHandlers handlers;
        handlers.onHead = [ex, cookies, hsts, context, network, mainLoop](http::ClientResponseHead&& head) {
            ResourceResponse& r = ex->response;
            r.status = head.status;
            r.statusText = std::move(head.reason);
            r.headers = std::move(head.headers);
            r.url = ex->request.url;
            r.tlsVersion = std::move(head.tlsInfo.version);
            r.tlsIssuer = std::move(head.tlsInfo.issuer);
            ex->encoding.clear();
            ex->stream = nullptr;
            for (const auto& h : r.headers) {
                if (ex->request.credentials && equalsIgnoringCase(h.first, "set-cookie"))
                    cookies->set(ex->request.url, h.second, context);
                else if (hsts && ex->request.url.scheme == "https" && equalsIgnoringCase(h.first, "strict-transport-security"))
                    hsts->set(ex->request.url.host, h.second, std::time(nullptr));
                else if (equalsIgnoringCase(h.first, "content-encoding"))
                    ex->encoding = h.second;
                else if (equalsIgnoringCase(h.first, "content-type"))
                    splitContentType(h.second, r.mimeType, r.charset);
            }
            // A body that the page does not keep (a download): the response goes now, the body to a stream. Not for a
            // redirect, and not with a content encoding (the body is decoded whole).
            const int s = r.status;
#if WEBKIT_WITH_HTTP_AUTH
            ex->challenge.reset();
            if (s == 401 && canAuthenticate(ex->request)) {
                std::vector<HttpChallenge> all;
                for (const auto& h : r.headers)
                    if (equalsIgnoringCase(h.first, "www-authenticate"))
                        for (HttpChallenge& c : parseChallenges(h.second))
                            all.push_back(std::move(c));
                ex->challenge = chooseChallenge(all);
                if (ex->challenge)
                    return;  // (no stream: a login can follow)
            }
#endif
            const bool redirect = (s == 301 || s == 302 || s == 303 || s == 307 || s == 308) && !r.header("location").empty() &&
                                  ex->redirects < kMaxRedirects;
            if (!redirect && ex->request.streamIf && (ex->encoding.empty() || equalsIgnoringCase(ex->encoding, "identity")) &&
                ex->request.streamIf(r)) {
                ex->stream = std::make_shared<BodyStream>(*mainLoop);
                ex->stream->stopTransfer = [network, id = ex->id] {
                    network->loop.post([network, id] {
                        auto it = network->active.find(id);
                        if (it != network->active.end())
                            network->client->cancel(it->second);
                    });
                };
                ResourceResponse head = r;
                head.stream = ex->stream;
                ex->done(std::move(head));
            }
#if WEBKIT_WITH_EVENT_STREAMS
            if (!redirect && ex->request.onBody && s >= 200 && s < 300 && isEventStream(r.mimeType) &&
                (ex->encoding.empty() || equalsIgnoringCase(ex->encoding, "identity"))) {
                ex->streamed = true;
                ResourceResponse head = r;
                head.streamed = true;
                ex->done(std::move(head));
            }
#endif
        };
        handlers.onBody = [ex](std::string_view chunk) {
#if WEBKIT_WITH_EVENT_STREAMS
            if (ex->streamed) {
                ex->request.onBody(std::string(chunk), false, std::string());
                return;
            }
#endif
            if (ex->stream)
                ex->stream->write(chunk);
            else if (ex->response.body.size() + chunk.size() <= kMaxBody)
                ex->response.body.append(chunk);
        };
#if WEBKIT_WITH_HTTP_AUTH
        handlers.onEnd = [ex, network, send, authenticate, mainLoop, weak]() {
#else
        handlers.onEnd = [ex, network, send]() {
#endif
            network->active.erase(ex->id);
#if WEBKIT_WITH_EVENT_STREAMS
            if (ex->streamed) {
                ex->request.onBody(std::string(), true, std::string());
                *send = nullptr;
                return;
            }
#endif
            if (ex->stream) {
                ex->stream->end(std::string());
                *send = nullptr;
                return;
            }
            ResourceResponse& r = ex->response;
            const int s = r.status;
            const std::string location = r.header("location");
            if ((s == 301 || s == 302 || s == 303 || s == 307 || s == 308) && !location.empty() &&
                ex->redirects < kMaxRedirects) {
                Url next = Url::parse(location, &ex->request.url);
                if (ex->request.navigation)
                    removeTrackingParameters(next);
                if (next.valid && next.isHttp() && ex->request.sameOriginRedirects && next.origin() != ex->request.url.origin()) {
                    r.status = 0;
                    r.error = "a redirect to another origin";
                    r.headers.clear();
                    r.body.clear();
                    *send = nullptr;
                    ex->done(std::move(r));
                    return;
                }
                if (next.valid && next.isHttp()) {
                    ++ex->redirects;
                    if (s == 303 || ((s == 301 || s == 302) && ex->request.method == "POST")) {
                        ex->request.method = "GET";
                        ex->request.body.clear();
                        auto& hs = ex->request.headers;
                        hs.erase(std::remove_if(hs.begin(), hs.end(),
                                                [](const auto& h) { return equalsIgnoringCase(h.first, "content-type"); }),
                                 hs.end());
                    }
                    if (next.origin() != ex->request.url.origin()) {
                        auto& hs = ex->request.headers;
                        hs.erase(std::remove_if(hs.begin(), hs.end(),
                                                [](const auto& h) { return equalsIgnoringCase(h.first, "authorization"); }),
                                 hs.end());
                    }
                    ex->request.url = std::move(next);
                    r.redirected = true;
                    (*send)();
                    return;
                }
            }
            const auto finish = [ex, send] {
                ResourceResponse& r = ex->response;
                std::string error;
                if (!decodeBody(ex->encoding, r.body, error)) {
                    r.status = 0;
                    r.error = error;
                    r.body.clear();
                }
                *send = nullptr;  // breaks the cycle send → handlers → send
                ex->done(std::move(r));
            };
#if WEBKIT_WITH_HTTP_AUTH
            if (ex->challenge) {
                const HttpChallenge challenge = std::move(*ex->challenge);
                ex->challenge.reset();
                const Url& u = ex->request.url;
                const std::pair<std::string, std::string> space(u.origin(), challenge.parameter("realm"));
                const auto use = [&](std::string user, std::string password) {
                    HttpLogin login;
                    login.challenge = challenge;
                    login.user = std::move(user);
                    login.password = std::move(password);
                    login.path = u.path.substr(0, u.path.rfind('/') + 1);
                    if (const HttpLogin* old = network->logins.find(space.first, space.second); old && login.path.compare(0, old->path.size(), old->path) == 0)
                        login.path = old->path;
                    network->logins.set(space.first, std::move(login));
                };
                HttpLogin* known = network->logins.find(space.first, space.second);
                if (known && ++ex->attempts <= 4 &&
                    (!ex->sent || known->user != ex->sentUser || known->password != ex->sentPassword ||
                     equalsIgnoringCase(challenge.parameter("stale"), "true"))) {
                    // Another path of the realm, a login that came since, or a nonce that is too old.
                    use(std::string(known->user), std::string(known->password));
                    (*send)();
                    return;
                }
                if (known && ex->sent) {
                    network->logins.remove(space.first, space.second);
                    ++ex->failures;
                }
                if (!ex->triedUrl && ex->request.topLevelNavigation && !u.username.empty()) {
                    ex->triedUrl = true;
                    use(percentDecode(u.username), percentDecode(u.password));
                    (*send)();
                    return;
                }
                if (authenticate) {
                    auto& loads = network->asking[space];
                    const bool first = loads.empty();
                    network->waiting.insert(ex->id);
                    loads.emplace_back(ex->id, [ex, send, finish](bool ok) {
                        if (ok)
                            (*send)();
                        else
                            finish();
                    });
                    if (first) {
                        AuthenticationChallenge question;
                        question.origin = space.first;
                        question.realm = space.second;
                        question.secure = u.scheme == "https" || challenge.scheme == "digest";
                        question.failures = ex->failures;
                        const std::string path = u.path.substr(0, u.path.rfind('/') + 1);
                        mainLoop->post([authenticate, question, weak, space, challenge, path] {
                            if (!weak.lock())
                                return;
                            authenticate(question, [weak, space, challenge, path](bool ok, const std::string& user, const std::string& password) {
                                const std::shared_ptr<Network> network = weak.lock();
                                if (!network)
                                    return;
                                network->loop.post([network = network.get(), ok, user, password, space, challenge, path] {
                                    if (ok)
                                        network->logins.set(space.first, HttpLogin{challenge, user, password, path, 0});
                                    network->answered(space, ok);
                                });
                            });
                        });
                    }
                    return;
                }
            }
#endif
            finish();
        };
        handlers.onError = [ex, network, send](int, std::string message) {
            network->active.erase(ex->id);
#if WEBKIT_WITH_EVENT_STREAMS
            if (ex->streamed) {
                ex->request.onBody(std::string(), true, message.empty() ? std::string("The network connection was lost.") : message);
                *send = nullptr;
                return;
            }
#endif
            if (ex->stream) {
                ex->stream->end(message.empty() ? std::string("The network connection was lost.") : message);
                *send = nullptr;
                return;
            }
            ResourceResponse& r = ex->response;
            r.url = ex->request.url;
            r.status = 0;
            r.error = std::move(message);
            r.body.clear();
            *send = nullptr;
            ex->done(std::move(r));
        };
        logRequest(rq.method, u);
        network->active[ex->id] = network->client->request(std::move(req), std::move(handlers));
    };
    network->loop.post([send] { (*send)(); });
}

std::shared_ptr<NetworkFetcher::Network> NetworkFetcher::network()
{
    if (!net_)
        net_ = std::make_shared<Network>(dohUrl_, dohAddress_);
    return net_;
}

void Loader::cancelAll(std::uint64_t except)
{
    std::vector<std::uint64_t> ids;
    for (const auto& p : *pending_)
        if (p.first != except)
            ids.push_back(p.first);
#if WEBKIT_WITH_EVENT_STREAMS
    for (const auto& s : *streams_)
        if (s.first != except && !pending_->count(s.first))
            ids.push_back(s.first);
#endif
    for (std::uint64_t id : ids)
        cancel(id);
    // The WebSockets of the document that goes: closed as it goes away, with no more events.
    for (const auto& s : *sockets_)
        closeWebSocket(s.first, 1001, {});
    sockets_->clear();
}

std::uint64_t Loader::openWebSocket(const Url& url, const std::vector<std::string>& protocols, const std::string& origin,
                                    const std::string& firstParty, WebSocketEvents events)
{
    const std::uint64_t id = newLoadId();
    sockets_->emplace(id, std::move(events));
    // Each event runs on the main loop, while the loader lives and the socket is still its own; the last one takes it.
    struct Post
    {
        platform::RunLoop& loop;
        std::shared_ptr<bool> alive;
        std::shared_ptr<std::unordered_map<std::uint64_t, WebSocketEvents>> sockets;
        std::uint64_t id;
        void operator()(std::function<void(WebSocketEvents&)> fn, bool last) const
        {
            loop.post([alive = alive, sockets = sockets, id = id, fn = std::move(fn), last] {
                if (!*alive)
                    return;
                auto it = sockets->find(id);
                if (it == sockets->end())
                    return;
                WebSocketEvents events = last ? std::move(it->second) : it->second;  // (a copy: what it runs may close it)
                if (last)
                    sockets->erase(it);
                fn(events);
            });
        }
    };
    const Post post{main_, alive_, sockets_, id};
    WebSocketEvents fetcherEvents;
    fetcherEvents.open = [post](const std::string& protocol, const std::string& extensions) {
        post([protocol, extensions](WebSocketEvents& e) { e.open(protocol, extensions); }, false);
    };
    fetcherEvents.message = [post](std::string data, bool binary) {
        post([data = std::move(data), binary](WebSocketEvents& e) mutable { e.message(std::move(data), binary); }, false);
    };
    fetcherEvents.close = [post](int code, const std::string& reason, bool clean) {
        post([code, reason, clean](WebSocketEvents& e) { e.close(code, reason, clean); }, true);
    };
    fetcher_->openWebSocket(id, url.href(), protocols, origin, firstParty, userAgent_, std::move(fetcherEvents));
    return id;
}

void Loader::sendWebSocket(std::uint64_t id, std::string data, bool binary) { fetcher_->sendWebSocket(id, std::move(data), binary); }

void Loader::closeWebSocket(std::uint64_t id, int code, std::string reason) { fetcher_->closeWebSocket(id, code, std::move(reason)); }

void NetworkFetcher::openWebSocket(std::uint64_t id, const std::string& address, const std::vector<std::string>& protocols,
                                   const std::string& origin, const std::string& firstParty, const std::string& userAgent,
                                   WebSocketEvents events)
{
    const Url url = Url::parse(address);
    if (!url.valid || (url.scheme != "ws" && url.scheme != "wss")) {
        events.close(1006, {}, false);
        return;
    }
    auto post = std::make_shared<WebSocketEvents>(std::move(events));
    http::ClientRequest req;
    req.host = url.host.size() > 2 && url.host.front() == '[' ? url.host.substr(1, url.host.size() - 2) : url.host;
    // (HSTS: ws to a host on the list is wss.)
    const bool secure = hsts_ && url.scheme == "ws" && hsts_->has(url.host, std::time(nullptr));
    req.tls = url.scheme == "wss" || secure;
    req.port = std::uint16_t(secure && url.port < 0 ? 443 : url.effectivePort());
    req.target = url.pathAndQuery();
    req.headers.emplace_back("Origin", origin);
    req.headers.emplace_back("User-Agent", userAgent);
    req.headers.emplace_back("Sec-GPC", "1");
    if (!protocols.empty()) {
        std::string list;
        for (const std::string& p : protocols)
            list += (list.empty() ? "" : ", ") + p;
        req.headers.emplace_back("Sec-WebSocket-Protocol", list);
    }
    // The cookies of the URL as http: or https: has them.
    const Url cookieUrl = Url::parse((req.tls ? "https" : "http") + url.href().substr(url.scheme.size()));
    const CookieContext context = cookieContextOf(firstParty);
    const std::string cookie = cookies_.get(cookieUrl, context);
    if (!cookie.empty())
        req.headers.emplace_back("Cookie", cookie);
    network();
    Network* network = net_.get();
    CookieJar* cookies = &cookies_;
    logRequest("WEBSOCKET", url);
    network->loop.post([network, id, post, cookies, cookieUrl, context, req = std::move(req)]() mutable {
        http::ClientWebSocketHandlers h;
        h.onOpen = [post, cookies, cookieUrl, context](http::ClientResponseHead&& head) {
            std::string protocol, extensions;
            for (const auto& x : head.headers) {
                if (equalsIgnoringCase(x.first, "sec-websocket-protocol"))
                    protocol = x.second;
                else if (equalsIgnoringCase(x.first, "sec-websocket-extensions"))
                    extensions = x.second;
                else if (equalsIgnoringCase(x.first, "set-cookie"))
                    cookies->set(cookieUrl, x.second, context);
            }
            post->open(protocol, extensions);
        };
        h.onMessage = [post](std::string_view data, bool binary) { post->message(std::string(data), binary); };
        h.onClose = [network, id, post](int code, std::string reason) {
            network->sockets.erase(id);
            post->close(code, reason, code != 1006);
        };
        h.onError = [network, id, post](int, std::string) {
            network->sockets.erase(id);
            post->close(1006, {}, false);
        };
        network->sockets[id] = network->client->webSocket(std::move(req), std::move(h));
    });
}

void NetworkFetcher::sendWebSocket(std::uint64_t id, std::string data, bool binary)
{
    if (!net_)
        return;
    Network* network = net_.get();
    network->loop.post([network, id, data = std::move(data), binary] {
        auto it = network->sockets.find(id);
        if (it != network->sockets.end())
            network->client->webSocketSend(it->second, data, binary);
    });
}

void NetworkFetcher::closeWebSocket(std::uint64_t id, int code, std::string reason)
{
    if (!net_)
        return;
    Network* network = net_.get();
    network->loop.post([network, id, code, reason = std::move(reason)] {
        auto it = network->sockets.find(id);
        if (it != network->sockets.end())
            network->client->webSocketClose(it->second, code, reason);
    });
}

// ------------------------------------------------------------------------------------------- body stream ---

BodyStream::~BodyStream()
{
    if (file_)
        std::fclose(file_);
}

bool BodyStream::setFile(const std::string& path)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ || canceled_)
        return false;
    file_ = std::fopen(path.c_str(), "wb");
    if (!file_)
        return false;
    if (!pending_.empty() && (std::fwrite(pending_.data(), 1, pending_.size(), file_) != pending_.size() || std::fflush(file_) != 0) &&
        !ended_) {
        ended_ = true;
        error_ = "The file cannot be written.";
    }
    std::string().swap(pending_);
    if (ended_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    return true;
}

void BodyStream::cancel()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (canceled_ || (ended_ && error_.empty()))
            return;
        canceled_ = ended_ = true;
        error_ = "cancelled";
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
        std::string().swap(pending_);
    }
    if (stopTransfer)
        stopTransfer();
}

bool BodyStream::ended(std::string* error) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (error)
        *error = error_;
    return ended_;
}

void BodyStream::write(std::string_view chunk)
{
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ended_)
            return;
        received_ += std::int64_t(chunk.size());
        if (file_) {
            failed = std::fwrite(chunk.data(), 1, chunk.size(), file_) != chunk.size() || std::fflush(file_) != 0;
        } else if (pending_.size() + chunk.size() > kMaxBody) {
            failed = true;  // (no file named for it: it does not stay in memory)
        } else {
            pending_.append(chunk);
        }
        if (failed) {
            ended_ = true;
            error_ = "The file cannot be written.";
            if (file_) {
                std::fclose(file_);
                file_ = nullptr;
            }
        }
    }
    if (failed && stopTransfer)
        stopTransfer();
    notify(failed);
}

void BodyStream::end(std::string error)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ended_)
            return;
        ended_ = true;
        error_ = std::move(error);
        if (file_) {
            if (std::fclose(file_) != 0 && error_.empty())
                error_ = "The file cannot be written.";
            file_ = nullptr;
        }
    }
    notify(true);
}

void BodyStream::notify(bool now)
{
    const auto t = std::chrono::steady_clock::now();
    if (!now && t - lastNotice_ < std::chrono::milliseconds(100))
        return;
    lastNotice_ = t;
    main_.post([weak = weak_from_this()] {
        std::shared_ptr<BodyStream> s = weak.lock();
        if (!s)
            return;
        {
            std::lock_guard<std::mutex> lock(s->mutex_);
            if (s->canceled_)
                return;
        }
        if (s->onChange)
            s->onChange();
    });
}

void Loader::cancel(std::uint64_t id)
{
#if WEBKIT_WITH_SERVICE_WORKERS
    declines_->erase(id);
#endif
#if WEBKIT_WITH_EVENT_STREAMS
    if (pending_->erase(id) + streams_->erase(id) != 0)
#else
    if (pending_->erase(id) != 0)
#endif
        fetcher_->cancel(id);
}

void NetworkFetcher::cancel(std::uint64_t id)
{
    if (!net_)
        return;
    Network* network = net_.get();
    network->loop.post([network, id] {
#if WEBKIT_WITH_HTTP_AUTH
        network->waiting.erase(id);
#endif
        auto it = network->active.find(id);
        if (it != network->active.end())
            network->client->cancel(it->second);
    });
}

ResourceResponse responseFromFetch(FetchResponse&& response) { return fromFetch(std::move(response)); }

std::shared_ptr<ResourceFetcher> makeNetworkFetcher(const WebViewConfiguration& configuration, std::function<bool()> blockTrackers)
{
    // The fetcher refers to the cookie jar and the HSTS list of the store: the store lives as long as it.
    struct Owned
    {
        std::shared_ptr<WebsiteDataStore> store;
        std::shared_ptr<const Blocklist> list;
        std::unique_ptr<NetworkFetcher> fetcher;
    };
    auto owned = std::make_shared<Owned>();
    owned->store = configuration.websiteDataStore ? configuration.websiteDataStore : WebsiteDataStore::nonPersistentDataStore();
    std::function<std::shared_ptr<const Blocklist>()> trackers;
    if (configuration.blockTrackers || blockTrackers) {
        owned->list = configuration.trackerHosts.empty() ? std::shared_ptr<const Blocklist>(&Blocklist::trackers(), [](const Blocklist*) {})
                                                         : std::make_shared<const Blocklist>(configuration.trackerHosts);
        trackers = [list = owned->list, on = std::move(blockTrackers)] { return !on || on() ? list : nullptr; };
    }
    platform::Platform& platform = configuration.platform ? *configuration.platform : platform::defaultPlatform();
    owned->fetcher = std::make_unique<NetworkFetcher>(platform.runLoop(), owned->store->cookieJar(), &owned->store->hstsList(),
                                                      configuration.dnsOverHttps.url, configuration.dnsOverHttps.address, std::move(trackers));
#if WEBKIT_WITH_HTTP_AUTH
    owned->fetcher->setAuthenticate(configuration.authenticate);
#endif
    NetworkFetcher* fetcher = owned->fetcher.get();
    return std::shared_ptr<ResourceFetcher>(std::move(owned), fetcher);
}

}  // namespace webkit
