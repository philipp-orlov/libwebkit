// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The resource loader: http and https through libhttp on a network thread of its own, with redirects, cookies and
// content decoding (gzip, deflate, br); data:, file: and about: in place. Results come back on the main run loop.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/url.hpp"
#include "net/referrer.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

class Blocklist;

namespace platform {
class RunLoop;
}
class CookieJar;
class HstsList;

using HeaderList = std::vector<std::pair<std::string, std::string>>;

struct ResourceResponse;
class BodyStream;

struct ResourceRequest
{
    Url url;
    std::string method = "GET";
    HeaderList headers;
    std::string body;
    std::string referrer;  ///< the address of the page that asks; the loader makes the Referer of each hop from it
    ReferrerPolicy referrerPolicy = ReferrerPolicy::Default;
    bool credentials = true;  ///< send and store cookies
    /// The host of the page in the address field when the request starts: cookies know a third party by it. Empty: the
    /// application started the load, so the URL is its own first party.
    std::string firstParty;
    bool topLevelNavigation = false;  ///< the request is for the document of the main frame
    bool sameOriginRedirects = false; ///< a redirect to another origin ends the load (a request that had a preflight)
#if WEBKIT_WITH_SERVICE_WORKERS
    bool skipServiceWorker = false;  ///< the request goes to the network
    bool moduleScript = false;       ///< a module that a script imports
    /// Runs in place of the network, on the main thread, when no service worker answers. (The load has ended then.)
    std::function<void()> declined;
#endif
    std::string blocked;      ///< not empty: a policy does not allow the request. The loader sends nothing; this is the error
    std::string userAgent;    ///< (NetworkFetcher sets it from FetchRequest::userAgent)
    bool navigation = false;  ///< a navigation of the main frame: a redirect loses its tracking parameters
    /// Not null: the request, and each redirect of it, fails with the error "blocked" when it goes from a third party
    /// (to firstParty) to a host of this list, unless it is a top-level navigation. (NetworkFetcher sets it.)
    std::shared_ptr<const Blocklist> trackers;
    int timeoutMs = 60000;
    /// The body goes to ResourceResponse::stream (a download): never, always, or when the view cannot show it.
    FetchRequest::Stream stream = FetchRequest::Stream::Never;
    /// Called on the network thread with the head of the last response (not a redirect). True: the body does not go into
    /// ResourceResponse::body; the response comes at once with a BodyStream that gets the body. (NetworkFetcher sets it
    /// from `stream`.)
    std::function<bool(const ResourceResponse& head)> streamIf;
#if WEBKIT_WITH_EVENT_STREAMS
    /// As FetchRequest::onBody. (Loader::load runs it on the main thread.)
    std::function<void(std::string&& piece, bool end, const std::string& error)> onBody;
#endif
};

struct ResourceResponse
{
    Url url;                 ///< the last URL after redirects
    int status = 0;          ///< 0 for a network error
    std::string statusText;
    HeaderList headers;
    std::string mimeType;    ///< lower case, without parameters
    std::string charset;     ///< lower case; empty when the response names none
    std::string body;        ///< without its content encoding
    std::string error;       ///< a network error, when status is 0
    std::string referrer;    ///< the Referer that the last request had
    std::string tlsVersion;  ///< https: the TLS version of the connection
    std::string tlsIssuer;   ///< https: the issuer of the server's certificate
    bool redirected = false;
#if WEBKIT_WITH_SERVICE_WORKERS
    /// A service worker gave the response. Readable: the page can read it, wherever it came from. Opaque: it cannot.
    enum class FromWorker : std::uint8_t { No, Readable, Opaque } fromWorker = FromWorker::No;
#endif
    bool downloaded = false;  ///< the fetcher kept the body as a download (FetchResponse::downloaded)
#if WEBKIT_WITH_EVENT_STREAMS
    bool streamed = false;  ///< the body goes to ResourceRequest::onBody
#endif
    std::shared_ptr<BodyStream> stream;  ///< the body, when ResourceRequest::streamIf took it
    std::shared_ptr<void> streamKeep;    ///< the network thread of the stream, kept while the stream is in use (main thread)

    std::string header(std::string_view name) const;
    bool ok() const { return status >= 200 && status < 300; }
};

/// The body of a response that goes to a file as it comes (a download), in place of ResourceResponse::body: memory holds
/// one piece at a time. The network thread writes it; the main thread names the file, reads the progress, and can stop it.
class BodyStream : public std::enable_shared_from_this<BodyStream>
{
public:
    explicit BodyStream(platform::RunLoop& main) : main_(main) {}
    ~BodyStream();
    BodyStream(const BodyStream&) = delete;
    BodyStream& operator=(const BodyStream&) = delete;

