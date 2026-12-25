// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libwebkit: a web view for a C++ application, with the shape of WebKit's WKWebView.
//
//   webkit::WebViewConfiguration config;
//   config.userContentController->addScriptMessageHandler(myHandler, "native");
//   webkit::WebView view(config);
//   view.navigationDelegate = &myNavigationDelegate;
//   view.load(webkit::URLRequest("https://example.com/"));
//
// On macOS, view.nativeView() is an NSView to put in a window; on Windows, an HWND. Elsewhere (and for tests), the application draws
// view.displayList() itself or takes snapshots, and sends the input with the input functions.
//
// Everything runs on the main thread: the thread that makes the view and runs the platform's run loop.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit {

class Page;
class WebView;
class CookieJar;
class HstsList;

// ------------------------------------------------------------------------------------------------ requests ---

struct URLRequest
{
    URLRequest() = default;
    explicit URLRequest(std::string url) : url(std::move(url)) {}
    std::string url;
    std::string httpMethod = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string httpBody;
};

struct URLResponse
{
    std::string url;
    int statusCode = 0;
    std::string mimeType;
    std::vector<std::pair<std::string, std::string>> headers;
};

/// A file that the user gives to a page: from the panel of a file field (UIDelegate::runOpenPanel), or dropped on the view.
struct WebFile
{
    std::string name;         ///< without the folder
    std::string type;         ///< the MIME type; empty: not known
    double lastModified = 0;  ///< in milliseconds since 1970
    std::shared_ptr<const std::string> data;
};

struct Error
{
    int code = 0;  ///< see the ErrorCode constants
    std::string domain = "WebKitErrorDomain";
    std::string description;
    std::string failingUrl;
};

enum ErrorCode : int
{
    ErrorCanceled = -999,           ///< as NSURLErrorCancelled
    ErrorCannotFindHost = -1003,
    ErrorTimedOut = -1001,
    ErrorNetwork = -1005,
    ErrorBadURL = -1000,
    ErrorCertificate = -1202,       ///< as NSURLErrorServerCertificateUntrusted: the description says why
    ErrorCannotShowMIMEType = 100,  ///< as WebKitErrorCannotShowMIMEType
    ErrorFrameLoadInterrupted = 102,
    ErrorJavaScript = 4,            ///< as WKErrorJavaScriptExceptionOccurred
};

// ------------------------------------------------------------------------------------------- navigation ---

/// A response that goes to a file (a download). The engine writes the body as it comes to "<destination>.download", and
/// renames that file to the destination at the end. A cancel or an error deletes it. Memory holds the body only until
/// the application calls setDestination: call it soon. Main thread only.
class Download
{
public:
    virtual ~Download() = default;
    virtual const URLResponse& response() const = 0;
    /// The name from the download attribute of the link, or from Content-Disposition (filename*, then filename), without
    /// a folder. Empty when there is none: the application makes a name from the URL.
    virtual const std::string& suggestedFilename() const = 0;
    virtual std::int64_t expectedLength() const = 0;  ///< -1 when the server does not tell it
    virtual std::int64_t receivedLength() const = 0;
    /// The file to write. False when the engine cannot open "<path>.download", or when a destination is already set.
    virtual bool setDestination(const std::string& path) = 0;
    virtual void cancel() = 0;  ///< deletes the file; onFinish gets ErrorCanceled
    virtual bool finished() const = 0;

    std::function<void(Download&)> onProgress;                   ///< more bytes came (at most every 100 ms)
    std::function<void(Download&, const Error* error)> onFinish;  ///< once; error is null when the file is complete
};

enum class NavigationType : std::uint8_t
{
    LinkActivated,
    FormSubmitted,
    BackForward,
    Reload,
    FormResubmitted,
    Other,
};

struct NavigationAction
{
    URLRequest request;
    NavigationType navigationType = NavigationType::Other;
    bool targetIsMainFrame = true;  ///< false: a link with target=_blank (or window.open)
    int modifierFlags = 0;          ///< the Modifier flags of the click
    int buttonNumber = 0;
};

enum class NavigationActionPolicy : std::uint8_t
{
    Cancel,
    Allow,
};

enum class NavigationResponsePolicy : std::uint8_t
{
    Cancel,
    Allow,
};

/// One navigation of a web view (WKNavigation): the same object goes to each callback of that navigation.
struct Navigation
{
    std::uint64_t id = 0;
    std::string url;
};

class NavigationDelegate
{
public:
    virtual ~NavigationDelegate() = default;
    /// Allow or cancel a navigation before it starts. Call `decision` now or later (on the main thread).
    virtual void decidePolicyForNavigationAction(WebView&, const NavigationAction&,
                                                 std::function<void(NavigationActionPolicy)> decision)
    {
        decision(NavigationActionPolicy::Allow);
    }
    /// Allow or cancel a response. `canShowMIMEType` is false for content that the view cannot show (downloads).
    virtual void decidePolicyForNavigationResponse(WebView&, const URLResponse&, bool canShowMIMEType,
                                                   std::function<void(NavigationResponsePolicy)> decision)
    {
        decision(canShowMIMEType ? NavigationResponsePolicy::Allow : NavigationResponsePolicy::Cancel);
    }
    virtual void didStartProvisionalNavigation(WebView&, const Navigation&) {}
    virtual void didReceiveServerRedirectForProvisionalNavigation(WebView&, const Navigation&) {}
    virtual void didFailProvisionalNavigation(WebView&, const Navigation&, const Error&) {}
    virtual void didCommitNavigation(WebView&, const Navigation&) {}
    virtual void didFinishNavigation(WebView&, const Navigation&) {}
    virtual void didFailNavigation(WebView&, const Navigation&, const Error&) {}
    /// A response the delegate canceled, one that the view cannot show, or a link with the download attribute. The
    /// application keeps the download and calls setDestination; when it does not keep it, the engine cancels it.
    virtual void didStartDownload(WebView&, std::shared_ptr<Download>) {}
};

// ----------------------------------------------------------------------------------------------------- UI ---

