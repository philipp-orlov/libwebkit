// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The API of the library: WebView and what goes with it (the back-forward list, the data store, cookies).

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

#if defined(__APPLE__)
#include <stdlib.h>
#endif

#include "net/cookies.hpp"
#include "net/hsts.hpp"
#include "net/public_suffix.hpp"
#include "net/tracking_params.hpp"
#include "page/page.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

const char* version() { return "0.1.0"; }

std::string removeTrackingParameters(const std::string& url)
{
    Url parsed = Url::parse(url);
    return parsed.valid && removeTrackingParameters(parsed) ? parsed.href() : url;
}

std::string siteOfHost(const std::string& host) { return registrableDomain(host); }

bool describeFile(const std::string& path, WebFile& file)
{
    namespace fs = std::filesystem;
    std::error_code bad;
    const fs::path p = fs::u8path(path);
    if (!fs::is_regular_file(p, bad))
        return false;
    const auto name = p.filename().u8string();
    file.name.assign(name.begin(), name.end());
    // (The types that a page asks for, besides those of the file: URLs.)
    static const std::pair<const char*, const char*> types[] = {
        {".mp4", "video/mp4"},   {".mov", "video/quicktime"}, {".webm", "video/webm"},     {".mp3", "audio/mpeg"}, {".m4a", "audio/mp4"},
        {".wav", "audio/wav"},   {".ogg", "audio/ogg"},       {".zip", "application/zip"}, {".csv", "text/csv"},   {".md", "text/markdown"},
        {".tif", "image/tiff"},  {".tiff", "image/tiff"},     {".heic", "image/heic"},     {".rtf", "application/rtf"},
        {".doc", "application/msword"},
        {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {".xls", "application/vnd.ms-excel"},
        {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {".ppt", "application/vnd.ms-powerpoint"},
        {".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    };
    file.type = mimeTypeForPath(file.name);
    if (file.type == "application/octet-stream") {
        file.type.clear();
        const std::size_t dot = file.name.rfind('.');
        const std::string extension = dot == std::string::npos ? std::string() : asciiLower(file.name.substr(dot));
        for (const auto& t : types)
            if (extension == t.first)
                file.type = t.second;
    }
    // (The clock of the files has another start on each system.)
    const auto age = fs::file_time_type::clock::now() - fs::last_write_time(p, bad);
    const auto time = std::chrono::system_clock::now().time_since_epoch() - age;
    file.lastModified = bad ? 0 : double(std::chrono::duration_cast<std::chrono::milliseconds>(time).count());
    return true;
}

bool readFile(const std::string& path, WebFile& file)
{
    if (!describeFile(path, file))
        return false;
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in)
        return false;
    file.data = std::make_shared<const std::string>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// ------------------------------------------------------------------------------------- back-forward list ---

const BackForwardListItem* BackForwardList::itemAtIndex(int index) const
{
    const int i = current_ + index;
    if (current_ < 0 || i < 0 || i >= int(entries_.size()))
        return nullptr;
    return &entries_[std::size_t(i)].item;
}

const BackForwardListItem* BackForwardList::currentItem() const { return itemAtIndex(0); }
const BackForwardListItem* BackForwardList::backItem() const { return itemAtIndex(-1); }
const BackForwardListItem* BackForwardList::forwardItem() const { return itemAtIndex(1); }

std::vector<BackForwardListItem> BackForwardList::backList() const
{
    std::vector<BackForwardListItem> out;
    for (int i = 0; i < current_ && i < int(entries_.size()); ++i)
        out.push_back(entries_[std::size_t(i)].item);
    return out;
}

std::vector<BackForwardListItem> BackForwardList::forwardList() const
{
    std::vector<BackForwardListItem> out;
    for (int i = current_ + 1; i < int(entries_.size()); ++i)
        out.push_back(entries_[std::size_t(i)].item);
    return out;
}

// ------------------------------------------------------------------------------------------- data store ---

namespace {

/// Tabs, line breaks and backslashes of a field of the saved files.
std::string escapeField(std::string_view s)
{
    std::string out;
    for (char c : s) {
        if (c == '\\')
            out += "\\\\";
        else if (c == '\t')
            out += "\\t";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else
            out += c;
    }
    return out;
}

std::vector<std::string> splitFields(const std::string& line)
{
    std::vector<std::string> out(1);
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\t') {
            out.emplace_back();
        } else if (c == '\\' && i + 1 < line.size()) {
            const char n = line[++i];
            out.back() += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
        } else {
            out.back() += c;
        }
    }
    return out;
}

std::string defaultDataDirectory()
{
    std::string name = "libwebkit";
#if defined(__APPLE__)
    if (const char* p = getprogname(); p && *p)
        name = p;
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/Library/Application Support/" + name + "/WebsiteData" : std::string();
#elif defined(_WIN32)
    const char* base = std::getenv("LOCALAPPDATA");
    return base ? std::string(base) + "\\" + name + "\\WebsiteData" : std::string();
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        return std::string(xdg) + "/" + name + "/WebsiteData";
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/.local/share/" + name + "/WebsiteData" : std::string();
#endif
}

}  // namespace

std::shared_ptr<WebsiteDataStore> WebsiteDataStore::defaultDataStore()
{
    static std::shared_ptr<WebsiteDataStore> store = std::make_shared<WebsiteDataStore>(defaultDataDirectory());
    return store;
}

std::shared_ptr<WebsiteDataStore> WebsiteDataStore::nonPersistentDataStore() { return std::make_shared<WebsiteDataStore>(); }

WebsiteDataStore::WebsiteDataStore(std::string persistentDirectory)
    : directory_(std::move(persistentDirectory)), jar_(std::make_unique<CookieJar>()), hsts_(std::make_unique<HstsList>()),
      cookieStore_(*jar_)
{
    load();
}

WebsiteDataStore::~WebsiteDataStore() { save(); }

void WebsiteDataStore::load()
{
    if (directory_.empty())
        return;
    namespace fs = std::filesystem;
    std::ifstream cookies(fs::path(directory_) / "cookies.tsv");
    for (std::string line; std::getline(cookies, line);) {
        std::vector<std::string> f = splitFields(line);
        if (f.size() < 8)
            continue;
        Cookie c;
        c.name = f[0];
        c.value = f[1];
        c.domain = f[2];
        c.path = f[3];
        c.expires = std::strtoll(f[4].c_str(), nullptr, 10);
        c.hostOnly = f[5] == "1";
        c.secure = f[6] == "1";
        c.httpOnly = f[7] == "1";
        if (f.size() >= 10) {
            c.sameSite = f[8] == "strict" ? SameSite::Strict : f[8] == "none" ? SameSite::None : SameSite::Lax;
            c.partition = f[9];
        }
        jar_->insert(std::move(c));
    }
    std::ifstream hsts(fs::path(directory_) / "hsts.tsv");
    for (std::string line; std::getline(hsts, line);) {
        std::vector<std::string> f = splitFields(line);
        if (f.size() >= 3)
            hsts_->insert({f[0], std::strtoll(f[1].c_str(), nullptr, 10), f[2] == "1"});
    }
    for (auto [file, areas] : {std::pair{"localstorage.tsv", &local_}, std::pair{"indexeddb.tsv", &databases_}}) {
        std::ifstream storage(fs::path(directory_) / file);
        for (std::string line; std::getline(storage, line);) {
            std::vector<std::string> f = splitFields(line);
            if (f.size() < 3)
                continue;
            if (f[0].find('^') == std::string::npos) {
                // Saved before the storage had parts: the key was the origin. It becomes that of a top page of its site.
                const Url origin = Url::parse(f[0]);
                f[0] = (origin.valid && !origin.host.empty() ? registrableDomain(origin.host) : f[0]) + "^" + f[0];
            }
            (*areas)[f[0]].emplace_back(f[1], f[2]);
        }
    }
}

void WebsiteDataStore::save()
{
    if (directory_.empty())
        return;
    namespace fs = std::filesystem;
    std::error_code error;
    fs::create_directories(directory_, error);
    if (error)
        return;
    {
        // Session cookies end with the run.
        std::ofstream out(fs::path(directory_) / "cookies.tsv", std::ios::trunc);
        for (const Cookie& c : jar_->all()) {
            if (c.expires < 0)
                continue;
            out << escapeField(c.name) << '\t' << escapeField(c.value) << '\t' << escapeField(c.domain) << '\t'
                << escapeField(c.path) << '\t' << c.expires << '\t' << (c.hostOnly ? 1 : 0) << '\t' << (c.secure ? 1 : 0)
                << '\t' << (c.httpOnly ? 1 : 0) << '\t'
                << (c.sameSite == SameSite::Strict ? "strict" : c.sameSite == SameSite::None ? "none" : "lax") << '\t'
                << escapeField(c.partition) << '\n';
        }
    }
    {
        std::ofstream out(fs::path(directory_) / "hsts.tsv", std::ios::trunc);
        for (const HstsList::Entry& e : hsts_->all(std::time(nullptr)))
            out << escapeField(e.host) << '\t' << e.expires << '\t' << (e.includeSubDomains ? 1 : 0) << '\n';
    }
    // (With a backend, the backend keeps the storage; the files of an earlier run stay as they are.)
    for (auto [file, areas] : {std::pair{"localstorage.tsv", &local_}, std::pair{"indexeddb.tsv", &databases_}}) {
        if (backend_)
            break;
        std::ofstream out(fs::path(directory_) / file, std::ios::trunc);
        for (const auto& area : *areas)
            for (const auto& kv : area.second)
                out << escapeField(area.first) << '\t' << escapeField(kv.first) << '\t' << escapeField(kv.second) << '\n';
    }
}

// The sites of a storage key ("site^origin"): the site of the top page and the site of the origin.
static std::vector<std::string> sitesOfStorageKey(const std::string& key)
{
    std::vector<std::string> sites;
    const std::size_t caret = key.find('^');
    if (caret == std::string::npos)
        return sites;
    const std::string top = key.substr(0, caret);
    if (!top.empty() && top != "null" && top.find("://") == std::string::npos)
        sites.push_back(top);
    const std::string host = Url::parse(key.substr(caret + 1)).host;
    if (!host.empty())
        sites.push_back(registrableDomain(host));
    return sites;
}

std::vector<std::string> WebsiteDataStore::sitesWithData()
{
    std::set<std::string> sites;
    for (const Cookie& c : jar_->all()) {
        sites.insert(registrableDomain(c.domain));
        if (!c.partition.empty())
            sites.insert(c.partition);
    }
    for (const auto* areas : {&local_, &databases_})
        for (const auto& [key, area] : *areas)
            if (!area.empty())
                for (std::string& site : sitesOfStorageKey(key))
                    sites.insert(std::move(site));
    if (backend_)
        for (StorageBackend::Area area : {StorageBackend::Area::LocalStorage, StorageBackend::Area::IndexedDB})
            for (const std::string& key : backend_->keys(area))
                for (std::string& site : sitesOfStorageKey(key))
                    sites.insert(std::move(site));
    return std::vector<std::string>(sites.begin(), sites.end());
}

void WebsiteDataStore::removeData(const std::set<std::string>& sites)
{
    for (const Cookie& c : jar_->all())
        if (sites.count(registrableDomain(c.domain)) || (!c.partition.empty() && sites.count(c.partition)))
            jar_->remove(c.domain, c.name, c.path);
    const auto matches = [&](const std::string& key) {
        const std::vector<std::string> of = sitesOfStorageKey(key);
        return std::any_of(of.begin(), of.end(), [&](const std::string& s) { return sites.count(s) > 0; });
    };
    for (auto* areas : {&local_, &databases_})
        for (auto it = areas->begin(); it != areas->end();) {
            const bool match = matches(it->first);
            if (match)
                loaded_.erase({areas == &local_ ? 0 : 1, it->first});
            it = match ? areas->erase(it) : std::next(it);
        }
    if (backend_)
        for (StorageBackend::Area area : {StorageBackend::Area::LocalStorage, StorageBackend::Area::IndexedDB})
            for (const std::string& key : backend_->keys(area))
                if (matches(key))
                    backend_->clear(area, key);
    const std::int64_t now = std::time(nullptr);
    std::vector<HstsList::Entry> keep;
    for (const HstsList::Entry& e : hsts_->all(now))
        if (!sites.count(registrableDomain(e.host)))
            keep.push_back(e);
    hsts_->clear();
    for (const HstsList::Entry& e : keep)
        hsts_->insert(e);
    save();
}

void WebsiteDataStore::removeAllData(std::function<void()> completion)
{
    jar_->clear();
    hsts_->clear();
    local_.clear();
    databases_.clear();
    loaded_.clear();
    if (backend_)
        for (StorageBackend::Area area : {StorageBackend::Area::LocalStorage, StorageBackend::Area::IndexedDB})
            for (const std::string& key : backend_->keys(area))
                backend_->clear(area, key);
    save();
    if (completion)
        completion();
}

WebsiteDataStore::StorageArea& WebsiteDataStore::area(StorageBackend::Area area, const std::string& key)
{
    std::map<std::string, StorageArea>& areas = area == StorageBackend::Area::LocalStorage ? local_ : databases_;
    StorageArea& items = areas[key];
    if (backend_ && loaded_.insert({int(area), key}).second)
        items = backend_->load(area, key);
    return items;
}

void WebsiteDataStore::setStorageBackend(std::shared_ptr<StorageBackend> backend)
{
    backend_ = std::move(backend);
    loaded_.clear();
    if (!backend_)
        return;
    const bool empty = backend_->keys(StorageBackend::Area::LocalStorage).empty() && backend_->keys(StorageBackend::Area::IndexedDB).empty();
    for (auto [area, areas] : {std::pair{StorageBackend::Area::LocalStorage, &local_}, std::pair{StorageBackend::Area::IndexedDB, &databases_}}) {
        if (!empty) {
            areas->clear();
            continue;
        }
        for (const auto& [key, items] : *areas) {
            for (const auto& kv : items)
                backend_->set(area, key, kv.first, &kv.second);
            loaded_.insert({int(area), key});
        }
    }
}

void WebsiteDataStore::storageChanged(StorageBackend::Area area, const std::string& key, const std::string* name, const std::string* value)
{
    if (!backend_)
        return;
    if (name)
        backend_->set(area, key, *name, value);
    else
        backend_->clear(area, key);
}

std::string WebsiteDataStore::scriptCookies(const std::string& url, const std::string& firstParty)
{
    if (backend_)
        if (std::optional<std::string> cookies = backend_->scriptCookies(url, firstParty))
            return *cookies;
    return jar_->get(Url::parse(url), cookieContextOf(firstParty, true));
}

void WebsiteDataStore::setScriptCookie(const std::string& url, const std::string& firstParty, const std::string& line)
{
    if (backend_ && backend_->setScriptCookie(url, firstParty, line))
        return;
    jar_->set(Url::parse(url), line, cookieContextOf(firstParty, true));
}

void HTTPCookieStore::getAllCookies(std::function<void(std::vector<HTTPCookie>)> completion)
{
    std::vector<HTTPCookie> out;
    for (const Cookie& c : jar_.all()) {
        HTTPCookie h;
        h.name = c.name;
        h.value = c.value;
        h.domain = c.hostOnly ? c.domain : "." + c.domain;
        h.path = c.path;
        h.expiresDate = c.expires < 0 ? 0 : double(c.expires);
        h.secure = c.secure;
        h.httpOnly = c.httpOnly;
        out.push_back(std::move(h));
    }
    if (completion)
        completion(std::move(out));
}

void HTTPCookieStore::setCookie(const HTTPCookie& cookie, std::function<void()> completion)
{
    Cookie c;
    c.name = cookie.name;
    c.value = cookie.value;
    c.hostOnly = cookie.domain.empty() || cookie.domain[0] != '.';
    c.domain = asciiLower(c.hostOnly ? cookie.domain : cookie.domain.substr(1));
    c.path = cookie.path.empty() ? std::string("/") : cookie.path;
    c.expires = cookie.expiresDate > 0 ? std::int64_t(cookie.expiresDate) : -1;
    c.secure = cookie.secure;
    c.httpOnly = cookie.httpOnly;
    jar_.insert(std::move(c));
    if (completion)
        completion();
}

void HTTPCookieStore::deleteCookie(const HTTPCookie& cookie, std::function<void()> completion)
{
    const std::string domain = asciiLower(!cookie.domain.empty() && cookie.domain[0] == '.' ? cookie.domain.substr(1) : cookie.domain);
    jar_.remove(domain, cookie.name, cookie.path.empty() ? std::string("/") : cookie.path);
    if (completion)
        completion();
}

// --------------------------------------------------------------------------------------------- web view ---

WebView::WebView(const WebViewConfiguration& configuration)
    : configuration_(configuration), page_(std::make_unique<Page>(*this, configuration_))
{
}

WebView::~WebView()
{
#if defined(__APPLE__) || defined(_WIN32)
    releaseNativeView();
#endif
    page_.reset();
}

Navigation WebView::load(const URLRequest& request) { return page_->load(request, NavigationType::Other); }

Navigation WebView::loadHTMLString(const std::string& html, const std::string& baseUrl)
{
    Url base = Url::parse(baseUrl.empty() ? std::string("about:blank") : baseUrl);
    if (!base.valid)
        base = Url::parse("about:blank");
    return page_->loadHtml(html, base);
}

Navigation WebView::loadFileURL(const std::string& path)
{
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    std::string url = "file://";
    for (char c : (error ? std::filesystem::path(path) : absolute).generic_string()) {
        if (c == ' ')
            url += "%20";
        else if (c == '#')
            url += "%23";
        else if (c == '?')
            url += "%3F";
        else
            url += c;
    }
#if defined(_WIN32)
    url.insert(7, "/");
#endif
    return load(URLRequest(url));
}

Navigation WebView::reload()
{
    URLRequest request(url());
    if (const auto* e = page_->history.currentItem(); e && request.url.empty())
        request.url = e->url;
    return page_->load(request, NavigationType::Reload);
}

Navigation WebView::goBack() { return page_->goTo(-1); }
Navigation WebView::goForward() { return page_->goTo(1); }
Navigation WebView::goToBackForwardListItem(int offset) { return page_->goTo(offset); }
void WebView::stopLoading() { page_->stop(); }
bool WebView::canGoBack() const { return page_->history.backItem() != nullptr; }
bool WebView::canGoForward() const { return page_->history.forwardItem() != nullptr; }
const BackForwardList& WebView::backForwardList() const { return page_->history; }

std::string WebView::url() const
{
    Document* doc = page_->currentDocument();
    if (page_->loading && doc && doc->url.href() == "about:blank" && !page_->navigation.url.empty())
        return page_->navigation.url;
    return doc ? doc->url.href() : std::string();
}

std::string WebView::title() const
{
    Document* doc = page_->currentDocument();
    return doc ? doc->title() : std::string();
}

bool WebView::isLoading() const { return page_->loading; }
double WebView::estimatedProgress() const { return page_->progress; }
bool WebView::isPlayingAudio() const { return page_->playingAudio(); }
bool WebView::isFullscreen() const { return page_->fullscreenElement() != nullptr; }
void WebView::exitFullscreen() { page_->exitFullscreen(); }

bool WebView::hasOnlySecureContent() const
{
    Document* doc = page_->currentDocument();
    return doc && doc->url.scheme == "https" && !page_->showedInsecureContent();
}

std::vector<std::pair<std::string, int>> WebView::blockedTrackers() const { return page_->blockedTrackers(); }

WebView::TLSInfo WebView::tlsInfo() const
{
    Document* doc = page_->currentDocument();
    if (!doc || doc->url.scheme != "https")
        return TLSInfo();
    return TLSInfo{page_->tlsVersion(), page_->tlsIssuer()};
}

void WebView::evaluateJavaScript(const std::string& source, std::function<void(const std::string&, const Error*)> completion)
{
    page_->evaluate(source, std::move(completion));
}

std::string WebView::userAgent() const { return page_->userAgent(); }

void WebView::loadResource(const URLRequest& request,
                           std::function<void(const URLResponse&, const std::string&, const Error*)> completion)
{
    ResourceRequest rq;
    rq.url = Url::parse(request.url);
    rq.method = request.httpMethod;
    rq.headers = request.headers;
    rq.body = request.httpBody;
    rq.credentials = false;
    page_->loader().load(std::move(rq), [url = request.url, completion = std::move(completion)](ResourceResponse&& r) {
        URLResponse response;
        response.url = r.url.href();
        response.statusCode = r.status;
        response.mimeType = r.mimeType;
        response.headers = r.headers;
        if (r.status == 0) {
            const Error error{ErrorNetwork, "NSURLErrorDomain", r.error, url};
            completion(response, std::string(), &error);
            return;
        }
        completion(response, r.body, nullptr);
    });
}

void WebView::setFrame(float w, float h) { page_->setViewport(w, h); }
float WebView::width() const { return page_->viewWidth; }
float WebView::height() const { return page_->viewHeight; }
void WebView::setPageZoom(float zoom) { page_->setZoom(zoom); }
float WebView::pageZoom() const { return page_->zoom; }
void WebView::setDeviceScale(float scale) { page_->setDeviceScale(scale); }
void WebView::setPrefersDarkColorScheme(bool dark) { page_->setDark(dark); }
float WebView::scrollX() const { return page_->pageScrollX; }
float WebView::scrollY() const { return page_->pageScrollY; }
void WebView::scrollTo(float x, float y) { page_->scrollTo(x, y); }

float WebView::contentWidth() const
{
    page_->updateLayout();
    return page_->layoutResult.documentWidth;
}

float WebView::contentHeight() const
{
    page_->updateLayout();
    return page_->layoutResult.documentHeight;
}

const DisplayList& WebView::displayList() { return page_->paint(); }
Damage WebView::takeDamage() { return page_->takeDamage(); }

void WebView::takeSnapshot(const SnapshotConfiguration& config, std::function<void(const platform::Bitmap*, const Error*)> completion)
{
    const DisplayList& list = page_->paint();
    const float cssWidth = page_->viewportWidth(), cssHeight = page_->viewportHeight();
    const float scale = page_->zoom * (config.snapshotWidth > 0 ? config.snapshotWidth / (config.width > 0 ? config.width : page_->viewWidth) : 1.f);
    platform::Bitmap full;
    platform::Platform& p = page_->platform();
    if (!p.render(list, int(std::ceil(cssWidth * scale)), int(std::ceil(cssHeight * scale)), scale, full)) {
        Error e{ErrorFrameLoadInterrupted, "WKErrorDomain", "The platform cannot draw a snapshot.", url()};
        if (completion)
            completion(nullptr, &e);
        return;
    }
    if (config.width <= 0 || config.height <= 0) {
        if (completion)
            completion(&full, nullptr);
        return;
    }
    // The part of the view that was asked for.
    platform::Bitmap part;
    const float s = scale / page_->zoom;
    const int x0 = std::clamp(int(config.x * s), 0, full.width), y0 = std::clamp(int(config.y * s), 0, full.height);
    part.width = std::clamp(int(config.width * s), 0, full.width - x0);
    part.height = std::clamp(int(config.height * s), 0, full.height - y0);
    part.pixels.resize(std::size_t(part.width) * std::size_t(part.height) * 4);
    for (int y = 0; y < part.height; ++y)
        std::copy_n(&full.pixels[(std::size_t(y0 + y) * std::size_t(full.width) + std::size_t(x0)) * 4], std::size_t(part.width) * 4,
                    &part.pixels[std::size_t(y) * std::size_t(part.width) * 4]);
    if (completion)
        completion(&part, nullptr);
}

void WebView::mouseMove(float x, float y, int modifiers) { page_->mouseMove(x, y, modifiers); }
void WebView::mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers) { page_->mouseDown(x, y, button, clickCount, modifiers); }
void WebView::mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers) { page_->mouseUp(x, y, button, clickCount, modifiers); }
void WebView::mouseExit() { page_->mouseExit(); }
void WebView::scrollWheel(float x, float y, float dx, float dy, int modifiers) { page_->wheel(x, y, dx, dy, modifiers); }
bool WebView::keyDown(const KeyEventInfo& key) { return page_->keyDown(key); }
void WebView::keyUp(const KeyEventInfo& key) { page_->keyUp(key); }
void WebView::insertText(const std::string& text) { page_->insertText(text); }
bool WebView::dragMove(float x, float y, int modifiers, const std::vector<std::string>& types) { return page_->dragMove(x, y, modifiers, types); }
void WebView::dragExit() { page_->dragExit(); }
void WebView::dropFiles(float x, float y, int modifiers, std::vector<WebFile> files) { page_->dropFiles(x, y, modifiers, std::move(files)); }
void WebView::setFocused(bool focused) { page_->setViewFocused(focused); }
bool WebView::hasEditableFocus() const { return page_->editableFocus(); }
void WebView::copy() { page_->copy(); }
void WebView::cut() { page_->cut(); }
void WebView::paste() { page_->paste(); }
void WebView::selectAll() { page_->selectAll(); }
std::string WebView::selectedText() const { return page_->selectedText(); }
bool WebView::findString(const std::string& text, bool backwards, bool caseSensitive) { return page_->find(text, backwards, caseSensitive); }
int WebView::countMatches(const std::string& text, bool caseSensitive) { return page_->countMatches(text, caseSensitive); }
AccessibilityNode WebView::accessibilityTree() { return page_->accessibilityTree(); }
bool WebView::accessibilityPress(std::uint64_t id) { return page_->accessibilityPress(id); }
bool WebView::accessibilityFocus(std::uint64_t id) { return page_->accessibilityFocus(id); }

}  // namespace webkit