    /// Main thread. The file to write; the bytes that came before go in first. False: it cannot be opened, or one is set.
    bool setFile(const std::string& path);
    /// Main thread. Stops the transfer and closes the file (the caller deletes it). No onChange after it.
    void cancel();
    std::int64_t received() const { return received_.load(); }
    /// True at the end, with the error in `error` (empty: all of the body is in the file).
    bool ended(std::string* error = nullptr) const;
    /// Main loop: more bytes came (at most every 100 ms), and the end.
    std::function<void()> onChange;

    // The network thread.
    void write(std::string_view chunk);
    void end(std::string error);
    std::function<void()> stopTransfer;  ///< the loader's: stops the request (from any thread)

private:
    void notify(bool now);

    platform::RunLoop& main_;
    mutable std::mutex mutex_;
    std::FILE* file_ = nullptr;
    std::string pending_;  ///< what came before setFile
    std::atomic<std::int64_t> received_{0};
    bool ended_ = false;
    bool canceled_ = false;
    std::string error_;
    std::chrono::steady_clock::time_point lastNotice_{};
};

class Loader
{
public:
    /// `fetcher`: the network of the page (the http, https and file requests and the WebSockets); null: setFetcher
    /// before the first load.
    Loader(platform::RunLoop& mainLoop, std::shared_ptr<ResourceFetcher> fetcher);
    void setFetcher(std::shared_ptr<ResourceFetcher> fetcher) { fetcher_ = std::move(fetcher); }
    const std::shared_ptr<ResourceFetcher>& fetcher() const { return fetcher_; }
    ~Loader();
    /// For test runners (the Web Platform Tests): names with a fixed address in place of the resolver, and a PEM file of
    /// trusted roots in place of the system's. For the networks of NetworkFetcher made after the call.
    static void setTestNetwork(std::vector<std::pair<std::string, std::string>> hostAddresses, std::string caFile);
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;

    void setUserAgent(std::string userAgent);
    const std::string& userAgent() const { return userAgent_; }

    /// Start a load; `done` runs later on the main run loop, never inside this call. An id for cancel.
    std::uint64_t load(ResourceRequest request, std::function<void(ResourceResponse&&)> done);
#if WEBKIT_WITH_SERVICE_WORKERS
    /// Asked first for each http request. True: it answers in a later task, null for a request that goes to the network.
    using Intercept = std::function<bool(const std::shared_ptr<ResourceRequest>&, std::function<void(ResourceResponse*)>)>;
    void setIntercept(Intercept intercept) { intercept_ = std::move(intercept); }
#endif
    /// `done` of the load does not run.
    void cancel(std::uint64_t id);
    /// Cancel every load but `except`.
    void cancelAll(std::uint64_t except);
    /// Load and wait for the response (importScripts of workers). The caller's thread waits for the network.
    ResourceResponse loadNow(ResourceRequest request);

    /// The events of a WebSocket, on the main thread. `close` ends it: its code and reason, and whether the closing
    /// handshake took place (false: the connection failed, before or after it opened).
    using WebSocketEvents = ResourceFetcher::WebSocketEvents;
    /// Open a WebSocket to `url` (ws: or wss:) for a document of `origin`, offering `protocols`: an id for the calls
    /// below. cancelAll closes it too.
    /// `firstParty`: as ResourceRequest::firstParty.
    std::uint64_t openWebSocket(const Url& url, const std::vector<std::string>& protocols, const std::string& origin,
                                const std::string& firstParty, WebSocketEvents events);
    void sendWebSocket(std::uint64_t id, std::string data, bool binary);
    /// Start the closing handshake: `close` follows.
    void closeWebSocket(std::uint64_t id, int code, std::string reason);

    /// The bytes of a Blob under its blob: URL (URL.createObjectURL), until removeBlob or clearBlobs (a new document).
    void addBlob(const std::string& url, std::string type, std::string bytes);
    void removeBlob(const std::string& url);
    void clearBlobs() { blobs_.clear(); }
    /// `blocked` runs on the main thread with the host of each request that the tracker list of the fetcher blocked.
    void setTrackerBlocked(std::function<void(const std::string& host)> blocked) { *trackerBlocked_ = std::move(blocked); }
    /// The WebSockets of this loader that are open or opening.
    std::size_t webSocketCount() const { return sockets_->size(); }

private:
#if WEBKIT_WITH_SERVICE_WORKERS
    Intercept intercept_;
#endif
    /// The response of a data:, blob: or about: URL, made in place.
    ResourceResponse localResponse(const Url& url) const;