struct WindowFeatures
{
    bool hasWidth = false, hasHeight = false;
    float width = 0, height = 0;
};

class UIDelegate
{
public:
    virtual ~UIDelegate() = default;
    /// window.open and links with a target: return a new view (made with `configuration`), or null to refuse.
    virtual WebView* createWebView(WebView&, const struct WebViewConfiguration& configuration, const NavigationAction&,
                                   const WindowFeatures&)
    {
        return nullptr;
    }
    /// window.close() of a view that a script opened.
    virtual void webViewDidClose(WebView&) {}
    /// alert, confirm, prompt. Each call blocks the page's script until the completion runs: call it before return
    /// (a modal panel) — the page has no way to wait for a later call.
    virtual void runJavaScriptAlertPanel(WebView&, const std::string& message, std::function<void()> completion) { completion(); }
    virtual void runJavaScriptConfirmPanel(WebView&, const std::string& message, std::function<void(bool)> completion)
    {
        completion(false);
    }
    virtual void runJavaScriptTextInputPanel(WebView&, const std::string& prompt, const std::string& defaultText,
                                             std::function<void(bool ok, const std::string& text)> completion)
    {
        completion(false, std::string());
    }
    /// A <select> was clicked: show the options at `x`, `y` (view coordinates) and call `completion` with the index
    /// chosen, or -1. The default chooses nothing.
    virtual void runSelectMenu(WebView&, const std::vector<std::string>& options, int selected, float x, float y,
                               std::function<void(int)> completion)
    {
        completion(-1);
    }
    /// A file field was clicked: let the user choose a file, or some (`multiple`), and call `completion` with them (readFile),
    /// now or later. `accept`: the attribute of the field ("image/*,.pdf"). No files: the user canceled.
    virtual void runOpenPanel(WebView&, const std::string& accept, bool multiple, std::function<void(std::vector<WebFile>)> completion)
    {
        (void)accept;
        (void)multiple;
        completion({});
    }
    /// WebView::isPlayingAudio() changed.
    virtual void playingAudioChanged(WebView&, bool playing) {}
    /// An element of the page began to cover the view (the Fullscreen API), or it ended: show the view alone on the
    /// screen, or as before. When the user ends it in the application, call WebView::exitFullscreen().
    virtual void fullscreenChanged(WebView&, bool fullscreen) {}
};

// ------------------------------------------------------------------------------------- user content ---

struct ScriptMessage
{
    std::string name;
    std::string body;  ///< the message as JSON
    std::string frameUrl;
};

class ScriptMessageHandler
{
public:
    virtual ~ScriptMessageHandler() = default;
    /// window.webkit.messageHandlers.<name>.postMessage(body).
    virtual void didReceiveScriptMessage(class UserContentController&, const ScriptMessage&) = 0;
};

enum class UserScriptInjectionTime : std::uint8_t
{
    AtDocumentStart,  ///< after the document is made, before its scripts
    AtDocumentEnd,    ///< after the document is parsed, before DOMContentLoaded
};

struct UserScript
{
    std::string source;
    UserScriptInjectionTime injectionTime = UserScriptInjectionTime::AtDocumentEnd;
    bool forMainFrameOnly = true;
};

class UserContentController
{
public:
    void addUserScript(UserScript script) { userScripts_.push_back(std::move(script)); }
    void removeAllUserScripts() { userScripts_.clear(); }
    const std::vector<UserScript>& userScripts() const { return userScripts_; }
    /// The handler is used by name from the next document on; the controller does not own it.
    void addScriptMessageHandler(ScriptMessageHandler* handler, const std::string& name) { handlers_[name] = handler; }
    void removeScriptMessageHandler(const std::string& name) { handlers_.erase(name); }
    void removeAllScriptMessageHandlers() { handlers_.clear(); }
    ScriptMessageHandler* handler(const std::string& name) const
    {
        auto it = handlers_.find(name);
        return it == handlers_.end() ? nullptr : it->second;
    }
    std::vector<std::string> handlerNames() const
    {
        std::vector<std::string> out;
        for (const auto& kv : handlers_)
            out.push_back(kv.first);
        return out;
    }

private:
    std::vector<UserScript> userScripts_;
    std::map<std::string, ScriptMessageHandler*> handlers_;
};

// ------------------------------------------------------------------------------------------- data store ---

struct HTTPCookie
{
    std::string name;
    std::string value;
    std::string domain;
    std::string path = "/";
    double expiresDate = 0;  ///< seconds since 1970; 0: a session cookie
    bool secure = false;
    bool httpOnly = false;
    std::string sameSite;
};

class HTTPCookieStore
{
public:
    explicit HTTPCookieStore(CookieJar& jar) : jar_(jar) {}
    void getAllCookies(std::function<void(std::vector<HTTPCookie>)> completion);
    void setCookie(const HTTPCookie& cookie, std::function<void()> completion = nullptr);
    void deleteCookie(const HTTPCookie& cookie, std::function<void()> completion = nullptr);

private:
    CookieJar& jar_;
};

/// Cookies and web storage of the views that share it. The default store keeps them in a folder between runs
/// (when `persistentDirectory` is set); a non-persistent one keeps them in memory only.
/// Where a WebsiteDataStore keeps the localStorage and the IndexedDB data of the pages, if not only in its memory (a
/// database; the main process for a content process). The store asks for the items of a storage key the first time a
/// page uses the key, keeps them, and tells the backend each change. All calls come on the main loop.
class StorageBackend
{
public:
    enum class Area
    {
        LocalStorage,
        IndexedDB,
#if WEBKIT_WITH_SERVICE_WORKERS
        ServiceWorkers,  ///< the registrations, by scope
        Caches,          ///< the Cache API: the caches and their responses
#endif
    };
    using Items = std::vector<std::pair<std::string, std::string>>;
    virtual ~StorageBackend() = default;
    virtual Items load(Area area, const std::string& key) = 0;
    /// One item changed: `value` null removes it.
    virtual void set(Area area, const std::string& key, const std::string& name, const std::string* value) = 0;
    virtual void clear(Area area, const std::string& key) = 0;
    /// The storage keys that have items.
    virtual std::vector<std::string> keys(Area area) = 0;
    /// document.cookie, when the backend keeps the cookies (another process). std::nullopt and false: the cookie jar of
    /// the store answers.
    virtual std::optional<std::string> scriptCookies(const std::string& /*url*/, const std::string& /*firstParty*/) { return std::nullopt; }
    virtual bool setScriptCookie(const std::string& /*url*/, const std::string& /*firstParty*/, const std::string& /*line*/) { return false; }
};

class WebsiteDataStore
{
public:
    static std::shared_ptr<WebsiteDataStore> defaultDataStore();
    static std::shared_ptr<WebsiteDataStore> nonPersistentDataStore();
    explicit WebsiteDataStore(std::string persistentDirectory = std::string());
    ~WebsiteDataStore();
    WebsiteDataStore(const WebsiteDataStore&) = delete;
    WebsiteDataStore& operator=(const WebsiteDataStore&) = delete;

    bool isPersistent() const { return !directory_.empty(); }
    HTTPCookieStore& httpCookieStore() { return cookieStore_; }
    /// Remove the cookies, the web storage and the HSTS list (WKWebsiteDataStore removeDataOfTypes, all types).
    void removeAllData(std::function<void()> completion = nullptr);
    /// Write the data to the folder now (it is also written when the store goes away).
    void save();
    /// The sites (registrable domains) that have cookies, web storage or IndexedDB data in the store, sorted.
    std::vector<std::string> sitesWithData();
    /// Remove the cookies, the web storage, the IndexedDB data and the HSTS entries of these sites. The data of a third
    /// party under one of these sites goes too (partitioned cookies, storage of frames).
    void removeData(const std::set<std::string>& sites);

    CookieJar& cookieJar() { return *jar_; }
    /// The hosts that must get https (HSTS). A persistent store saves it with the cookies.
    HstsList& hstsList() { return *hsts_; }
    using StorageArea = std::vector<std::pair<std::string, std::string>>;
    /// The localStorage of an origin under a top page. `key`: the site of the top page, "^", the origin
    /// ("example.com^https://www.example.com"), so that a frame of one origin has other storage in each site.
    StorageArea& localStorage(const std::string& key) { return area(StorageBackend::Area::LocalStorage, key); }
    /// The IndexedDB databases of an origin under a top page (the key as for localStorage): the name and the text of each.
    StorageArea& indexedDatabases(const std::string& key) { return area(StorageBackend::Area::IndexedDB, key); }
#if WEBKIT_WITH_SERVICE_WORKERS
    StorageArea& serviceWorkers(const std::string& key) { return area(StorageBackend::Area::ServiceWorkers, key); }
    StorageArea& caches(const std::string& key) { return area(StorageBackend::Area::Caches, key); }
#endif
    /// Keep the localStorage and the IndexedDB data in `backend`. An empty backend gets the items of the store first; else
    /// the items of the store go and the backend has the data. A persistent store then saves only the cookies and the
    /// HSTS list in its folder.
    void setStorageBackend(std::shared_ptr<StorageBackend> backend);
    /// Tell the backend that a page changed an item of `area(key)`: `name` null: all items went.
    void storageChanged(StorageBackend::Area area, const std::string& key, const std::string* name, const std::string* value);
    /// document.cookie of a page at `url` whose top page is at `firstParty` (a host).
    std::string scriptCookies(const std::string& url, const std::string& firstParty);
    void setScriptCookie(const std::string& url, const std::string& firstParty, const std::string& line);
    /// The folder of a persistent store (empty for one in memory).
    const std::string& directory() const { return directory_; }

private:
    void load();
    StorageArea& area(StorageBackend::Area area, const std::string& key);
    std::string directory_;
    std::shared_ptr<StorageBackend> backend_;
    std::set<std::pair<int, std::string>> loaded_;  ///< the keys that the backend gave
    std::unique_ptr<CookieJar> jar_;
    std::unique_ptr<HstsList> hsts_;
    HTTPCookieStore cookieStore_;
    std::map<StorageBackend::Area, std::map<std::string, StorageArea>> areas_;
};

// ----------------------------------------------------------------------------------------------- fetcher ---

class BodyStream;

/// A request that a page sends to the network (http, https, file), with the policies of the page applied: what goes
/// to a ResourceFetcher.
struct FetchRequest
{
    std::string url;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string referrer;        ///< the address of the page that asks; the fetcher makes the Referer of each hop from it
    std::string referrerPolicy;  ///< a token of Referrer-Policy ("no-referrer", "origin", ...); empty: the default
    std::string userAgent;
    bool credentials = true;     ///< send and store cookies
    /// The host of the page in the address field when the request starts: cookies and the tracker list know a third
    /// party by it. Empty: the application started the load.
    std::string firstParty;
    bool topLevelNavigation = false;   ///< the request is for the document of the main frame
    bool sameOriginRedirects = false;  ///< a redirect to another origin ends the load (a request that had a preflight)
    bool navigation = false;           ///< a navigation of the main frame: a redirect loses its tracking parameters
    int timeoutMs = 60000;
    /// The body goes to FetchResponse::stream, not to FetchResponse::body: never, always, or when the view cannot show
    /// the response (a download).
    enum class Stream
    {
        Never,
        Always,
        UnlessShown,
    } stream = Stream::Never;
#if WEBKIT_WITH_EVENT_STREAMS
    /// Set: a body of events (isEventStream) does not go to FetchResponse::body. `done` runs with the head
    /// (FetchResponse::streamed), then this with each piece and once with `end` (`error`: the connection was lost).
    /// ResourceFetcher::cancel stops it.
    std::function<void(std::string&& piece, bool end, const std::string& error)> onBody;
#endif
};