    platform::RunLoop& main_;
    std::shared_ptr<ResourceFetcher> fetcher_;
    std::string userAgent_;
    std::shared_ptr<bool> alive_;
    /// The `done` of each load that has not run. Only the main thread touches them (they hold its objects); the fetcher
    /// only knows the id.
    std::shared_ptr<std::unordered_map<std::uint64_t, std::function<void(ResourceResponse&&)>>> pending_;
#if WEBKIT_WITH_SERVICE_WORKERS
    /// ResourceRequest::declined of each load, as `pending_`: the service worker can keep the request longer than its page lives.
    std::shared_ptr<std::unordered_map<std::uint64_t, std::function<void()>>> declines_ =
        std::make_shared<std::unordered_map<std::uint64_t, std::function<void()>>>();
#endif
#if WEBKIT_WITH_EVENT_STREAMS
    /// ResourceRequest::onBody of each load, until its body ends, as `pending_`.
    std::shared_ptr<std::unordered_map<std::uint64_t, std::function<void(std::string&&, bool, const std::string&)>>> streams_ =
        std::make_shared<std::unordered_map<std::uint64_t, std::function<void(std::string&&, bool, const std::string&)>>>();
#endif
    /// The events of each open WebSocket, as `pending_`.
    std::shared_ptr<std::unordered_map<std::uint64_t, WebSocketEvents>> sockets_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> blobs_;  ///< URL → type, bytes
    std::shared_ptr<std::function<void(const std::string&)>> trackerBlocked_ = std::make_shared<std::function<void(const std::string&)>>();
};

/// The engine's own network (ResourceFetcher): a network thread with an HTTP client, the cookies and the HSTS list of a
/// store, DNS over HTTPS, and the tracker list.
class NetworkFetcher : public ResourceFetcher
{
public:
    /// `hsts`: null for none. `dohUrl`, `dohAddress`: WebViewConfiguration::dnsOverHttps. `trackers`: the tracker list
    /// for each new request (null: none), called on the thread of fetch.
    NetworkFetcher(platform::RunLoop& mainLoop, CookieJar& cookies, HstsList* hsts, std::string dohUrl, std::string dohAddress,
                   std::function<std::shared_ptr<const Blocklist>()> trackers);
    ~NetworkFetcher() override;
#if WEBKIT_WITH_HTTP_AUTH
    /// WebViewConfiguration::authenticate; before the first load.
    void setAuthenticate(std::function<void(const AuthenticationChallenge&, AuthenticationReply)> ask) { authenticate_ = std::move(ask); }
#endif

    void fetch(std::uint64_t id, FetchRequest request, std::function<void(FetchResponse&&)> done) override;
    void cancel(std::uint64_t id) override;
    void openWebSocket(std::uint64_t id, const std::string& url, const std::vector<std::string>& protocols, const std::string& origin,
                       const std::string& firstParty, const std::string& userAgent, WebSocketEvents events) override;
    void sendWebSocket(std::uint64_t id, std::string data, bool binary) override;
    void closeWebSocket(std::uint64_t id, int code, std::string reason) override;

    struct Network;

private:
    /// Send an http request on the network thread; `done` runs there.
    void send(std::uint64_t id, ResourceRequest request, std::function<void(ResourceResponse&&)> done);
    /// The network thread, made at the first use.
    std::shared_ptr<Network> network();

    platform::RunLoop& main_;
    CookieJar& cookies_;
    HstsList* hsts_ = nullptr;
    std::string dohUrl_, dohAddress_;
    std::function<std::shared_ptr<const Blocklist>()> trackers_;
    std::shared_ptr<Network> net_;
#if WEBKIT_WITH_HTTP_AUTH
    std::function<void(const AuthenticationChallenge&, AuthenticationReply)> authenticate_;
#endif
};

/// A FetchResponse as the loader has it.
ResourceResponse responseFromFetch(FetchResponse&& response);

/// A response that the view shows (not a download). On the network thread too.
bool canShowResponse(const ResourceResponse& response);

/// X-Content-Type-Options: nosniff. True when the response says that its type is final and the type is not one of a
/// script (`script`) or of a style sheet: the engine must not use the response as that.
bool refusedByNosniff(const ResourceResponse& response, bool script);

/// The text of a resource as UTF-8: the byte order mark, then `charset`, then (for HTML) a <meta charset> in the first
/// bytes; UTF-8, UTF-16, ISO-8859-1 and windows-1252 are known. Bad UTF-8 becomes U+FFFD.
std::string decodeText(std::string_view bytes, std::string_view charset, bool html);
/// A Content-Type value: the MIME type and the charset parameter, in lower case.
void splitContentType(std::string_view value, std::string& mime, std::string& charset);

/// The type of a file by its extension, for file: URLs.
std::string mimeTypeForPath(std::string_view path);

}  // namespace webkit