struct FetchResponse
{
    std::string url;  ///< the last URL after redirects
    int status = 0;   ///< 0 for a network error, with `error` ("blocked": the tracker list blocked it)
    std::string statusText;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string mimeType;  ///< lower case, without parameters; empty: the page takes it from the Content-Type header
    std::string charset;   ///< lower case
    std::string body;      ///< without its content encoding
    std::string error;
    std::string referrer;    ///< the Referer that the last request had
    std::string tlsVersion;  ///< https: the TLS version of the connection
    std::string tlsIssuer;   ///< https: the issuer of the server's certificate
    bool redirected = false;
    /// The fetcher kept the body as a download itself (an application that runs the loads in another process): the page
    /// ends the load, as for a download, and starts none.
    bool downloaded = false;
#if WEBKIT_WITH_EVENT_STREAMS
    bool streamed = false;  ///< the body goes to FetchRequest::onBody
#endif
    std::shared_ptr<BodyStream> stream;  ///< the body, for FetchRequest::stream
    std::shared_ptr<void> streamKeep;    ///< what the stream needs, kept while the stream is in use
};

/// The network of the pages of a view: the http, https and file requests and the WebSockets. The engine has its own
/// (the cookies, the HSTS list, DNS over HTTPS and the tracker list of the configuration); an application can give
/// another one, for example one that sends the requests to another process (WebViewConfiguration::resourceFetcher).
/// The page keeps data:, blob: and about: itself. A fetcher can run its callbacks on any thread.
class ResourceFetcher
{
public:
    virtual ~ResourceFetcher() = default;
    /// Start the load `id` (no two loads have the same id). `done` runs once, also for an error, unless cancel(id)
    /// comes first; it can run inside this call.
    virtual void fetch(std::uint64_t id, FetchRequest request, std::function<void(FetchResponse&&)> done) = 0;
    virtual void cancel(std::uint64_t id) = 0;

    struct WebSocketEvents
    {
        std::function<void(const std::string& protocol, const std::string& extensions)> open;
        std::function<void(std::string data, bool binary)> message;
        /// The last event: the code and the reason, and whether the closing handshake took place.
        std::function<void(int code, const std::string& reason, bool clean)> close;
    };
    /// Open a WebSocket to `url` (ws: or wss:) for a document of `origin`; `firstParty` as in FetchRequest.
    virtual void openWebSocket(std::uint64_t id, const std::string& url, const std::vector<std::string>& protocols,
                               const std::string& origin, const std::string& firstParty, const std::string& userAgent,
                               WebSocketEvents events) = 0;
    virtual void sendWebSocket(std::uint64_t id, std::string data, bool binary) = 0;
    /// Start the closing handshake: `close` follows.
    virtual void closeWebSocket(std::uint64_t id, int code, std::string reason) = 0;
};

// ------------------------------------------------------------------------------------------- configuration ---

#if WEBKIT_WITH_HTTP_AUTH
/// A server asks for a name and a password (status 401 with Basic or Digest).
struct AuthenticationChallenge
{
    std::string origin;  ///< "https://example.com"
    std::string realm;   ///< the text of the server: do not trust it
    bool secure = false; ///< https, or Digest: the password does not go over the network as plain text
    int failures = 0;    ///< the logins that the server refused for this request
};
/// The answer: false for no login (the page of the server's error shows).
using AuthenticationReply = std::function<void(bool ok, const std::string& user, const std::string& password)>;
#endif

#if WEBKIT_WITH_PERMISSIONS
/// What a page asks the user for (WebViewConfiguration::askPermission).
struct PermissionRequest
{
    std::string origin;  ///< of the page or the frame that asks
    bool camera = false, microphone = false;
    bool location = false;
};
#endif

#if WEBKIT_WITH_GEOLOCATION
/// The place of the computer for the pages of a view. The engine has its own (makeGeolocation); a program that runs its
/// pages in another process gives one that asks its main process. The callbacks can run on any thread.
class Geolocation
{
public:
    /// `what`: "allowed" (the user said yes: once, before the places), "" (a place), "denied" or "unavailable".
    using Changed = std::function<void(const std::string& what, const GeoPosition& position)>;
    virtual ~Geolocation() = default;
    /// `id`: any number that the Geolocation does not have yet. `changed` runs for each place until stop().
    virtual void watch(std::uint64_t id, const std::string& origin, bool precise, Changed changed) = 0;
    virtual void stop(std::uint64_t id) = 0;
};
std::shared_ptr<Geolocation> makeGeolocation(const struct WebViewConfiguration& configuration);
#endif

#if WEBKIT_WITH_NOTIFICATIONS
/// The notifications of pages. The program shows them, and keeps the answers of the user. The callbacks can run on any
/// thread.
class Notifications
{
public:
    enum class Permission : std::uint8_t { Default, Granted, Denied };
    struct Notice
    {
        std::string origin;
        std::string title, body;  ///< plain text of the page
        std::string tag;          ///< not empty: it takes the place of the notice of this origin with this tag
    };
    virtual ~Notifications() = default;
    /// The answer that the user gave for the origin. (The main thread waits for it.)
    virtual Permission permission(const std::string& origin) = 0;
    /// Asks the user; permission() then has the answer.
    virtual void request(const std::string& origin, std::function<void()> done) = 0;
    /// `happened`: "show", "click", and at last "close" or "error". (Without the permission: "error".)
    virtual void show(std::uint64_t id, const Notice& notice, std::function<void(const std::string& what)> happened) = 0;
    virtual void close(std::uint64_t id) = 0;
};
#endif

#if WEBKIT_WITH_MEDIA_CAPTURE

/// The cameras and the microphones for the pages of a view. The engine has its own (makeMediaCapture); a program that runs
/// its pages in another process gives one that asks its main process. The callbacks can run on any thread.
class MediaCapture
{
public:
    struct Device
    {
        bool video = false;
        std::string id, name;  ///< empty until the origin had the permission; an id is of the origin only
    };
    struct Request
    {
        std::string origin;
        bool audio = false, video = false;
        std::string audioDevice, videoDevice;  ///< empty: any
        int width = 640, height = 480;
        double frameRate = 30;
    };
    struct Events
    {
        /// The first call. `error`: the name of a DOMException, or empty; the devices that opened.
        std::function<void(const std::string& error, const Device& audio, const Device& video)> opened;
        platform::VideoSink video;
        platform::SoundSink sound;
    };
    virtual ~MediaCapture() = default;
    virtual void devices(const std::string& origin, std::function<void(std::vector<Device>)> done) = 0;
    /// `id`: any number that the MediaCapture does not have yet.
    virtual void open(std::uint64_t id, const Request& request, Events events) = 0;
    /// The camera or the microphone of an open request stops; the callbacks of it can still run for a short time.
    virtual void stop(std::uint64_t id, bool video) = 0;
};
std::shared_ptr<MediaCapture> makeMediaCapture(const struct WebViewConfiguration& configuration);
#endif

#if WEBKIT_WITH_WEBRTC
/// UDP for the peer connections of pages. The engine has its own (makeDatagramNetwork); a program that runs its pages in
/// another process gives one that asks its main process. The callbacks run on any thread.
class DatagramNetwork
{
public:
    /// An address of this computer, and a name for it that the page can tell its peer in place of the address.
    struct Local
    {
        std::string ip;
        std::uint16_t port = 0;
        std::string name;
    };
    struct Events
    {
        std::function<void(std::vector<Local>)> opened;  ///< the first call; empty: there is no network
        std::function<void(const std::string& ip, std::uint16_t port, std::string datagram)> received;
    };
    virtual ~DatagramNetwork() = default;
    /// A port of this computer (for IPv4 and for IPv6). `id`: any number that has no port yet.
    virtual void open(std::uint64_t id, Events events) = 0;
    /// Only STUN goes to an address that has sent no STUN itself: a page cannot send data to one that does not want it.
    virtual void send(std::uint64_t id, const std::string& ip, std::uint16_t port, std::string datagram) = 0;
    virtual void close(std::uint64_t id) = 0;
    /// The addresses of a host, or of a name of this computer (Local::name).
    virtual void resolve(const std::string& host, std::function<void(std::vector<std::string>)> done) = 0;
};
std::shared_ptr<DatagramNetwork> makeDatagramNetwork();
#endif

struct WebViewConfiguration
{
    std::shared_ptr<UserContentController> userContentController = std::make_shared<UserContentController>();
    std::shared_ptr<WebsiteDataStore> websiteDataStore = WebsiteDataStore::defaultDataStore();
    /// Appended to the user agent ("Version/18.0 Safari/605.1.15" by default).
    std::string applicationNameForUserAgent = "Version/18.0 Safari/605.1.15";
    bool javaScriptEnabled = true;
    bool jitEnabled = true;          ///< the JIT of the script engine; off, script is only interpreted
    bool webAssemblyEnabled = true;  ///< off, pages have no WebAssembly object
    struct ScriptSettings
    {
        bool javaScript = true;
        bool jit = true;
        bool webAssembly = true;
    };
    /// The settings of a top page at `url` and of its frames, in place of javaScriptEnabled, jitEnabled and
    /// webAssemblyEnabled (an application keeps a level for each site with it). Null: those three apply.
    std::function<ScriptSettings(const std::string& url)> siteScriptSettings;
    bool javaScriptCanOpenWindowsAutomatically = false;
    float minimumFontSize = 0;
    /// Block the requests of third parties to the hosts of a list of trackers (never a top-level navigation). A blocked
    /// request fails with the error "blocked" and sends nothing; WebView::blockedTrackers tells the hosts.
    bool blockTrackers = false;
    /// DNS over HTTPS (RFC 8484): the names of the hosts go to this resolver, in place of the system's. `url`: the
    /// address of the resolver ("https://dns.example/dns-query"); `address`: the numeric address of its host, so that
    /// its own name needs no lookup. An empty url: the system resolver. A name that the resolver does not answer fails
    /// the load: there is no fallback to the system resolver. (The frames of a page use the resolver of the page.)
    struct DnsOverHttps
    {
        std::string url;
        std::string address;
    } dnsOverHttps;
    /// The network of the pages of the view (ResourceFetcher). Null: the engine's own, with the store, the HSTS list,
    /// dnsOverHttps and the tracker list of this configuration. With one, those are the fetcher's work.
    std::shared_ptr<ResourceFetcher> resourceFetcher;
#if WEBKIT_WITH_HTTP_AUTH
    /// Asks the user for a login, on the main thread, with one reply (later is fine). Only for a navigation of the main
    /// frame or for a request to the site of the page in the address field. Null: no login. The engine's own network calls
    /// it; it keeps the logins in memory, as long as the fetcher lives.
    std::function<void(const AuthenticationChallenge&, AuthenticationReply)> authenticate;
#endif
#if WEBKIT_WITH_PERMISSIONS
    /// Asks the user, on the main thread, with one reply (later is fine). Null: always no. A page can ask many times: the
    /// program keeps the answers.
    std::function<void(const PermissionRequest&, std::function<void(bool)>)> askPermission;
#endif
#if WEBKIT_WITH_GEOLOCATION
    /// Null: the engine's own, with the platform and askPermission.
    std::shared_ptr<Geolocation> geolocation;
#endif
#if WEBKIT_WITH_NOTIFICATIONS
    /// Null: no page can show a notification (its permission is "denied").
    std::shared_ptr<Notifications> notifications;
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    /// Null: the engine's own, with the devices of the platform and askPermission.
    std::shared_ptr<MediaCapture> mediaCapture;
#endif
#if WEBKIT_WITH_WEBRTC
    /// Null: the engine's own.
    std::shared_ptr<DatagramNetwork> datagramNetwork;
#endif
    /// Strict fingerprint protection: a CSS font family of the system takes only a fixed list of fonts that every macOS
    /// has (web fonts still load); canvas pixels that script reads have a pattern of each site; performance.now() and
    /// the time stamps of events have a precision of 1 ms. It can break some sites.
    bool strictFingerprintProtection = false;
    /// The scroll bars: as the system shows them, always, or only while the page scrolls. (A content process of a
    /// browser draws with the mode of the browser's process.)
    enum class ScrollbarMode : std::uint8_t { System, Always, WhenScrolling };
    ScrollbarMode scrollbarMode = ScrollbarMode::System;
    /// The list: one host for each line ('#' starts a comment). Empty: the bundled list (EasyPrivacy).
    std::string trackerHosts;
    /// The sites (registrable domains, "example.com") of the top pages that have no blocking. The views share the set:
    /// a change applies to the next document.
    std::shared_ptr<std::set<std::string>> trackerBlockingExceptions;
    /// The platform to draw and measure with: null for the platform of the build.
    platform::Platform* platform = nullptr;
};

/// The engine's network as a page makes it: the cookies and the HSTS list of configuration.websiteDataStore, DNS over
/// HTTPS, and the tracker list of the configuration. For an application that runs the loads of its pages in another
/// process (the main process of a browser runs them for its content processes). `blockTrackers`: whether the tracker
/// list applies to a new request now (null: configuration.blockTrackers says it). Its callbacks run on the network threads.
std::shared_ptr<ResourceFetcher> makeNetworkFetcher(const WebViewConfiguration& configuration, std::function<bool()> blockTrackers = nullptr);
/// A download of a response with a stream (FetchRequest::stream), as a page makes it for its downloads: the application
/// keeps the download of a load that it ran for a page. `name`: the name of the download attribute, or empty.
/// `mainLoop`: the loop of the main thread (onProgress and onFinish run there).
std::shared_ptr<Download> makeDownload(FetchResponse&& response, const std::string& name, platform::RunLoop& mainLoop);

// ------------------------------------------------------------------------------------- back-forward list ---

struct BackForwardListItem
{
    std::string url;
    std::string title;
    std::string initialUrl;
};

class BackForwardList
{
public:
    const BackForwardListItem* currentItem() const;
    const BackForwardListItem* backItem() const;
    const BackForwardListItem* forwardItem() const;
    const BackForwardListItem* itemAtIndex(int index) const;  ///< 0: the current item; -1: back; 1: forward
    std::vector<BackForwardListItem> backList() const;
    std::vector<BackForwardListItem> forwardList() const;

private:
    friend class Page;
    friend class WebView;
    struct Entry
    {
        BackForwardListItem item;
        std::string state;       ///< history.state as JSON
        std::uint64_t document;  ///< entries of one document share it (pushState)
        float scrollX = 0, scrollY = 0;
        std::string method = "GET";
        std::string body;
    };
    std::vector<Entry> entries_;
    int current_ = -1;
};

// ----------------------------------------------------------------------------------------------- input ---

enum Modifier : int
{
    ModifierShift = 1,
    ModifierControl = 2,
    ModifierAlt = 4,     ///< Option on the Mac
    ModifierMeta = 8,    ///< Command on the Mac
    ModifierCapsLock = 16,
};

enum class MouseButton : std::uint8_t
{
    Left = 0,
    Middle = 1,
    Right = 2,
};

struct KeyEventInfo
{
    std::string key;   ///< KeyboardEvent.key: "a", "A", "Enter", "ArrowLeft", "Backspace", ...
    std::string code;  ///< KeyboardEvent.code: "KeyA", "Enter", "ArrowLeft", ...
    std::string text;  ///< the text the key types (empty for keys that type nothing)
    int keyCode = 0;   ///< the legacy code (65 for A, 13 for Enter)
    int modifiers = 0;
    bool repeat = false;
};

enum class CursorType : std::uint8_t
{
    Arrow,
    Pointer,
    IBeam,
    Move,
    NotAllowed,
    Wait,
    Crosshair,
    Help,
    Grab,
    Grabbing,
    ResizeEW,
    ResizeNS,
    None,
};

// ------------------------------------------------------------------------------------------- the view ---

struct SnapshotConfiguration
{
    float x = 0, y = 0, width = 0, height = 0;  ///< the part of the view; 0 x 0: all of it
    float snapshotWidth = 0;                    ///< the width of the result in points; 0: the part's width
    bool afterScreenUpdates = true;
};

/// Called by the view when the application must do something it cannot do by itself.
class WebViewHost
{
public:
    virtual ~WebViewHost() = default;
    virtual void setNeedsDisplay(WebView&) {}
    virtual void setCursor(WebView&, CursorType) {}
    virtual void setToolTip(WebView&, const std::string&) {}
    /// The URL under the pointer (a status bar), empty when none.
    virtual void hoverLink(WebView&, const std::string&) {}
    /// console.log and the errors of the page's scripts. `level`: 0 log, 1 info, 2 warning, 3 error, 4 debug.
    virtual void consoleMessage(WebView&, int level, const std::string& text) {}
    virtual void writeClipboard(const std::string& text) { clipboard_ = text; }
    virtual std::string readClipboard() { return clipboard_; }
    /// The files of the clipboard, for a paste: copied files, or a copied image as "image.png". (Windows.)
    virtual std::vector<WebFile> readClipboardFiles() { return {}; }

private:
    std::string clipboard_;
};

/// One item of the accessibility tree of a page (for a screen reader such as VoiceOver).
struct AccessibilityNode
{
    enum class Role : std::uint8_t
    {
        Page,         ///< the root: the page, its title as the name
        Heading,      ///< level: 1 to 6
        Link,
        Button,
        TextField,    ///< value: the text (empty for a password)
        CheckBox,     ///< checked
        RadioButton,  ///< checked
        PopUpButton,  ///< a <select>; value: the text of the selected option
        Image,        ///< an image with a text alternative (alt)
        Text,         ///< the text of a block between the other items
    };
    Role role = Role::Text;
    std::string name;
    std::string value;
    int level = 0;
    bool focused = false, checked = false, disabled = false;
    float x = 0, y = 0, w = 0, h = 0;  ///< in view coordinates (as the input functions take them)
    std::uint64_t id = 0;              ///< for accessibilityPress and accessibilityFocus; 0 for text. An element
                                       ///< keeps its id while it is in the page.
    std::vector<AccessibilityNode> children;
};
/// "page", "heading", "link", "button", "textfield", "checkbox", "radio", "popup", "image", "text".
const char* accessibilityRoleName(AccessibilityNode::Role role);

#if defined(_WIN32)
/// The content of a window for screen readers (UI Automation): for the view of the engine, and for a window of an
/// application that draws its buttons itself. The tree has one level: the children of its root. The coordinates are in
/// the client area, in 1/96 inch. Each item that is no text has an id.
class WindowAccessibility
{
public:
    struct Source
    {
        std::function<AccessibilityNode()> tree;
        std::function<bool(std::uint64_t id)> press, focus;
    };
    /// `hwnd`: the HWND. `page`: the window is a document, with the name of the root.
    WindowAccessibility(void* hwnd, bool page, Source source);
    ~WindowAccessibility();  ///< (before the window is destroyed)
    WindowAccessibility(const WindowAccessibility&) = delete;
    WindowAccessibility& operator=(const WindowAccessibility&) = delete;
    /// WM_GETOBJECT: true when `result` is the result of the message.
    bool answer(std::uintptr_t wParam, std::intptr_t lParam, std::intptr_t& result);
    /// The content can be new. (No work until a screen reader asked for it.)
    void changed();

private:
    struct State;
    std::shared_ptr<State> state_;
};
#endif

/// The page of a native view of the engine: where the view sends its size and its input, and where its picture comes
/// from. The view of a WebView (nativeView()) has the WebView as its page; a page that another process draws (the
/// content processes of Motor) gets a view from makeNativeView(). The calls come on the main thread.
class ViewPage
{
public:
    virtual ~ViewPage() = default;
    virtual void setFrame(float width, float height) = 0;
    virtual void setDeviceScale(float scale) = 0;
    virtual void setPrefersDarkColorScheme(bool dark) = 0;
    virtual void setFocused(bool focused) = 0;
    virtual void mouseMove(float x, float y, int modifiers) = 0;
    virtual void mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers) = 0;
    virtual void mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers) = 0;
    virtual void mouseExit() = 0;
    virtual void scrollWheel(float x, float y, float deltaX, float deltaY, int modifiers) = 0;
    virtual void keyDown(const KeyEventInfo& key) = 0;
    virtual void keyUp(const KeyEventInfo& key) = 0;
    virtual void copy() = 0;
    virtual void cut() = 0;
    virtual void paste() = 0;
    virtual void selectAll() = 0;
    /// Text of an input method. (Windows; the view of macOS sends it as keys.)
    virtual void insertText(const std::string& text) { (void)text; }
    /// Files are dragged over the view (WebView::dragMove): true when the page takes them. (Windows.)
    virtual bool dragMove(float x, float y, int modifiers, const std::vector<std::string>& types)
    {
        (void)x, (void)y, (void)modifiers, (void)types;
        return false;
    }
    virtual void dragExit() {}
    /// The files `paths` were dropped.
    virtual void dropFiles(float x, float y, int modifiers, const std::vector<std::string>& paths) { (void)x, (void)y, (void)modifiers, (void)paths; }
    virtual AccessibilityNode accessibilityTree() = 0;
    virtual bool accessibilityPress(std::uint64_t id) = 0;
    virtual bool accessibilityFocus(std::uint64_t id) = 0;
    /// The picture of a page that another process draws: the pixels of the last frame go to `copy` (B, G, R, A
    /// premultiplied; rows from the top, of `stride` bytes; `width` x `height` device pixels). False: no frame yet.
    virtual bool frame(const std::function<void(const std::uint8_t* pixels, std::size_t stride, std::size_t width, std::size_t height)>& copy) = 0;
    /// The parts of the picture (device pixels) that changed since the last frame(). False: all of it. (Windows.)
    virtual bool frameDamage(std::vector<platform::PixelRect>& rects)
    {
        (void)rects;
        return false;
    }
};

#if defined(__APPLE__) || defined(_WIN32)
/// A native view (an NSView of the class WebKitView, or a child window of that class) for a page that is not a WebView of this process, `width` x
/// `height` points. After releaseNativeView the view calls the page no more.
void* makeNativeView(ViewPage& page, float width, float height);
void releaseNativeView(void* view);
/// What the page of such a view asks of it: draw the next frame, show a cursor, show a tool tip (empty: none).
void viewNeedsDisplay(void* view);
/// The accessibility tree of the page changed: the view asks the page again and tells the assistive applications.
void viewAccessibilityChanged(void* view);
void setViewCursor(void* view, CursorType cursor);
void setViewToolTip(void* view, const std::string& text);
#endif

class WebView
{
public:
    explicit WebView(const WebViewConfiguration& configuration = WebViewConfiguration());
    ~WebView();
    WebView(const WebView&) = delete;
    WebView& operator=(const WebView&) = delete;

    const WebViewConfiguration& configuration() const { return configuration_; }

    NavigationDelegate* navigationDelegate = nullptr;
    UIDelegate* uiDelegate = nullptr;
    WebViewHost* host = nullptr;

    // Loading.
    Navigation load(const URLRequest& request);
    Navigation loadHTMLString(const std::string& html, const std::string& baseUrl = "about:blank");
    Navigation loadFileURL(const std::string& path);
    Navigation reload();
    Navigation goBack();
    Navigation goForward();
    Navigation goToBackForwardListItem(int offset);
    void stopLoading();
    bool canGoBack() const;
    bool canGoForward() const;
    const BackForwardList& backForwardList() const;

    // State (WKWebView's observable properties). `onChange` runs after any of them changed.
    std::string url() const;
    std::string title() const;
    bool isLoading() const;
    double estimatedProgress() const;
    bool hasOnlySecureContent() const;
    /// A video or audio element plays, not muted, with a volume above 0 (the audio indicator of a tab).
    bool isPlayingAudio() const;
    /// An element of the page covers the view (the Fullscreen API).
    bool isFullscreen() const;
    void exitFullscreen();
    /// The hosts of the trackers that the page and its frames asked for and did not get, with the count of requests.
    std::vector<std::pair<std::string, int>> blockedTrackers() const;
    /// The connection of the page: the TLS version and the issuer of the server's certificate. Empty without https.
    struct TLSInfo
    {
        std::string version;  ///< "TLSv1.3"
        std::string issuer;   ///< the organization (or else the common name) of the issuer
    };
    TLSInfo tlsInfo() const;
    std::function<void(WebView&)> onChange;

    // Script.
    /// Run `source` in the page; `completion` gets the result as JSON (or an error). The result of a promise is
    /// the value it settles with.
    void evaluateJavaScript(const std::string& source,
                            std::function<void(const std::string& json, const Error* error)> completion = nullptr);
    std::string customUserAgent;
    std::string userAgent() const;

    /// Load a resource with the loader of this view. `completion` runs on the main thread: the response and its
    /// body, or an error. The request sends no cookies and stores none. A new document of the view cancels the load:
    /// then `completion` does not run.
    void loadResource(const URLRequest& request,
                      std::function<void(const URLResponse&, const std::string& body, const Error* error)> completion);

    // Size, zoom, scrolling.
    void setFrame(float width, float height);
    float width() const;
    float height() const;
    void setPageZoom(float zoom);
    float pageZoom() const;
    void setDeviceScale(float scale);  ///< device pixels per CSS px (Retina: 2)
    /// The user prefers a dark color scheme: prefers-color-scheme is dark, and a page that takes a dark scheme
    /// (color-scheme) gets the dark system colors.
    void setPrefersDarkColorScheme(bool dark);
    float scrollX() const;
    float scrollY() const;
    void scrollTo(float x, float y);
    float contentWidth() const;
    float contentHeight() const;

    // Drawing.
    /// The view's display list for its current frame: draw it at the view's size (scrolling is in it).
    const DisplayList& displayList();
    /// How the picture of displayList() changed since the last call of takeDamage (the first call: all of it). A view
    /// that keeps its last picture draws only the damage; a view that draws the whole list each time needs no call.
    Damage takeDamage();
    /// A bitmap of the view through the platform's renderer.
    void takeSnapshot(const SnapshotConfiguration& config, std::function<void(const platform::Bitmap*, const Error*)> completion);

    // Input, in view coordinates (CSS px before the zoom).
    void mouseMove(float x, float y, int modifiers = 0);
    void mouseDown(float x, float y, MouseButton button = MouseButton::Left, int clickCount = 1, int modifiers = 0);
    void mouseUp(float x, float y, MouseButton button = MouseButton::Left, int clickCount = 1, int modifiers = 0);
    void mouseExit();
    void scrollWheel(float x, float y, float deltaX, float deltaY, int modifiers = 0);
    /// True when the page handled the key (the application should not use it as a menu shortcut).
    bool keyDown(const KeyEventInfo& key);
    void keyUp(const KeyEventInfo& key);
    /// Text from an input method (IME): typed into the focused field.
    void insertText(const std::string& text);
    /// The user drags files with these MIME types over the view (the page does not get their names before the drop). True:
    /// the page takes a drop here.
    bool dragMove(float x, float y, int modifiers, const std::vector<std::string>& types);
    void dragExit();
    /// The user dropped the files.
    void dropFiles(float x, float y, int modifiers, std::vector<WebFile> files);
    void setFocused(bool focused);
    bool hasEditableFocus() const;
    /// Edit commands of the application's menu.
    void copy();
    void cut();
    void paste();
    void selectAll();
    std::string selectedText() const;
    /// Find text in the page (a find bar): scrolls to the match and selects it. False when not found.
    bool findString(const std::string& text, bool backwards = false, bool caseSensitive = false);
    /// The count of the matches that findString finds in the page, one after the other.
    int countMatches(const std::string& text, bool caseSensitive = false);

    // Accessibility (stage 1: the main frame).
    /// The page and, as its children in document order, its headings, links, buttons, form fields, images with a text
    /// alternative, and the text between them. Nothing that does not show (display: none, aria-hidden).
    AccessibilityNode accessibilityTree();
    /// The action of an item of the last tree, as a click of the user (a link goes to its address). False when the
    /// item is gone.
    bool accessibilityPress(std::uint64_t id);
    /// The focus to an item of the last tree (a form field). False when the item is gone or cannot have the focus.
    bool accessibilityFocus(std::uint64_t id);

#if defined(__APPLE__) || defined(_WIN32)
    /// The whole page as a PDF file: pages of pageWidth x pageHeight points, with a margin, and the page scaled to the
    /// width between the margins (never up). False when the file cannot be written.
    bool exportPDF(const std::string& path, float pageWidth = 612, float pageHeight = 792, float margin = 36);
    /// The same PDF as bytes (for a process that cannot write files). Empty when there is no room between the margins.
    std::string exportPDFData(float pageWidth = 612, float pageHeight = 792, float margin = 36);
    /// The NSView (an object of the class WebKitView) that shows this view, made at the first call. On Windows: the
    /// HWND of a child window (class "WebKitView"); put it in a window with SetParent, and give it the size of its place.
    void* nativeView();
#endif

    Page& page() { return *page_; }

private:
#if defined(__APPLE__) || defined(_WIN32)
    void releaseNativeView();
#endif
    WebViewConfiguration configuration_;
    std::unique_ptr<Page> page_;
    void* nativeView_ = nullptr;
};

/// `url` without the query parameters whose only purpose is to track a click (fbclid, gclid, utm_..., and others). The
/// view does this itself for the navigations of its main frame; an application can use it for an address that it copies.
std::string removeTrackingParameters(const std::string& url);
/// The site of a host: its registrable domain by the Public Suffix List ("www.example.co.uk" gives "example.co.uk"), as
/// WebViewConfiguration::trackerBlockingExceptions has it.
std::string siteOfHost(const std::string& host);
/// The name, the type and the time of the file at `path` (UTF-8), without its data. False: no file (a folder too).
bool describeFile(const std::string& path, WebFile& file);
/// The same with its data.
bool readFile(const std::string& path, WebFile& file);

/// The version of the library ("0.1.0").
const char* version();

}  // namespace webkit
