// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The page: navigation, the document's loads and scripts, history, the frame loop. Input is in input.cpp.

#include "page/page.hpp"

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <unordered_set>

#include "base/string.hpp"
#include "dom/selector_query.hpp"
#include "net/cookies.hpp"
#include "net/cors.hpp"
#include "net/blocklist.hpp"
#include "page/fingerprint.hpp"
#include "net/mixed_content.hpp"
#include "net/public_suffix.hpp"
#include "net/tracking_params.hpp"
#include "page/csp.hpp"
#include "page/download.hpp"
#if WEBKIT_WITH_SERVICE_WORKERS
#include "page/service_worker.hpp"
#endif
#include "paint/painter.hpp"
#include "style/resolver.hpp"
#include "svg/svg.hpp"

namespace webkit {

namespace {

std::string escapeHtml(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

bool hasToken(std::string_view list, std::string_view token)
{
    while (!list.empty()) {
        while (!list.empty() && isAsciiSpace(list[0]))
            list.remove_prefix(1);
        std::size_t end = 0;
        while (end < list.size() && !isAsciiSpace(list[end]))
            ++end;
        if (end && equalsIgnoringCase(list.substr(0, end), token))
            return true;
        list.remove_prefix(end);
    }
    return false;
}

bool isJavaScriptType(std::string_view type)
{
    static const char* const kTypes[] = {"", "text/javascript", "application/javascript", "text/ecmascript",
                                         "application/ecmascript", "application/x-javascript", "text/x-javascript",
                                         "text/jscript", "text/livescript", "text/x-ecmascript"};
    for (const char* t : kTypes)
        if (equalsIgnoringCase(type, t))
            return true;
    return false;
}

/// A length of a `sizes` attribute in px: px, vw, vh, em and rem (16 px), and a calc() that adds and subtracts those.
/// Negative when the text is no such length.
float sourceLength(std::string_view text, const css::MediaEnvironment& env)
{
    text = trimSpace(text);
    if (text.size() > 6 && equalsIgnoringCase(text.substr(0, 5), "calc(") && text.back() == ')')
        text = text.substr(5, text.size() - 6);
    float sum = 0;
    float sign = 1;
    bool any = false;
    while (!(text = trimSpace(text)).empty()) {
        if (any) {
            if (text[0] != '+' && text[0] != '-')
                return -1;
            sign = text[0] == '-' ? -1.f : 1.f;
            text = trimSpace(text.substr(1));
        }
        const std::string term(text.substr(0, text.find_first_of(" \t\n")));
        char* end = nullptr;
        const float value = std::strtof(term.c_str(), &end);
        const std::string_view unit(end);
        if (end == term.c_str())
            return -1;
        float px;
        if (equalsIgnoringCase(unit, "px") || (unit.empty() && value == 0))
            px = value;
        else if (equalsIgnoringCase(unit, "vw"))
            px = value * env.width / 100;
        else if (equalsIgnoringCase(unit, "vh"))
            px = value * env.height / 100;
        else if (equalsIgnoringCase(unit, "em") || equalsIgnoringCase(unit, "rem"))
            px = value * 16;
        else
            return -1;
        sum += sign * px;
        any = true;
        text.remove_prefix(term.size());
    }
    return any ? std::max(0.f, sum) : -1;
}

/// The width of the place of an image, from its `sizes`: the length of the first entry whose media condition holds
/// (the last entry has none). The viewport's width without one.
float sourceSize(std::string_view sizes, const css::MediaEnvironment& env)
{
    while (!sizes.empty()) {
        // (A comma inside parentheses is part of the entry.)
        std::size_t end = 0;
        for (int depth = 0; end < sizes.size() && (sizes[end] != ',' || depth > 0); ++end)
            depth += sizes[end] == '(' ? 1 : sizes[end] == ')' ? -1 : 0;
        const std::string_view entry = trimSpace(sizes.substr(0, end));
        sizes.remove_prefix(std::min(sizes.size(), end + 1));
        if (entry.empty())
            continue;
        // The length is the last word, or the last function.
        std::size_t at = entry.size();
        if (entry.back() == ')') {
            for (int depth = 0; at > 0;) {
                --at;
                depth += entry[at] == ')' ? 1 : entry[at] == '(' ? -1 : 0;
                if (depth == 0)
                    break;
            }
        }
        while (at > 0 && !isAsciiSpace(entry[at - 1]))
            --at;
        const std::string_view condition = trimSpace(entry.substr(0, at));
        const float length = sourceLength(entry.substr(at), env);
        if (length < 0 || (!condition.empty() && !css::evaluate(css::parseMediaQueryList(condition), env)))
            continue;
        return length;
    }
    return env.width;
}

/// The source to load from a srcset: the candidate nearest to the screen's density (x), or the narrowest that
/// covers the place of the image, `slotWidth` wide (w).
std::string pickSrcset(std::string_view srcset, float density, float slotWidth, float& pickedDensity)
{
    std::string best;
    pickedDensity = 1;
    float bestScore = 1e9f;
    while (!srcset.empty()) {
        while (!srcset.empty() && (isAsciiSpace(srcset[0]) || srcset[0] == ','))
            srcset.remove_prefix(1);
        std::size_t end = 0;
        while (end < srcset.size() && !isAsciiSpace(srcset[end]))
            ++end;
        std::string url(srcset.substr(0, end));
        srcset.remove_prefix(end);
        if (!url.empty() && url.back() == ',') {
            url.pop_back();
        } else {
            const std::size_t comma = srcset.find(',');
            std::string_view descriptor = trimSpace(srcset.substr(0, comma));
            srcset.remove_prefix(comma == std::string_view::npos ? srcset.size() : comma);
            float value = 1;
            char kind = 'x';
            if (!descriptor.empty()) {
                kind = descriptor.back();
                value = std::strtof(std::string(descriptor.substr(0, descriptor.size() - 1)).c_str(), nullptr);
            }
            const float want = kind == 'w' ? slotWidth * density : density;
            const float score = value >= want ? value - want : (want - value) * 4;
            if (url.empty() || score >= bestScore)
                continue;
            bestScore = score;
            best = url;
            // (An image of w pixels in a place of `slotWidth` px has that many pixels per px.)
            pickedDensity = value <= 0 ? 1 : kind == 'x' ? value : slotWidth > 0 ? value / slotWidth : 1;
            continue;
        }
        if (url.empty())
            continue;
        const float score = std::abs(1 - density);
        if (score < bestScore) {
            bestScore = score;
            best = url;
            pickedDensity = 1;
        }
    }
    return best;
}

}  // namespace

// --------------------------------------------------------------------------------------------------- page ---

namespace {

/// The pages by frame id (the main thread's).
std::unordered_map<std::uint64_t, Page*>& frameRegistry()
{
    static std::unordered_map<std::uint64_t, Page*> pages;
    return pages;
}

std::uint64_t registerFrame(Page* page)
{
    static std::uint64_t next = 0;
    frameRegistry()[++next] = page;
    return next;
}

}  // namespace

Page::Page(WebView& view, const WebViewConfiguration& configuration, Page* parent, Element* owner)
    : view_(view),
      config_(configuration),
      platform_(configuration.strictFingerprintProtection
                    ? strictPlatform(configuration.platform ? *configuration.platform : platform::defaultPlatform())
                    : configuration.platform ? *configuration.platform : platform::defaultPlatform()),
      store_(parent ? parent->store_
                    : configuration.websiteDataStore ? configuration.websiteDataStore : WebsiteDataStore::nonPersistentDataStore()),
      loader_(platform_.runLoop(), parent ? parent->loader_.fetcher() : configuration.resourceFetcher)
{
    parent_ = parent;
    if (!loader_.fetcher()) {
        // The engine's network. (The frames use the fetcher of the top page, so its list and its exceptions.)
        std::function<std::shared_ptr<const Blocklist>()> trackers;
        if (config_.blockTrackers)
            trackers = [this, alive = alive_] { return *alive && trackerBlockingOn() ? trackers_ : nullptr; };
        auto fetcher = std::make_shared<NetworkFetcher>(platform_.runLoop(), store_->cookieJar(), &store_->hstsList(),
                                                        config_.dnsOverHttps.url, config_.dnsOverHttps.address, std::move(trackers));
#if WEBKIT_WITH_HTTP_AUTH
        fetcher->setAuthenticate(config_.authenticate);
#endif
        loader_.setFetcher(std::move(fetcher));
    }
#if WEBKIT_WITH_SERVICE_WORKERS
    loader_.setIntercept([this](const std::shared_ptr<ResourceRequest>& rq, std::function<void(ResourceResponse*)> answer) {
        return serviceWorkers()->intercept(*this, rq, std::move(answer));
    });
#endif
    if (config_.blockTrackers) {
        // The frames use the list of the top page; the bundled list lives as long as the program.
        trackers_ = parent ? parent->trackers_
                    : config_.trackerHosts.empty() ? std::shared_ptr<const Blocklist>(&Blocklist::trackers(), [](const Blocklist*) {})
                                                   : std::make_shared<const Blocklist>(config_.trackerHosts);
        loader_.setTrackerBlocked([this](const std::string& host) { trackerBlocked(host); });
    }
    frameId_ = registerFrame(this);
    viewFocused_ = !parent;  // (a frame has the focus when its <iframe> has it)
    if (!config_.userContentController)
        config_.userContentController = std::make_shared<UserContentController>();
    // A view starts with an empty document, so that scripts can run before the first load. A frame has none until
    // it loads one (startFrame): a document costs a script context.
    if (parent) {
        owner_ = owner;
        return;
    }
    commit(Url::parse("about:blank"), std::string(), "text/html", true, -1, NavigationType::Other, URLRequest("about:blank"));
    history.entries_.clear();
    history.current_ = -1;
    loading = false;
    progress = 0;
}

Page::~Page()
{
    frameRegistry().erase(frameId_);
    *alive_ = false;
    if (provisional_)
        loader_.cancel(provisional_);
    tearDown();
#if WEBKIT_WITH_SERVICE_WORKERS
    serviceWorkers_.reset();
#endif
}

std::string Page::userAgent()
{
    if (!view_.customUserAgent.empty())
        return view_.customUserAgent;
#if defined(__APPLE__)
    const char* system = "Macintosh; Intel Mac OS X 10_15_7";
#elif defined(_WIN32)
    const char* system = "Windows NT 10.0; Win64; x64";
#else
    const char* system = "X11; Linux x86_64";
#endif
    std::string ua = std::string("Mozilla/5.0 (") + system + ") AppleWebKit/605.1.15 (KHTML, like Gecko)";
    if (!config_.applicationNameForUserAgent.empty())
        ua += " " + config_.applicationNameForUserAgent;
    return ua;
}

CookieJar& Page::cookies() { return store_->cookieJar(); }

void Page::changed()
{
    if (!parent_ && view_.onChange)
        view_.onChange(view_);
}

// --------------------------------------------------------------------------------------------- navigation ---

Navigation Page::load(const URLRequest& request, NavigationType type, int historyIndex)
{
    startNavigation(request, type, type == NavigationType::Reload, historyIndex, false);
    return navigation;
}

Navigation Page::loadHtml(const std::string& html, const Url& baseUrl)
{
    if (provisional_) {
        loader_.cancel(provisional_);
        provisional_ = 0;
    }
    static std::uint64_t ids = 1u << 30;
    navigation = Navigation{++ids, baseUrl.href()};
    loading = true;
    progress = 0.1;
    if (navigationDelegate())
        navigationDelegate()->didStartProvisionalNavigation(view_, navigation);
    commit(baseUrl, html, "text/html", false, -1, NavigationType::Other, URLRequest(baseUrl.href()));
    return navigation;
}

Navigation Page::goTo(int offset)
{
    const int index = history.current_ + offset;
    if (offset == 0 || index < 0 || index >= int(history.entries_.size()))
        return navigation;
    if (history.current_ >= 0) {
        history.entries_[std::size_t(history.current_)].scrollX = pageScrollX;
        history.entries_[std::size_t(history.current_)].scrollY = pageScrollY;
    }
    const BackForwardList::Entry& e = history.entries_[std::size_t(index)];
    URLRequest request(e.item.url);
    request.httpMethod = e.method;
    request.httpBody = e.body;
    startNavigation(request, NavigationType::BackForward, false, index, false);
    return navigation;
}

void Page::stop()
{
    if (provisional_) {
        loader_.cancel(provisional_);
        provisional_ = 0;
        fail(Error{ErrorCanceled, "NSURLErrorDomain", "cancelled", navigation.url}, true);
    }
    for (std::uint64_t id : loads_)
        loader_.cancel(id);
    loads_.clear();
    if (loading) {
        loading = false;
        changed();
    }
}

void Page::startNavigation(URLRequest request, NavigationType type, bool replace, int historyIndex, bool fromScript,
                           std::optional<ReferrerPolicy> referrerPolicy, bool fromPage)
{
    if (fromScript) {
        // A script's navigation starts after the script: it must not tear down the document it runs in.
        auto alive = alive_;
        const std::uint64_t gen = generation_;
        platform_.runLoop().post([this, alive, gen, request = std::move(request), type, replace, historyIndex, referrerPolicy]() mutable {
            if (*alive && gen == generation_)
                startNavigation(std::move(request), type, replace, historyIndex, false, referrerPolicy, true);
        });
        return;
    }
    navigationReferrerPolicy_ = referrerPolicy;
    navigationFirstParty_ = fromPage || parent_ ? firstParty() : std::string();
    Url url = doc_ ? Url::parse(request.url, &doc_->url) : Url::parse(request.url);
    static std::uint64_t ids = 0;
    if (!url.valid) {
        navigation = Navigation{++ids, request.url};
        fail(Error{ErrorBadURL, "NSURLErrorDomain", "The URL is not valid.", request.url}, true);
        return;
    }
    if (url.scheme == "javascript") {
        if (bindings_ && scripts_.javaScript && inlineAllowed("script-src", nullptr, std::string_view(), "a javascript: URL")) {
            bindings_->runScript(percentDecode(request.url.substr(request.url.find(':') + 1)), "javascript:");
            invalidate();
        }
        return;
    }
    // A navigation of the main frame loses the parameters that track a click. A form keeps what its fields say.
    const bool form = type == NavigationType::FormSubmitted || type == NavigationType::FormResubmitted;
    if (!parent_ && !form)
        removeTrackingParameters(url);
    request.url = url.href();
    navigation = Navigation{++ids, request.url};
    NavigationAction action;
    action.request = request;
    action.navigationType = type;
    auto alive = alive_;
    const std::uint64_t id = navigation.id;
    auto proceed = [this, alive, id, url, request, type, replace, historyIndex](NavigationActionPolicy policy) {
        if (!*alive || id != navigation.id || policy == NavigationActionPolicy::Cancel)
            return;
        if (sameDocumentNavigation(url, type, replace, historyIndex))
            return;
        beginLoad(url, request, type, replace, historyIndex);
    };
    if (navigationDelegate())
        navigationDelegate()->decidePolicyForNavigationAction(view_, action, proceed);
    else
        proceed(NavigationActionPolicy::Allow);
}

bool Page::sameDocumentNavigation(const Url& url, NavigationType type, bool replace, int historyIndex)
{
    if (!doc_ || type == NavigationType::Reload || type == NavigationType::FormSubmitted)
        return false;
    const Url old = doc_->url;
    if (historyIndex >= 0) {
        BackForwardList::Entry& e = history.entries_[std::size_t(historyIndex)];
        if (e.document != generation_)
            return false;
        history.current_ = historyIndex;
        doc_->url = url;
        Ref<Event> ev(new Event(doc_->atoms().intern("popstate"), EventInterface::PopStateEvent));
        ev->isTrusted = true;
        bindings_->setPayloadJson(*ev, e.state);
        bindings_->dispatch(bindings_->window(), *ev);
        bindings_->runMicrotasks();
        if (old.fragment != url.fragment) {
            Ref<Event> hc(new Event(doc_->atoms().intern("hashchange"), EventInterface::HashChangeEvent));
            hc->isTrusted = true;
            hc->oldURL = DomString(old.href());
            hc->newURL = DomString(url.href());
            bindings_->dispatch(bindings_->window(), *hc);
            bindings_->runMicrotasks();
        }
        scrollTo(e.scrollX, e.scrollY);
        changed();
        return true;
    }
    if (!url.hasFragment || !url.sameDocument(old))
        return false;
    doc_->url = url;
    BackForwardList::Entry e;
    e.item = BackForwardListItem{url.href(), doc_->title(), url.href()};
    e.document = generation_;
    if (replace && history.current_ >= 0) {
        history.entries_[std::size_t(history.current_)] = e;
    } else {
        history.entries_.resize(std::size_t(history.current_ + 1));
        history.entries_.push_back(e);
        history.current_ = int(history.entries_.size()) - 1;
    }
    scrollToFragment(url.fragment);
    if (old.fragment != url.fragment || old.hasFragment != url.hasFragment) {
        Ref<Event> hc(new Event(doc_->atoms().intern("hashchange"), EventInterface::HashChangeEvent));
        hc->isTrusted = true;
        hc->oldURL = DomString(old.href());
        hc->newURL = DomString(url.href());
        bindings_->dispatch(bindings_->window(), *hc);
        bindings_->runMicrotasks();
    }
    if (navigationDelegate())
        navigationDelegate()->didFinishNavigation(view_, navigation);
    changed();
    return true;
}

void Page::downloadLink(const Url& url, const std::string& name, Element* link)
{
    if (!navigationDelegate())
        return;
    ResourceRequest rq;
    rq.url = url;
    rq.firstParty = firstParty();
    rq.referrer = doc_->url.isHttp() ? doc_->url.withoutFragment() : std::string();
    rq.referrerPolicy = referrerPolicyOf(link);
    rq.credentials = true;
    rq.stream = FetchRequest::Stream::Always;
    auto alive = alive_;
    loader_.load(std::move(rq), [this, alive, name](ResourceResponse&& r) {
        if (!*alive || r.downloaded)  // (downloaded: the fetcher keeps the download)
            return;
        if (r.status == 0 || !navigationDelegate()) {
            if (r.stream)
                r.stream->cancel();
            consoleMessage(ConsoleLevel::Error, "The download failed: " + r.url.href() + (r.error.empty() ? "" : ": " + r.error));
            return;
        }
        navigationDelegate()->didStartDownload(view_, makeDownload(std::move(r), name, platform_.runLoop()));
    });
}

void Page::beginLoad(const Url& url, const URLRequest& request, NavigationType type, bool replace, int historyIndex)
{
    if (provisional_) {
        loader_.cancel(provisional_);
        provisional_ = 0;
    }
    loading = true;
    progress = 0.1;
    if (navigationDelegate())
        navigationDelegate()->didStartProvisionalNavigation(view_, navigation);
    changed();
    if (url.scheme == "about") {
        commit(url, std::string(), "text/html", replace, historyIndex, type, request);
        return;
    }
    if (Url asked = url; parent_ && parent_->doc_ && !parent_->checkRequest(asked, "iframe").empty()) {
        // Mixed content, or the Content-Security-Policy of the parent (frame-src): the frame stays empty.
        commit(Url::parse("about:blank"), std::string(), "text/html", replace, historyIndex, type, request);
        return;
    }
    loader_.setUserAgent(userAgent());
    ResourceRequest rq;
    rq.url = url;
    rq.method = asciiUpper(request.httpMethod.empty() ? std::string("GET") : request.httpMethod);
    for (const auto& h : request.headers)
        rq.headers.emplace_back(h.first, h.second);
    rq.body = request.httpBody;
    if (doc_ && doc_->url.isHttp()) {
        rq.referrer = doc_->url.withoutFragment();
        rq.referrerPolicy = navigationReferrerPolicy_ ? *navigationReferrerPolicy_ : doc_->referrerPolicy;
    } else if ((!doc_ || replaceBlank_) && parent_ && parent_->doc_ && parent_->doc_->url.isHttp()) {
        rq.referrer = parent_->doc_->url.withoutFragment();  // (the first load of a frame)
        rq.referrerPolicy = parent_->referrerPolicyOf(owner_);
    }
    rq.credentials = true;
    rq.firstParty = navigationFirstParty_;
    rq.topLevelNavigation = !parent_;
    rq.navigation = !parent_ && type != NavigationType::FormSubmitted && type != NavigationType::FormResubmitted;
    rq.headers.emplace_back("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    rq.stream = FetchRequest::Stream::UnlessShown;  // (a download: not in memory)
    // Fetch metadata of a navigation. The site is "none" for a load that the host starts; with no list of public
    // suffixes, another host of the same site counts as cross-site.
    const bool hostStarted = !parent_ && (type == NavigationType::Other || type == NavigationType::Reload || type == NavigationType::BackForward);
    rq.headers.emplace_back("Sec-Fetch-Dest", parent_ ? "iframe" : "document");
    rq.headers.emplace_back("Sec-Fetch-Mode", "navigate");
    rq.headers.emplace_back("Sec-Fetch-Site", hostStarted || (!parent_ && rq.referrer.empty()) ? "none"
                                              : !rq.referrer.empty() && Url::parse(rq.referrer).origin() == url.origin() ? "same-origin" : "cross-site");
    auto alive = alive_;
    const std::uint64_t id = navigation.id;
    provisional_ = loader_.load(std::move(rq), [this, alive, id, type, replace, historyIndex, request](ResourceResponse&& r) {
        if (!*alive || id != navigation.id)
            return;
        provisional_ = 0;
        auto response = std::make_shared<ResourceResponse>(std::move(r));
        if (response->downloaded) {
            // (The fetcher keeps the download: the load ends as for a download here.)
            fail(Error{ErrorFrameLoadInterrupted, "WebKitErrorDomain", "Frame load interrupted", navigation.url}, true);
            return;
        }
        if (response->status == 0) {
            const std::string& m = response->error;
            const int code = m.rfind("certificate verify failed", 0) == 0 ? ErrorCertificate
                             : m.find("resolve") != std::string::npos || m.find("host") != std::string::npos ? ErrorCannotFindHost
                             : m.find("timed out") != std::string::npos || m.find("timeout") != std::string::npos ? ErrorTimedOut
                                                                                                                   : ErrorNetwork;
            fail(Error{code, "NSURLErrorDomain", m.empty() ? std::string("The network connection was lost.") : m, navigation.url}, true);
            return;
        }
        if (parent_) {
            // X-Frame-Options and frame-ancestors: a document that does not allow these ancestors leaves the frame empty.
            std::vector<Url> ancestors;
            for (const Page* page = parent_; page; page = page->parent_)
                if (page->doc_)
                    ancestors.push_back(page->doc_->url);
            if (const std::string error = csp::checkFrameAncestors(*response, ancestors); !error.empty()) {
                consoleMessage(ConsoleLevel::Error, "Refused to show " + response->url.href() + " in a frame: " + error);
                commit(Url::parse("about:blank"), std::string(), "text/html", replace, historyIndex, type, request);
                return;
            }
        }
        if (response->redirected && navigationDelegate())
            navigationDelegate()->didReceiveServerRedirectForProvisionalNavigation(view_, navigation);
        URLResponse resp;
        resp.url = response->url.href();
        resp.statusCode = response->status;
        resp.mimeType = response->mimeType;
        for (const auto& h : response->headers)
            resp.headers.emplace_back(h.first, h.second);
        const std::string mime = asciiLower(response->mimeType);
        const bool canShow = !response->stream && canShowResponse(*response);
        auto decide = [this, alive, id, response, resp, canShow, mime, type, replace, historyIndex, request](NavigationResponsePolicy policy) {
            if (!*alive || id != navigation.id)
                return;
            if (policy == NavigationResponsePolicy::Cancel || !canShow) {
                if (navigationDelegate())
                    navigationDelegate()->didStartDownload(view_, makeDownload(std::move(*response), std::string(), platform_.runLoop()));
                else if (response->stream)
                    response->stream->cancel();
                fail(Error{ErrorFrameLoadInterrupted, "WebKitErrorDomain", "Frame load interrupted", navigation.url}, true);
                return;
            }
            std::string html;
            std::string shownMime = mime.empty() ? std::string("text/html") : mime;
            if (shownMime == "text/html" || shownMime == "application/xhtml+xml") {
                html = decodeText(response->body, response->charset, true);
            } else if (shownMime.rfind("image/", 0) == 0) {
                html = "<!DOCTYPE html><html><body style=\"margin:0;background:#0e0e0e;display:flex;align-items:center;"
                       "justify-content:center;min-height:100vh\"><img src=\"" +
                       escapeHtml(response->url.href()) + "\" style=\"max-width:100%\"></body></html>";
                shownMime = "text/html";
            } else {
                html = "<!DOCTYPE html><html><head><meta name=\"color-scheme\" content=\"light dark\"></head><body><pre "
                       "style=\"word-wrap:break-word;white-space:pre-wrap\">" +
                       escapeHtml(decodeText(response->body, response->charset, false)) + "</pre></body></html>";
                shownMime = "text/html";
            }
            commitReferrer_ = response->referrer;
            commitTls_ = {response->tlsVersion, response->tlsIssuer};
            commitCsp_.clear();
            for (const auto& h : response->headers)
                if (equalsIgnoringCase(h.first, "content-security-policy"))
                    commitCsp_.push_back(h.second);
            commitReferrerPolicy_ = parseReferrerPolicy(response->header("referrer-policy"), ReferrerPolicy::Default);
            commit(response->url, html, shownMime, replace, historyIndex, type, request);
        };
        if (navigationDelegate())
            navigationDelegate()->decidePolicyForNavigationResponse(view_, resp, canShow, decide);
        else
            decide(canShow ? NavigationResponsePolicy::Allow : NavigationResponsePolicy::Cancel);
    });
}

void Page::fail(const Error& error, bool provisional)
{
    loading = false;
    progress = 0;
    if (navigationDelegate()) {
        if (provisional)
            navigationDelegate()->didFailProvisionalNavigation(view_, navigation, error);
        else
            navigationDelegate()->didFailNavigation(view_, navigation, error);
    }
    changed();
    frameDone();
}

void Page::tearDown()
{
    dropFrames(true);
    droppedFrames_.clear();
    lazyFrames_.clear();
    for (std::uint64_t id : loads_)
        loader_.cancel(id);
    loads_.clear();
    if (caretTimer_) {
        platform_.runLoop().cancelTimer(caretTimer_);
        caretTimer_ = 0;
    }
    if (barTimer_) {
        platform_.runLoop().cancelTimer(barTimer_);
        barTimer_ = 0;
    }
    barOwner_ = nullptr;
    barViewport_ = thumbPressed_ = false;
    if (doc_ && bindings_ && loadFired_) {
        fireSimpleEvent(bindings_->window(), "pagehide");
        fireSimpleEvent(bindings_->window(), "unload");
    }
    parser_.reset();
    deferred_.clear();
    imageWaiters_.clear();
    focused_.reset();
    hover_.reset();
    pressed_.reset();
    capture_.reset();
    dragOver_.reset();
#if WEBKIT_WITH_SELECTION
    selectionAnchor_ = selectionFocus_ = selectStart_ = selectEnd_ = SelectionPoint();
    selecting_ = false;
#endif
    // The loads the scripts started (a fetch of the unload handlers too): their callbacks hold values of the context.
    loader_.cancelAll(provisional_);
    // The bindings go before the document: their wrappers hold its nodes.
    if (bindings_ && bindings_->inUseByOthers()) {
        // Code of this document can be on the stack (a frame of its origin called it): it ends first.
        retiredBindings_.push_back(std::move(bindings_));
        auto alive = alive_;
        platform_.runLoop().post([this, alive] {
            if (*alive)
                retiredBindings_.clear();
        });
    }
    bindings_.reset();
    if (doc_) {
        doc_->client = nullptr;
        doc_->window = nullptr;
        doc_->page = nullptr;
        doc_->baseUrlAllowed = nullptr;
    }
    players_.clear();
#if WEBKIT_WITH_MEDIA_SOURCE
    mediaSources_.clear();
#endif
    resolver_.reset();
    resolverSheets_.clear();
    animations_.clear();
    styleChanged_.clear();
    styleOverflow_ = false;
    styleChanges_ = 0;
    outsideChanges_ = 0;
    doc_.reset();
    layoutResult = LayoutResult();
    layoutArena_.reset();
    styleArena_.reset();
    displayList_.clear();
    images_.clear();
    revokedImages_.clear();
    revokedImageBytes_ = 0;
    if (imageSweepTimer_) {
        platform_.runLoop().cancelTimer(imageSweepTimer_);
        imageSweepTimer_ = 0;
    }
    loader_.clearBlobs();
    ++generation_;
}

void Page::commit(const Url& url, const std::string& html, const std::string& mimeType, bool replace, int historyIndex,
                  NavigationType type, const URLRequest& request)
{
    tearDown();
    scriptSound_ = false;
    updatePlayingAudio();  // (the players of the last document are gone)
    fullscreen_ = nullptr;
    if (!parent_)
        updateFullscreenShown();
    doc_ = Ref<Document>(new Document());
    doc_->url = url;
    insecureContent_ = false;
    if (!parent_)
        blockedTrackers_.clear();
    // JavaScript, the JIT and WebAssembly: as the application wants them for the site of the top page.
    {
        const Page* top = this;
        while (top->parent_)
            top = top->parent_;
        const std::string topUrl = top == this ? url.href() : top->doc_ ? top->doc_->url.href() : std::string();
        scripts_ = config_.siteScriptSettings
                       ? config_.siteScriptSettings(topUrl)
                       : WebViewConfiguration::ScriptSettings{config_.javaScriptEnabled, config_.jitEnabled, config_.webAssemblyEnabled};
    }
    // The Content-Security-Policy: of the response; a document with a local address (about:, blob:, data:) in a frame
    // has that of its parent.
    csp_ = csp::PolicyList();
    for (const std::string& header : commitCsp_)
        csp_.add(header);
    commitCsp_.clear();
    if (parent_ && !url.isHttp() && url.scheme != "file")
        csp_ = parent_->csp_;
    cspApprovedScripts_.clear();
    baseRefused_ = false;
    applyPolicy();
    doc_->referrer = std::move(commitReferrer_);
    doc_->referrerPolicy = commitReferrerPolicy_;
    commitReferrer_.clear();
    tls_ = std::move(commitTls_);
    commitTls_ = {};
    commitReferrerPolicy_ = ReferrerPolicy::Default;
    doc_->contentType = mimeType;
    doc_->page = this;
    pageScrollX = pageScrollY = 0;
    pending_ = 0;
    parsing_ = parserBlocked_ = finishedParsing_ = deferredDone_ = loadFired_ = false;
    deferredIndex_ = 0;
    loadsStarted_ = loadsDone_ = 0;
    blockingSheets_ = 0;
    firstPainted_ = false;
    committedAt_ = monotonicMilliseconds();
    platform_.runLoop().addTimer(kRenderBlockMs, [this, alive = alive_, gen = generation_] {
        if (*alive && gen == generation_ && !firstPainted_)
            invalidate();  // (the time for the stylesheets is over: the page paints)
    });
    fontsRequested_.clear();
    fontsPending_ = 0;
    deferredWaiting_ = false;
    inlineModules_ = 0;
    ++epoch_;
#if WEBKIT_WITH_SERVICE_WORKERS
    controller_ = url.isHttp() ? serviceWorkers()->match(ServiceWorkers::keyOf(*this, url), url) : parent_ ? parent_->controller_ : nullptr;
    if (controller_ && !controller_->active)
        controller_ = nullptr;
    if (controller_)
        serviceWorkers()->softUpdate(controller_);
#endif
    bindings_ = std::make_unique<Bindings>(*this, config_.userContentController->handlerNames());
    doc_->window = &bindings_->window();
    doc_->client = this;

    // History.
    BackForwardList::Entry e;
    e.item = BackForwardListItem{url.href(), std::string(), request.url.empty() ? url.href() : request.url};
    e.document = generation_;
    e.method = request.httpMethod;
    e.body = request.httpBody;
    if (historyIndex >= 0 && historyIndex < int(history.entries_.size())) {
        history.current_ = historyIndex;
        BackForwardList::Entry& old = history.entries_[std::size_t(historyIndex)];
        restoreScroll_ = true;
        restoreX_ = old.scrollX;
        restoreY_ = old.scrollY;
        old.document = generation_;
        old.item.url = url.href();
    } else if ((replace || replaceBlank_ || type == NavigationType::Reload) && history.current_ >= 0) {
        e.state = type == NavigationType::Reload ? history.entries_[std::size_t(history.current_)].state : std::string();
        history.entries_[std::size_t(history.current_)] = e;
    } else {
        history.entries_.resize(std::size_t(history.current_ + 1));
        history.entries_.push_back(e);
        if (history.entries_.size() > 100)
            history.entries_.erase(history.entries_.begin());
        history.current_ = int(history.entries_.size()) - 1;
    }
    replaceBlank_ = false;

    navigation.url = url.href();
    progress = 0.5;
    if (navigationDelegate())
        navigationDelegate()->didCommitNavigation(view_, navigation);
    changed();

    const std::uint64_t gen = generation_;
    runUserScripts(UserScriptInjectionTime::AtDocumentStart);
    if (gen != generation_)
        return;
    parser_ = std::make_unique<HtmlParser>(*doc_, scripts_.javaScript);
    parser_->onElementClosed = [this](Element& element) { elementClosed(element); };
    parser_->append(html);
    parser_->finish();
    parsing_ = true;
    continueParsing();
}

void Page::navigate(const Url& url, bool replace)
{
    startNavigation(URLRequest(url.href()), NavigationType::Other, replace, -1, true);
}

void Page::reload()
{
    URLRequest request(doc_ ? doc_->url.href() : std::string("about:blank"));
    if (history.current_ >= 0) {
        const BackForwardList::Entry& e = history.entries_[std::size_t(history.current_)];
        request.httpMethod = e.method;
        request.httpBody = e.body;
    }
    startNavigation(request, NavigationType::Reload, true, -1, true);
}

void Page::historyGo(int delta)
{
    auto alive = alive_;
    platform_.runLoop().post([this, alive, delta] {
        if (*alive)
            goTo(delta);
    });
}

void Page::historyPush(const Url& url, const std::string& state, bool replace)
{
    doc_->url = url;
    BackForwardList::Entry e;
    e.item = BackForwardListItem{url.href(), doc_->title(), url.href()};
    e.state = state;
    e.document = generation_;
    if (replace && history.current_ >= 0) {
        e.item.initialUrl = history.entries_[std::size_t(history.current_)].item.initialUrl;
        history.entries_[std::size_t(history.current_)] = e;
    } else {
        if (history.current_ >= 0) {
            history.entries_[std::size_t(history.current_)].scrollX = pageScrollX;
            history.entries_[std::size_t(history.current_)].scrollY = pageScrollY;
        }
        history.entries_.resize(std::size_t(history.current_ + 1));
        history.entries_.push_back(e);
        history.current_ = int(history.entries_.size()) - 1;
    }
    navigation.url = url.href();
    changed();
}

std::string Page::historyState()
{
    if (history.current_ < 0)
        return std::string();
    return history.entries_[std::size_t(history.current_)].state;
}

void Page::scrollToFragment(const std::string& fragment)
{
    if (!doc_)
        return;
    const std::string id = percentDecode(fragment);
    if (id.empty() || equalsIgnoringCase(id, "top")) {
        scrollTo(0, 0);
        return;
    }
    Element* target = doc_->getElementById(id);
    if (!target) {
        for (Node* n = doc_->firstChild(); n && !target; n = n->traverseNext())
            if (Element* e = toElement(n); e && e->hasTag(names::a) && e->attribute(names::name) == id)
                target = e;
    }
    if (target)
        scrollIntoView(*target);
}

// ------------------------------------------------------------------------------------ parsing and scripts ---

void Page::continueParsing()
{
    if (!parser_ || parserBlocked_)
        return;
    const std::uint64_t gen = generation_;
    while (parser_ && !parserBlocked_ && !parser_->done()) {
        Element* script = parser_->run();
        if (gen != generation_)
            return;
        if (!script)
            break;
        Ref<Element> keep(script);
        prepareScript(*script, true);
        if (gen != generation_)
            return;
    }
    if (parser_ && !parserBlocked_ && !finishedParsing_)
        finishParsing();
}

void Page::finishParsing()
{
    finishedParsing_ = true;
    parsing_ = false;
    const std::uint64_t gen = generation_;
    doc_->readyState = ReadyState::Interactive;
    fireSimpleEvent(*doc_, "readystatechange");
    if (gen != generation_)
        return;
    runUserScripts(UserScriptInjectionTime::AtDocumentEnd);
    if (gen != generation_)
        return;
    invalidate();
    runDeferred();
}

void Page::runDeferred()
{
    if (!finishedParsing_ || deferredWaiting_ || deferredDone_)
        return;
    const std::uint64_t gen = generation_;
    while (deferredIndex_ < deferred_.size()) {
        PendingScript& p = *deferred_[deferredIndex_];
        if (!p.ready && !p.failed)
            return;  // (it runs when its load ends)
        ++deferredIndex_;
        if (p.module && !p.failed) {
            deferredWaiting_ = true;
            auto alive = alive_;
            Ref<Element> element = p.element;
            const bool external = element->hasAttribute(names::src);
            bindings_->runModule(p.source, p.url, [this, alive, gen, element, external] {
                if (!*alive || gen != generation_)
                    return;
                if (external)
                    fireSimpleEvent(*element, "load");
                deferredWaiting_ = false;
                runDeferred();
            });
            return;
        }
        runScript(p);
        if (gen != generation_)
            return;
    }
    deferredDone_ = true;
    fireSimpleEvent(*doc_, "DOMContentLoaded", true);
    if (gen != generation_)
        return;
    checkLoadComplete();
}

/// From this size a script is parsed on a thread of its own (a megabyte takes some 50 ms).
constexpr std::size_t kParseApartBytes = std::size_t(256) << 10;

void Page::prepareScript(Element& script, bool parserInserted)
{
    if (!scripts_.javaScript || !script.isConnected())
        return;
    ElementRare& rare = script.rare();
    if (rare.scriptStarted)
        return;
    const std::string_view type = trimSpace(script.attribute(names::type));
    const bool module = equalsIgnoringCase(type, "module");
    if (equalsIgnoringCase(type, "importmap")) {
        // An inline map, before the modules that use it (an external one, src=, is an error in browsers too).
        if (!bindings_ || (!parserInserted && script.textContent().empty()))
            return;
        rare.scriptStarted = true;
        if (script.hasAttribute(names::src))
            consoleMessage(ConsoleLevel::Error, "An import map with src is not supported");
        else
            bindings_->addImportMap(script.textContent(), doc_->baseUrl());
        return;
    }
    if (!module && !isJavaScriptType(type))
        return;
    if (!module && script.hasAttribute(names::nomodule))
        return;
    const bool external = script.hasAttribute(names::src);
    if (!external && !parserInserted && script.textContent().empty())
        return;  // (it starts when it gets text)
    rare.scriptStarted = true;

    auto p = std::make_unique<PendingScript>();
    p->element = &script;
    p->module = module;
    if (external) {
        const std::string_view src = trimSpace(script.attribute(names::src));
        p->url = doc_->completeUrl(src);
        if (src.empty() || !p->url.valid) {
            Ref<Element> keep(&script);
            auto alive = alive_;
            const std::uint64_t gen = generation_;
            platform_.runLoop().post([this, alive, gen, keep] {
                if (*alive && gen == generation_)
                    fireSimpleEvent(*keep, "error");
            });
            return;
        }
    } else {
        p->source = script.textContent();
        p->ready = true;
        p->url = doc_->url;
        if (module) {
            // Each inline module is a module of its own in the module map.
            p->url.fragment = "webkit-inline-module-" + std::to_string(++inlineModules_);
            p->url.hasFragment = true;
        }
    }
    if (!csp_.empty()) {
        // Content-Security-Policy: the element itself, with its nonce. (The request for its file is not checked again.)
        const std::string_view nonce = script.attribute(doc_->atoms().intern("nonce"));
        const std::string refused = external ? csp_.checkUrl("script-src", p->url, doc_->url, nonce, !parserInserted)
                                             : csp_.checkInline("script-src", true, nonce, p->source);
        if (!refused.empty()) {
            consoleMessage(ConsoleLevel::Error, "Refused to run " + (external ? "the script " + p->url.href() : std::string("an inline script")) +
                                                    ": it violates the Content-Security-Policy directive \"" + refused + "\"");
            if (external) {
                Ref<Element> keep(&script);
                auto alive = alive_;
                const std::uint64_t gen = generation_;
                platform_.runLoop().post([this, alive, gen, keep] {
                    if (*alive && gen == generation_)
                        fireSimpleEvent(*keep, "error");
                });
            }
            return;
        }
        if (external)
            cspApprovedScripts_.insert(p->url.href());
    }
    const bool asyncAttr = script.hasAttribute(names::async);

    // Modules: their imports load first; they run after parsing, or when ready with async.
    if (module) {
        if (parserInserted && !asyncAttr) {
            p->ready = true;  // (runModule loads it)
            deferred_.push_back(std::move(p));
            return;
        }
        ++pending_;
        auto alive = alive_;
        const std::uint64_t gen = generation_;
        Ref<Element> element = p->element;
        bindings_->runModule(p->source, p->url, [this, alive, gen, element, external] {
            if (!*alive || gen != generation_)
                return;
            if (external)
                fireSimpleEvent(*element, "load");
            --pending_;
            checkLoadComplete();
        });
        return;
    }

    if (!external) {
        runScript(*p);
        return;
    }

    const bool defer = parserInserted && script.hasAttribute(names::defer) && !asyncAttr;
    const bool async = asyncAttr || !parserInserted;
    std::shared_ptr<PendingScript> shared;
    PendingScript* raw = p.get();
    if (defer) {
        deferred_.push_back(std::move(p));
    } else {
        shared = std::shared_ptr<PendingScript>(std::move(p));
        raw = shared.get();
        if (!async)
            parserBlocked_ = true;
    }
    const std::string charset(script.attribute(names::charset));
    const auto run = [this, raw, shared, defer, async] {
        const std::uint64_t gen = generation_;
        if (defer) {
            runDeferred();
            return;
        }
        runScript(*raw);
        if (gen != generation_ || async)
            return;
        parserBlocked_ = false;
        continueParsing();
    };
    loadResource(raw->url, [this, raw, run, charset](ResourceResponse&& r) {
        if (r.status == 0 || r.status >= 400 || typeRefused(r, true)) {
            raw->failed = true;
        } else {
            raw->source = decodeText(r.body, r.charset.empty() ? charset : r.charset, false);
#if WEBKIT_WITH_MEDIA_SOURCE
            if (raw->source.find("isTypeSupported") != std::string::npos)
                platform_.prepareMediaSource();
#endif
            if (raw->source.size() >= kParseApartBytes) {
                // The page goes on while another thread parses it.
                ++pending_;
                auto text = std::make_shared<std::string>(std::move(raw->source));
                std::thread([this, alive = alive_, gen = generation_, &loop = platform_.runLoop(), raw, run = run, text,
                             name = raw->url.href()]() mutable {
                    auto parsed = std::make_shared<script::ParsedScript>(script::parseScript(*text, name));
                    // (`run` holds the element, whose count is of the main thread: it moves on, with no copy left here.)
                    loop.post([this, alive, gen, raw, run = std::move(run), text, parsed] {
                        if (!*alive || gen != generation_)
                            return;
                        raw->source = std::move(*text);
                        raw->parsed = std::move(*parsed);
                        raw->ready = true;
                        run();
                        if (!*alive || gen != generation_)
                            return;
                        --pending_;
                        checkLoadComplete();
                    });
                }).detach();
                return;
            }
            raw->ready = true;
        }
        run();
    }, true, "script", &script);
}

void Page::runScript(PendingScript& p)
{
    Element& script = *p.element;
    const bool external = script.hasAttribute(names::src);
    if (p.failed) {
        fireSimpleEvent(script, "error");
        return;
    }
    const std::uint64_t gen = generation_;
    bindings_->runScript(p.source, p.url.href(), &script, std::move(p.parsed));
    if (gen != generation_)
        return;
    if (external)
        fireSimpleEvent(script, "load");
    invalidate();
}

void Page::fireSimpleEvent(EventTarget& target, const char* type, bool bubbles, bool cancelable)
{
    if (!bindings_ || !doc_)
        return;
    Ref<Event> ev(new Event(doc_->atoms().intern(type)));
    ev->bubbles = bubbles;
    ev->cancelable = cancelable;
    ev->isTrusted = true;
    ev->timeStamp = monotonicMilliseconds();
    bindings_->dispatch(target, *ev);
    if (bindings_)
        bindings_->runMicrotasks();
}

void Page::checkLoadComplete()
{
    if (!doc_ || !deferredDone_ || pending_ > 0 || loadFired_)
        return;
    loadFired_ = true;
    const std::uint64_t gen = generation_;
    doc_->readyState = ReadyState::Complete;
    fireSimpleEvent(*doc_, "readystatechange");
    if (gen != generation_)
        return;
    fireSimpleEvent(bindings_->window(), "load");
    if (gen != generation_)
        return;
    fireSimpleEvent(bindings_->window(), "pageshow");
    if (gen != generation_)
        return;
    if (restoreScroll_) {
        restoreScroll_ = false;
        scrollTo(restoreX_, restoreY_);
    } else if (doc_->url.hasFragment) {
        scrollToFragment(doc_->url.fragment);
    }
    loading = false;
    progress = 1;
    if (navigationDelegate())
        navigationDelegate()->didFinishNavigation(view_, navigation);
    changed();
    invalidate();
    frameDone();
}

void Page::elementClosed(Element& element)
{
    if (element.hasTag(names::title))
        titleChanged();
    else if (element.hasTag(names::meta))
        metaChanged(element);
    else if (element.hasTag(names::style))
        invalidate();
}

bool Page::typeRefused(const ResourceResponse& response, bool script)
{
    if (response.status == 0 || !refusedByNosniff(response, script))
        return false;
    consoleMessage(ConsoleLevel::Error, std::string("Refused to ") + (script ? "run the script " : "apply the style sheet ") + response.url.href() +
                                            ": its type is \"" + response.mimeType + "\" (X-Content-Type-Options: nosniff)");
    return true;
}

void Page::metaChanged(Element& meta)
{
    // <meta http-equiv="Content-Security-Policy" content="...">: one more policy for the document from here on.
    if (meta.isConnected() && equalsIgnoringCase(meta.attribute(names::http_equiv), "content-security-policy") &&
        !meta.attribute(names::content).empty()) {
        csp_.add(meta.attribute(names::content));
        applyPolicy();
    }
    // <meta name="referrer" content="...">: the referrer policy of the document from here on.
    if (meta.isConnected() && equalsIgnoringCase(meta.attribute(names::name), "referrer"))
        doc_->referrerPolicy = parseReferrerPolicy(meta.attribute(names::content), doc_->referrerPolicy);
}

void Page::runUserScripts(UserScriptInjectionTime time)
{
    if (!bindings_)
        return;
    int n = 0;
    for (const UserScript& s : config_.userContentController->userScripts()) {
        ++n;
        if (s.injectionTime == time && (!s.forMainFrameOnly || !parent_))
            bindings_->runScript(s.source, "user-script:" + std::to_string(n));
    }
}

void Page::evaluate(const std::string& source, std::function<void(const std::string&, const Error*)> completion)
{
    std::string json, error;
    const bool ok = bindings_ && bindings_->evaluate(source, json, error);
    if (bindings_)
        bindings_->runMicrotasks();
    invalidate();
    if (!completion)
        return;
    if (ok) {
        completion(json, nullptr);
    } else {
        Error e{ErrorJavaScript, "WKErrorDomain", error.empty() ? std::string("A JavaScript exception occurred") : error, navigation.url};
        completion(std::string(), &e);
    }
}

// ------------------------------------------------------------------------------------------- subresources ---

ReferrerPolicy Page::referrerPolicyOf(const Element* element) const
{
    const ReferrerPolicy ofDocument = doc_->referrerPolicy;
    if (!element)
        return ofDocument;
    if (hasToken(element->attribute(names::rel), "noreferrer"))
        return ReferrerPolicy::NoReferrer;
    return parseReferrerPolicy(element->attribute(doc_->atoms().intern("referrerpolicy")), ofDocument);
}

std::uint64_t Page::loadResource(const Url& url, std::function<void(ResourceResponse&&)> done, bool counts, const char* destination,
                                 const Element* from, HeaderList headers)
{
    if (counts) {
        ++pending_;
        ++loadsStarted_;
    }
    ResourceRequest rq;
    rq.url = url;
    rq.blocked = checkRequest(rq.url, destination, from);
    rq.firstParty = firstParty();
    if (doc_->url.isHttp()) {
        rq.referrer = doc_->url.withoutFragment();
        rq.referrerPolicy = referrerPolicyOf(from);
    }
    rq.credentials = true;
    rq.headers = std::move(headers);
    if (url.isHttp()) {
        // Fetch metadata. (With no list of public suffixes, another host of the same site counts as cross-site.)
        rq.headers.emplace_back("Sec-Fetch-Dest", destination);
        rq.headers.emplace_back("Sec-Fetch-Mode", std::string_view(destination) == "font" ? "cors" : "no-cors");
        rq.headers.emplace_back("Sec-Fetch-Site", doc_->url.origin() == url.origin() ? "same-origin" : "cross-site");
    }
    auto alive = alive_;
    const std::uint64_t gen = generation_;
    const std::uint64_t id = loader_.load(std::move(rq), [this, alive, gen, counts, done = std::move(done)](ResourceResponse&& r) {
        if (!*alive || gen != generation_)
            return;
        done(std::move(r));
        if (!*alive || gen != generation_ || !counts)
            return;
        --pending_;
        ++loadsDone_;
        if (!loadFired_ && loadsStarted_) {
            progress = 0.5 + 0.5 * double(loadsDone_) / double(loadsStarted_);
            changed();
        }
        checkLoadComplete();
    });
    loads_.push_back(id);
    return id;
}

void Page::loadStyleSheet(Element& link)
{
    const std::string_view rel = link.attribute(names::rel);
    const bool preload = hasToken(rel, "preload") && !hasToken(rel, "stylesheet") && !trimSpace(link.attribute(names::as)).empty();
    if (!preload && (!hasToken(rel, "stylesheet") || hasToken(rel, "alternate")))
        return;
    const std::string_view href = trimSpace(link.attribute(names::href));
    if (href.empty())
        return;
    const Url url = doc_->completeUrl(href);
    if (!url.valid)
        return;
    if (preload) {
        // (Pages wait for it to make the link a stylesheet: <link rel=preload as=style onload="this.rel='stylesheet'">.)
        Ref<Element> keep(&link);
        const std::string as = asciiLower(trimSpace(link.attribute(names::as)));
        const char* destination = as == "style" ? "style" : as == "script" ? "script" : as == "font" ? "font" : as == "image" ? "image" : "empty";
        loadResource(url, [this, keep](ResourceResponse&& r) { fireSimpleEvent(*keep, r.status == 0 || r.status >= 400 ? "error" : "load"); },
                     true, destination, &link);
        return;
    }
    ElementRare& rare = link.rare();
    if (rare.sheet && rare.sheet->baseUrl.href() == url.href())
        return;
    rare.sheet = std::make_shared<css::StyleSheet>();  // (empty while it loads)
    rare.sheet->baseUrl = url;
    Ref<Element> keep(&link);
    // A sheet for this screen that starts before the first paint blocks the paint until it loads (or fails).
    bool blocks = !firstPainted_;
    if (blocks && link.hasAttribute(names::media))
        blocks = css::evaluate(css::parseMediaQueryList(link.attribute(names::media)), media_);
    if (blocks)
        ++blockingSheets_;
    const auto unblock = [this, blocks, gen = generation_] {
        if (blocks && gen == generation_ && blockingSheets_ > 0 && --blockingSheets_ == 0)
            invalidate();
    };
    loadResource(url, [this, keep, url, unblock](ResourceResponse&& r) {
        unblock();
        const ElementRare* now = keep->rareIfExists();
        if (!now || !now->sheet || now->sheet->baseUrl.href() != url.href())
            return;  // (the link changed meanwhile)
        if (r.status == 0 || r.status >= 400 || typeRefused(r, false)) {
            fireSimpleEvent(*keep, "error");
            return;
        }
        auto sheet = css::parseStyleSheet(decodeText(r.body, r.charset, false), r.url, doc_->atoms());
        sheet->baseUrl = url;
        if (keep->hasAttribute(names::media))
            sheet->media = css::parseMediaQueryList(keep->attribute(names::media));
        keep->rare().sheet = sheet;
        loadImports(sheet, [this] {
            ++epoch_;
            invalidate();
        });
        loadFonts(sheet);
        ++epoch_;
        invalidate();
        fireSimpleEvent(*keep, "load");
    }, true, "style", &link);
}

void Page::loadImports(const std::shared_ptr<css::StyleSheet>& sheet, std::function<void()> done)
{
    for (std::size_t i = 0; i < sheet->imports.size(); ++i) {
        if (sheet->imports[i].sheet || !sheet->imports[i].url.valid)
            continue;
        loadResource(sheet->imports[i].url, [this, sheet, i, done](ResourceResponse&& r) {
            if (r.status == 0 || r.status >= 400 || typeRefused(r, false))
                return;
            auto child = css::parseStyleSheet(decodeText(r.body, r.charset, false), r.url, doc_->atoms());
            sheet->imports[i].sheet = child;
            loadImports(child, done);
            loadFonts(child);
            done();
        }, true, "style");
    }
}

void Page::loadFonts(const std::shared_ptr<css::StyleSheet>& sheet)
{
    for (const css::FontFaceRule& face : sheet->fontFaces) {
        const std::string key = face.family + "|" + std::to_string(face.weight) + (face.italic ? "i|" : "|") +
                                (face.sources.empty() ? std::string() : face.sources[0].href());
        // (The unicode-range as FontFace.unicodeRange gives it: "U+0-ff, U+131".)
        std::string range;
        for (const auto& [first, last] : face.ranges) {
            char text[32];
            if (first == last)
                std::snprintf(text, sizeof text, "U+%x", unsigned(first));
            else
                std::snprintf(text, sizeof text, "U+%x-%x", unsigned(first), unsigned(last));
            range += (range.empty() ? "" : ", ") + std::string(text);
        }
        // (The weight as FontFace.weight gives it: "normal" without a font-weight, "100 900" for a range.)
        const std::string weight = face.weightMax < 0 ? "normal"
                                   : std::to_string(face.weight) + (face.weightMax > face.weight ? " " + std::to_string(face.weightMax) : "");
        if (!fontsRequested_.emplace(key, weight + "\n" + (range.empty() ? "U+0-10FFFF" : range)).second)
            continue;
        // The sources in order, until the system takes one. (document.fonts.ready waits for each face.)
        ++fontsPending_;
        const std::uint64_t gen = generation_;
        const auto settled = [this, gen] {
            if (gen == generation_ && --fontsPending_ == 0 && bindings_)
                bindings_->fontsSettled();
        };
        auto tryNext = std::make_shared<std::function<void(std::size_t)>>();
        auto weak = std::weak_ptr<std::function<void(std::size_t)>>(tryNext);
        *tryNext = [this, face, weak, settled](std::size_t i) {
            if (i >= face.sources.size())
                return settled();
            auto self = weak.lock();
            loadResource(face.sources[i], [this, face, i, self, settled](ResourceResponse&& r) {
                if (r.ok() && platform_.fonts().registerFont(face.family, face.weight, face.italic, r.body, face.ranges, face.weightMax, face.sizeAdjust)) {
                    for (Page* top = this; top; top = top->parent_)
                        top->damage_ = Damage();  // (the fonts that are in the last list can draw other glyphs now)
                    ++epoch_;
                    invalidate();
                    return settled();
                }
                if (self)
                    (*self)(i + 1);
                else
                    settled();
            }, true, "font");
        };
        (*tryNext)(0);
    }
}

std::shared_ptr<ImageResource> Page::image(const std::string& url, bool counts, const Element* from)
{
    // (An image with a crossorigin attribute asks its server for the right to read it.)
    const Atom crossorigin = doc_->atoms().intern("crossorigin");
    const bool shared = from && from->hasAttribute(crossorigin) && Url::parse(url).isHttp() && Url::parse(url).origin() != doc_->url.origin();
    const std::string key = shared ? "cors " + url : url;
    auto it = images_.find(key);
    if (it != images_.end())
        return it->second;
    auto resource = std::make_shared<ImageResource>();
    resource->url = url;
    resource->loading = true;
    images_.emplace(key, resource);
    std::weak_ptr<ImageResource> weak = resource;
    HeaderList headers;
    const bool credentials = shared && equalsIgnoringCase(from->attribute(crossorigin), "use-credentials");
    if (shared)
        headers.emplace_back("Origin", doc_->url.origin());
    loadResource(Url::parse(url), [this, weak, shared, credentials](ResourceResponse&& r) {
        auto res = weak.lock();
        if (!res)
            return;
        res->loading = false;
        const Url& last = r.url.valid ? r.url : Url::parse(res->url);  // (after the redirects)
        const std::string origin = doc_->url.origin();
#if WEBKIT_WITH_SERVICE_WORKERS
        const bool other = r.fromWorker == ResourceResponse::FromWorker::Opaque ||
                           (r.fromWorker == ResourceResponse::FromWorker::No && last.scheme != "data" && last.scheme != "blob" && last.scheme != "about" &&
                            (last.origin() != origin || origin == "null"));
        const bool allowed = !other || (r.fromWorker == ResourceResponse::FromWorker::No && shared && cors::checkResponse(r, origin, credentials).empty());
#else
        const bool other = last.scheme != "data" && last.scheme != "blob" && last.scheme != "about" && (last.origin() != origin || origin == "null");
        const bool allowed = !other || (shared && cors::checkResponse(r, origin, credentials).empty());
#endif
        res->foreign = !allowed;
        if (r.ok() && (allowed || !shared)) {
            res->image = svg::decodeImage(r.body, Url::parse(res->url));
            if (!res->image)
                res->image = platform_.decodeImage(r.body);
        }
        res->failed = !res->image;
        imageArrived(res);
    }, counts, "image", from, std::move(headers));
    return resource;
}

void Page::holdElement(Element& element, bool on)
{
    // (An element in the document has its object as long as the document.)
    if (!bindings_)
        return;
    if (on)
        bindings_->hold(element);
    else
        bindings_->release(element);
}

void Page::blobRevoked(const std::string& url)
{
    if (!images_.contains(url))
        return;
    revokedImages_.insert(url);
    scheduleImageSweep();
}

void Page::scheduleImageSweep()
{
    // (Later: a script often revokes the URL first and removes the element after that.)
    constexpr double kSweepMs = 1000;
    if (imageSweepTimer_)
        return;
    imageSweepTimer_ = platform_.runLoop().addTimer(kSweepMs, [this, alive = alive_] {
        if (!*alive)
            return;
        imageSweepTimer_ = 0;
        sweepImages();
    });
}

void Page::sweepImages()
{
    // The script context counts its own heap only: the pixels of the images that it holds are counted here.
    constexpr std::size_t kCollectBytes = 16u << 20;
    updateLayout();  // (no box may keep a pointer to an image that goes)
    std::size_t held = releaseRevokedImages();
    if (bindings_ && held >= revokedImageBytes_ + kCollectBytes) {
        bindings_->collectGarbage();
        held = releaseRevokedImages();
    }
    revokedImageBytes_ = held;
}

std::size_t Page::releaseRevokedImages()
{
    std::size_t held = 0;
    std::erase_if(revokedImages_, [&](const std::string& url) {
        const auto it = images_.find(url);
        if (it == images_.end())
            return true;
        const ImageResource& r = *it->second;
        // (In use: an element holds the resource, or the picture of the page shows the image, as a CSS background.)
        const bool shown = r.image && std::find(displayList_.images.begin(), displayList_.images.end(), r.image) != displayList_.images.end();
        if (it->second.use_count() > 1 || shown) {
            if (r.image)
                held += std::size_t(r.image->width) * std::size_t(r.image->height) * 4;
            return false;
        }
        images_.erase(it);
        return true;
    });
    return held;
}

void Page::loadImage(Element& img)
{
    // (Also a video's poster, which has no events.)
    const bool poster = img.hasTag(names::video);
    std::string src(trimSpace(img.attribute(poster ? names::poster : names::src)));
    float density = 1;
    if (!poster) {
        // The srcset of the first <source> of a <picture> parent whose media matches; else the image's own.
        const Element* from = img.hasAttribute(names::srcset) ? &img : nullptr;
        const Element* picture = toElement(img.parent());
        if (picture && picture->isHtml() && picture->hasTag(names::picture)) {
            for (Node* n = picture->firstChild(); n && n != &img; n = n->nextSibling()) {
                const Element* s = toElement(n);
                if (!s || !s->isHtml() || !s->hasTag(names::source) || !s->hasAttribute(names::srcset))
                    continue;
                if (s->hasAttribute(names::media) && !css::evaluate(css::parseMediaQueryList(s->attribute(names::media)), media()))
                    continue;
                from = s;
                break;
            }
        }
        if (from) {
            float d = 1;
            const std::string picked = pickSrcset(from->attribute(names::srcset), deviceScale * zoom,
                                                  sourceSize(from->attribute(names::sizes), media()), d);
            if (!picked.empty()) {
                src = picked;
                density = d;
            }
        }
    }
    ElementRare& rare = img.rare();
    rare.imageDensity = density;
    if (src.empty()) {
        if (rare.image) {
            rare.image.reset();
            ++layoutEpoch_;
            invalidate();
        }
        return;
    }
    const Url url = doc_->completeUrl(src);
    if (rare.image && rare.image->url == url.href())
        return;
    Ref<Element> keep(&img);
    if (!url.valid) {
        rare.image.reset();
        if (poster)
            return;
        auto alive = alive_;
        const std::uint64_t gen = generation_;
        holdElement(img, true);
        platform_.runLoop().post([this, alive, gen, keep] {
            if (!*alive || gen != generation_)
                return;
            fireSimpleEvent(*keep, "error");
            if (gen == generation_)
                holdElement(*keep, false);
        });
        return;
    }
    auto resource = image(url.href(), true, &img);
    rare.image = resource;
    if (poster) {
        ++layoutEpoch_;
        invalidate();
        return;
    }
    if (resource->loading) {
        imageWaiters_.push_back(ImageWaiter{keep, resource});
        holdElement(img, true);
    } else {
        auto alive = alive_;
        const std::uint64_t gen = generation_;
        const bool failed = resource->failed;
        holdElement(img, true);
        platform_.runLoop().post([this, alive, gen, keep, failed] {
            if (!*alive || gen != generation_)
                return;
            fireSimpleEvent(*keep, failed ? "error" : "load");
            if (gen == generation_)
                holdElement(*keep, false);
        });
    }
    ++layoutEpoch_;
    invalidate();
}

void Page::imageArrived(const std::shared_ptr<ImageResource>& resource)
{
    std::vector<Ref<Element>> done;
    for (auto it = imageWaiters_.begin(); it != imageWaiters_.end();) {
        if (it->resource == resource) {
            done.push_back(it->element);
            it = imageWaiters_.erase(it);
        } else {
            ++it;
        }
    }
    // An image changes the size of its <img>, not any style.
    ++layoutEpoch_;
    invalidate();
    const std::uint64_t gen = generation_;
    for (const Ref<Element>& e : done) {
        // (A source that changed meanwhile has no event.)
        if (const ElementRare* r = e->rareIfExists(); r && r->image == resource)
            fireSimpleEvent(*e, resource->failed ? "error" : "load");
        if (gen != generation_)
            return;
        holdElement(*e, false);
    }
}

void Page::collectSheets(std::vector<std::shared_ptr<css::StyleSheet>>& out)
{
    for (Node* n = doc_->firstChild(); n; n = n->traverseNext()) {
        Element* e = toElement(n);
        if (!e)
            continue;
        if (e->hasTag(names::style)) {
            std::string text = e->textContent();
            ElementRare& r = e->rare();
            if (!csp_.empty() && !text.empty()) {
                // Content-Security-Policy: a <style> that the policy refuses is empty. (One message, when it is new.)
                const std::string refused = csp_.checkInline("style-src", true, e->attribute(doc_->atoms().intern("nonce")), text);
                if (!refused.empty()) {
                    if (!r.sheet)
                        consoleMessage(ConsoleLevel::Error, "Refused to apply an inline style: it violates the Content-Security-Policy directive \"" +
                                                                refused + "\"");
                    text.clear();
                }
            }
            if (r.sheetEdited && r.editedFrom == text)
                text = r.editedSheet;
            if (!r.sheet || r.sheet->source != text) {
                r.sheet = css::parseStyleSheet(std::move(text), doc_->baseUrl(), doc_->atoms());
                if (e->hasAttribute(names::media))
                    r.sheet->media = css::parseMediaQueryList(e->attribute(names::media));
                loadImports(r.sheet, [this] {
                    ++epoch_;
                    invalidate();
                });
                loadFonts(r.sheet);
            }
            out.push_back(r.sheet);
        } else if (e->hasTag(names::link)) {
            if (const ElementRare* r = e->rareIfExists(); r && r->sheet && !e->hasAttribute(names::disabled))
                out.push_back(r->sheet);
        }
    }
    for (const auto& adopted : doc_->adoptedSheets)
        if (adopted->sheet)
            out.push_back(adopted->sheet);
}

void Page::watchSubtree(Node& node)
{
    for (Node* n = &node; n; n = n->traverseNextShadowIncluding(&node)) {
        Element* e = toElement(n);
        if (!e || !e->isHtml())
            continue;
        if ((e->hasTag(names::video) || e->hasTag(names::audio)) && e->hasAttribute(names::src) && e->attribute(names::preload) != "none" &&
            !mediaOf(*e, false))
            mediaLoad(*e);
        if (e->hasTag(names::img) || e->hasTag(names::video)) {
            loadImage(*e);
        } else if (e->hasTag(names::source)) {
            // A source for a video or an audio that has none yet.
            if (Element* media = toElement(e->parent()); media && media->isHtml() && (media->hasTag(names::video) || media->hasTag(names::audio)))
                if (const Media* m = mediaOf(*media, false); (!m || (!m->player && !m->error)) && media->attribute(names::preload) != "none")
                    mediaLoad(*media);
        } else if (e->hasTag(names::link)) {
            loadStyleSheet(*e);
        } else if (e->hasTag(names::script)) {
            if (!(e->rareIfExists() && e->rareIfExists()->parserInserted))
                prepareScript(*e, false);
        } else if (e->hasTag(names::title)) {
            titleChanged();
        } else if (e->hasTag(names::iframe)) {
            startFrame(*e);
        }
    }
}

// -------------------------------------------------------------------------------------------- the tree ---

namespace {

/// The parent of `node`; the host for the top of a shadow tree.
Node* parentOrHost(Node& node)
{
    Node* p = node.parent();
    return p && p->isShadowRoot() ? static_cast<DocumentFragment*>(p)->host() : p;
}

}  // namespace

void Page::restyleBelow(Element* root, bool styleOnly, bool more)
{
    styleOnly_ = styleOnly_ && styleOnly;
    if (root && styleChanged_.size() < 256)
        styleChanged_.push_back(Ref<Element>(root));
    else
        styleOverflow_ = true;
    if (!more)
        ++styleChanges_;
}

void Page::restyleHas(const std::optional<Element*>& root, bool styleOnly)
{
    if (root)
        restyleBelow(*root, styleOnly, true);
}

void Page::emptyChanged(Element& parent)
{
    // (div:empty + p: the later siblings of the parent read it too.)
    restyleBelow(resolver_->structureChains() & StyleResolver::ReadsEmpty ? toElement(parentOrHost(parent)) : &parent);
}

void Page::relayoutOnly()
{
    styleOnly_ = false;
    ++styleChanges_;
}

void Page::treeChanged(Node& node, Node& parent)
{
    // A sheet that comes or goes changes the rules. A slot changes which children of the host its tree shows.
    bool slots = false, controls = false;
    for (Node* n = &node; n; n = n->traverseNextShadowIncluding(&node)) {
        if (const Element* e = toElement(n)) {
            if (e->hasTag(names::style) || e->hasTag(names::link))
                return;
            slots = slots || e->hasTag(names::slot);
            controls = controls || e->hasTag(names::input) || e->hasTag(names::option);
        }
    }
    if (const Element* e = toElement(&parent); e && e->hasTag(names::style))
        return;
    Node* top = parent.root();
    Node* root = slots && top->isShadowRoot() ? static_cast<DocumentFragment*>(top)->host()
                 : parent.isShadowRoot()      ? static_cast<DocumentFragment&>(parent).host()
                                              : &parent;
    Element* p = toElement(&parent);
    auto holds = [&node](const Ref<Element>& state) { return state && (state.get() == &node || node.contains(state.get())); };
    // (The text of a textarea or an option is the value that :placeholder-shown, :valid and :checked read.)
    const bool plain = resolver_ && epoch_ == laidOutEpoch_ && p && root == &parent && !top->isShadowRoot() &&
                       !(p->rareIfExists() && p->rareIfExists()->shadowRoot) && !p->hasTag(names::textarea) && !p->hasTag(names::option);
    if (resolver_ && epoch_ == laidOutEpoch_) {
        // (A node that goes can take the focus or the pointer with it. A control can change the state of others.)
        const bool states = !plain || controls || (node.parent() != &parent && (holds(focused_) || holds(hover_) || holds(pressed_)));
        restyleHas(resolver_->hasRootOfTree(node, parent, states));
    }
    if (!plain) {
        // Siblings take part in selectors (+, ~, :nth-child()): the parent and all below it.
        restyleBelow(toElement(root));
        return;
    }
    // What the selectors of the sheets read decides which styles the change can reach.
    const std::uint8_t reads = resolver_->structure();
    const bool inserted = node.parent() == &parent;
    Element* e = toElement(&node);
    // (:empty: no element and no text but empty text.)
    bool others = false;
    for (Node* n = p->firstChild(); n && !others; n = n->nextSibling())
        others = n != &node && (n->isElement() || (n->isText() && !static_cast<Text*>(n)->data().empty()));
    if (!e) {
        // Text (or a comment): no selector reads it but :empty of its parent.
        if ((reads & StyleResolver::ReadsEmpty) && !others)
            emptyChanged(*p);
        else
            relayoutOnly();
        return;
    }
    if ((reads & StyleResolver::ReadsEmpty) && !others) {
        emptyChanged(*p);
        return;
    }
    // The siblings read the change through +, ~ and the counts from the start (those after the node) or from the end
    // (those before it); the element next to the node at an end of the list was the first or the last child. After a
    // removal the place is not known: all of that for each sibling.
    constexpr std::uint8_t all = 0xFF & ~StyleResolver::ReadsEmpty;
    constexpr std::uint8_t fromEnd = StyleResolver::ReadsNthLast | StyleResolver::ReadsLast;
    // (A new result for a sibling can go on to its later siblings: li:first-child + li.)
    const std::uint8_t chains = resolver_->structureChains();
    std::vector<Element*> list;
    // (A parent with many children: no long search for each child that comes.)
    int budget = 64;
    auto look = [&](Element& s, std::uint8_t what) {
        if (--budget >= 0 && resolver_->structureReads(s, what))
            list.push_back(&s);
    };
    if (!inserted) {
        for (Node* n = p->firstChild(); n && budget >= 0; n = n->nextSibling())
            if (Element* s = toElement(n))
                look(*s, all);
    } else {
        Element* before = nullptr;
        Element* after = nullptr;
        for (Node* n = node.previousSibling(); n && !before; n = n->previousSibling())
            before = toElement(n);
        for (Node* n = node.nextSibling(); n && !after; n = n->nextSibling())
            after = toElement(n);
        // Before the node: the counts from the end, and what goes on from an element with a new count.
        std::uint8_t earlier = reads & StyleResolver::ReadsNthLast;
        if (earlier && (chains & fromEnd))
            earlier |= StyleResolver::ReadsNext | StyleResolver::ReadsLater;
        if (before)
            look(*before, earlier | (after ? 0 : StyleResolver::ReadsLast));
        for (Node* n = before && earlier ? before->previousSibling() : nullptr; n && budget >= 0; n = n->previousSibling())
            if (Element* s = toElement(n))
                look(*s, earlier);
        // After the node.
        std::uint8_t later = StyleResolver::ReadsNth | StyleResolver::ReadsLater;
        if (chains & ~(fromEnd | StyleResolver::ReadsEmpty))
            later |= StyleResolver::ReadsNext;
        if (after)
            look(*after, later | StyleResolver::ReadsNext | (before ? 0 : StyleResolver::ReadsFirst));
        for (Node* n = after && (reads & later) ? after->nextSibling() : nullptr; n && budget >= 0; n = n->nextSibling())
            if (Element* s = toElement(n))
                look(*s, later);
    }
    if (budget < 0 || list.size() > 32) {
        restyleBelow(p);
        return;
    }
    if (inserted)
        restyleBelow(e);
    else
        relayoutOnly();
    for (Element* s : list)
        restyleBelow(s, false, true);
}

void Page::nodeInserted(Node& node)
{
    if (!node.isConnected())
        ++outsideChanges_;
    else if (node.parent())
        treeChanged(node, *node.parent());
#if WEBKIT_WITH_SELECTION
    selectionNodeInserted(node);
#endif
    const std::uint64_t gen = generation_;
    if (bindings_)
        bindings_->nodeInserted(node);
    if (gen != generation_)
        return;
    if (node.isConnected())
        watchSubtree(node);
    if (node.isElement() && static_cast<Element&>(node).hasTag(names::meta))
        metaChanged(static_cast<Element&>(node));
    if (node.parent())
        pictureChanged(node, *node.parent());
    invalidate();
}

void Page::pictureChanged(Node& source, Node& picture)
{
    // A <source> came to a <picture> or left it: the images of the picture choose their source again.
    const Element* s = toElement(&source);
    const Element* p = toElement(&picture);
    if (!s || !p || !s->isHtml() || !s->hasTag(names::source) || !p->isHtml() || !p->hasTag(names::picture) ||
        &p->document() != doc_.get())
        return;
    for (Node* n = picture.firstChild(); n; n = n->nextSibling())
        if (Element* e = toElement(n); e && e->isHtml() && e->hasTag(names::img))
            loadImage(*e);
}

void Page::nodeRemoved(Node& node, Node& oldParent)
{
    if (!oldParent.isConnected()) {
        ++outsideChanges_;
    } else {
        if (resolver_)
            resolver_->forgetScopes(node);
        treeChanged(node, oldParent);
    }
    pictureChanged(node, oldParent);
#if WEBKIT_WITH_SELECTION
    selectionNodeRemoved(node, oldParent, node.document().removedNext);
#endif
    if (focused_ && (focused_.get() == &node || node.contains(focused_.get())))
        focused_.reset();
    if (hover_ && (hover_.get() == &node || node.contains(hover_.get())))
        hover_.reset();
    if (pressed_ && (pressed_.get() == &node || node.contains(pressed_.get())))
        pressed_.reset();
    if (capture_ && (capture_.get() == &node || node.contains(capture_.get())))
        capture_.reset();
    if (!frames_.empty())
        dropFrames(false);
    if (bindings_)
        bindings_->nodeRemoved(node, oldParent);
    if (Element* e = toElement(&oldParent); e && e->hasTag(names::title))
        titleChanged();
    invalidate();
}

void Page::attributeChanged(Element& element, Atom name, const std::string* oldValue)
{
    // The style attribute, and the attributes of SVG elements (presentation hints, geometry) other than those that
    // name or link them, change the element's own style at most; unless a selector tests them (restyleChanged).
    if (!element.isConnected()) {
        ++outsideChanges_;
    } else if (name == names::style_attr || (element.ns() == Namespace::Svg && name != names::class_ && name != names::id &&
                                             name.view().find("href") == std::string_view::npos)) {
        const bool styleOnly = name == names::style_attr && element.isHtml();
        // (A selector tests the attribute: as for other attributes.)
        const bool tested = resolver_ && resolver_->testsAttribute(name.view());
        restyleBelow(tested ? toElement(parentOrHost(element)) : &element, styleOnly);
        if (tested)
            restyleHas(resolver_->hasRootOfAttribute(element, name, oldValue), styleOnly);
    } else if (!element.hasTag(names::style) && !element.hasTag(names::link)) {
        // The element and its siblings can match other selectors now; a slot can show other children of its host.
        Node* top = element.root();
        restyleBelow(toElement(element.hasTag(names::slot) && top->isShadowRoot() ? static_cast<DocumentFragment*>(top)->host()
                                                                                 : parentOrHost(element)),
                     name == names::class_);
        if (resolver_)
            restyleHas(resolver_->hasRootOfAttribute(element, name, oldValue), name == names::class_);
    }
    const std::uint64_t gen = generation_;
    if (bindings_)
        bindings_->attributeChanged(element, name, oldValue);
    if (gen != generation_)
        return;
    if (element.isHtml() && ((element.hasTag(names::img) && (name == names::src || name == names::srcset || name == names::sizes)) ||
                             (element.hasTag(names::video) && name == names::poster)) &&
        &element.document() == doc_.get()) {
        // An image loads out of the tree as well (new Image() preloads it).
        loadImage(element);
    } else if (element.isHtml() && (element.hasTag(names::video) || element.hasTag(names::audio)) && name == names::src &&
               &element.document() == doc_.get()) {
        // (Out of the tree as well: new Audio(url).)
        mediaLoad(element);
    } else if (element.isHtml() && element.hasTag(names::source) &&
               (name == names::srcset || name == names::media || name == names::sizes) &&
               &element.document() == doc_.get() && element.parent()) {
        // A source of a picture changed: its images choose again.
        for (Node* n = element.parent()->firstChild(); n; n = n->nextSibling())
            if (Element* e = toElement(n); e && e->isHtml() && e->hasTag(names::img))
                loadImage(*e);
    } else if (element.isConnected() && element.isHtml()) {
        if (element.hasTag(names::link) && (name == names::href || name == names::rel)) {
            element.rare().sheet.reset();
            loadStyleSheet(element);
            ++epoch_;
        } else if (element.hasTag(names::link) && name == names::media) {
            // The sheet applies under other conditions: no new load (its load event would set media again).
            if (ElementRare* r = element.rareIfExists(); r && r->sheet && !r->sheet->source.empty())
                r->sheet->media = element.hasAttribute(names::media) ? css::parseMediaQueryList(element.attribute(names::media))
                                                                     : css::MediaQueryList();
            ++epoch_;
        } else if (element.hasTag(names::script) && name == names::src) {
            if (!(element.rareIfExists() && element.rareIfExists()->parserInserted))
                prepareScript(element, false);
        } else if (element.hasTag(names::iframe) && (name == names::src || name == names::srcdoc)) {
            startFrame(element);
        }
    }
    invalidate();
}

void Page::characterDataChanged(CharacterData& node, const std::string& oldValue)
{
    if (!node.isConnected())
        ++outsideChanges_;
    else if (Element* parent = toElement(parentOrHost(node)); parent && !parent->hasTag(names::style)) {
        // No selector reads the text of a node; :empty reads whether there is some.
        if (resolver_ && epoch_ == laidOutEpoch_ && !node.parent()->isShadowRoot() && !parent->hasTag(names::textarea) &&
            !parent->hasTag(names::option) &&
            (!(resolver_->structure() & StyleResolver::ReadsEmpty) || oldValue.empty() == node.data().empty()))
            relayoutOnly();
        else if (resolver_ && epoch_ == laidOutEpoch_)
            emptyChanged(*parent);
        else
            restyleBelow(parent);
        // (Other text: the value of a control, or :empty.)
        if (resolver_)
            restyleHas(resolver_->hasRootOfTree(node, *node.parent(), parent->hasTag(names::textarea) || parent->hasTag(names::option)));
    }
#if WEBKIT_WITH_SELECTION
    selectionTextChanged(node);
#endif
    const std::uint64_t gen = generation_;
    if (bindings_)
        bindings_->characterDataChanged(node, oldValue);
    if (gen != generation_)
        return;
    if (Element* parent = node.parentElement(); parent && parent->isConnected()) {
        if (parent->hasTag(names::title))
            titleChanged();
        else if (parent->hasTag(names::script) && !(parent->rareIfExists() && parent->rareIfExists()->parserInserted))
            prepareScript(*parent, false);
    }
    invalidate();
}

void Page::stateChanged(Element& element)
{
    if (!element.isConnected() || &element.document() != doc_.get())
        return;  // (no style to change)
    // The element and its siblings can match other selectors now.
    ++doc_->version;
    restyleBelow(toElement(parentOrHost(element)));
    if (resolver_)
        restyleHas(resolver_->hasRootOfState(element));
    if (element.hasTag(names::input) && equalsIgnoringCase(element.attribute(names::type), "file"))
        ++layoutEpoch_;  // (the name of its file is in the boxes)
    invalidate();
}

void Page::pointerStateChanged(Element& element, bool read, bool readInHas)
{
    if (!read || !element.isConnected() || &element.document() != doc_.get()) {
        invalidate();  // (no style changes: the page draws again, for the looks that follow the state)
        return;
    }
    ++doc_->version;
    restyleBelow(toElement(parentOrHost(element)), true);
    if (resolver_ && readInHas)
        restyleHas(resolver_->hasRootOfState(element), true);
    invalidate();
}

void Page::styleSheetsChanged(Node& scope)
{
    if (!scope.isConnected() || &scope.document() != doc_.get())
        return;
    if (scope.isShadowRoot()) {
        // The rules of one shadow tree: its host and all below it.
        if (resolver_)
            resolver_->forgetScopes(scope);
        ++doc_->version;
        restyleBelow(static_cast<DocumentFragment&>(scope).host());
    } else {
        ++epoch_;
    }
    invalidate();
}

// ------------------------------------------------------------------------------------------ script host ---

const css::MediaEnvironment& Page::media()
{
    media_.width = viewportWidth();
    media_.height = viewportHeight();
    media_.devicePixelRatio = deviceScale * zoom;
    media_.reducedMotion = false;
    return media_;
}

bool Page::trackerBlockingOn() const
{
    const Page* top = this;
    while (top->parent_)
        top = top->parent_;
    if (!config_.trackerBlockingExceptions || !top->doc_ || top->doc_->url.host.empty())
        return true;
    return !config_.trackerBlockingExceptions->count(registrableDomain(top->doc_->url.host));
}

void Page::trackerBlocked(const std::string& host)
{
    Page* top = this;
    while (top->parent_)
        top = top->parent_;
    auto it = std::find_if(top->blockedTrackers_.begin(), top->blockedTrackers_.end(), [&](const auto& b) { return b.first == host; });
    if (it == top->blockedTrackers_.end())
        top->blockedTrackers_.emplace_back(host, 1);
    else
        ++it->second;
    top->changed();
}

std::string Page::storageKey(const std::string& origin) const
{
    const Page* top = this;
    while (top->parent_)
        top = top->parent_;
    std::string site = "null";
    if (top->doc_)
        site = top->doc_->url.host.empty() ? top->doc_->url.origin() : registrableDomain(top->doc_->url.host);
    return site + "^" + origin;
}

std::vector<std::pair<std::string, std::string>>& Page::storage(const std::string& origin, bool session)
{
    return session ? sessionStorage_[storageKey(origin)] : store_->localStorage(storageKey(origin));
}

std::vector<std::pair<std::string, std::string>>& Page::databases(const std::string& origin)
{
    return store_->indexedDatabases(storageKey(origin));
}

void Page::storageChanged(const std::string& origin, bool databases, const std::string* name, const std::string* value)
{
    store_->storageChanged(databases ? StorageBackend::Area::IndexedDB : StorageBackend::Area::LocalStorage, storageKey(origin), name, value);
}

std::string Page::scriptCookies(const Url& url) { return store_->scriptCookies(url.href(), firstParty()); }

void Page::setScriptCookie(const Url& url, std::string_view line) { store_->setScriptCookie(url.href(), firstParty(), std::string(line)); }

#if WEBKIT_WITH_SERVICE_WORKERS
ServiceWorkers* Page::serviceWorkers()
{
    Page& top = topPage();
    if (!top.serviceWorkers_)
        top.serviceWorkers_ = std::make_unique<ServiceWorkers>(top);
    return top.serviceWorkers_.get();
}

std::vector<std::pair<std::string, std::string>>& Page::caches(const std::string& origin) { return store_->caches(storageKey(origin)); }

void Page::cacheChanged(const std::string& origin, const std::string& name, const std::string* value)
{
    store_->storageChanged(StorageBackend::Area::Caches, storageKey(origin), &name, value);
}

ServiceWorkerClient Page::serviceWorkerClient() const
{
    return ServiceWorkerClient{ServiceWorkers::clientId(*this), doc_ ? doc_->url.href() : std::string(), !parent_, true, viewFocused_};
}
#endif

std::string Page::firstParty()
{
    const Page* top = this;
    while (top->parent_)
        top = top->parent_;
    return top->doc_ && top->doc_->url.isHttp() ? top->doc_->url.host : std::string();
}

bool Page::inlineAllowed(const char* directive, const Element* element, std::string_view content, const char* what)
{
    if (csp_.empty())
        return true;
    const std::string_view nonce = element ? element->attribute(doc_->atoms().intern("nonce")) : std::string_view();
    const std::string refused = csp_.checkInline(directive, element != nullptr, nonce, content);
    if (refused.empty())
        return true;
    consoleMessage(ConsoleLevel::Error, std::string("Refused to run ") + what + ": it violates the Content-Security-Policy directive \"" + refused + "\"");
    return false;
}

void Page::applyPolicy()
{
    if (!doc_)
        return;
    doc_->styleAttributesBlocked = !csp_.checkInline("style-src", false, std::string_view(), std::string_view()).empty();
    if (csp_.empty()) {
        doc_->baseUrlAllowed = nullptr;
        return;
    }
    doc_->baseUrlAllowed = [this](const Url& base) {
        const std::string refused = csp_.checkUrl("base-uri", base, doc_->url);
        if (!refused.empty() && !baseRefused_) {
            baseRefused_ = true;
            consoleMessage(ConsoleLevel::Error, "Refused to use the base URL " + base.href() + ": it violates the Content-Security-Policy directive \"" +
                                                    refused + "\"");
        }
        return refused.empty();
    };
}

std::string Page::checkRequest(Url& url, const char* destination, const Element* from)
{
    if (!doc_)
        return std::string();
    if (!csp_.empty() && url.scheme != "about") {
        // Content-Security-Policy. (A <script> element had its check in prepareScript.)
        const std::string_view d = destination;
        const char* directive = d == "script" ? "script-src" : d == "style" ? "style-src" : d == "image" ? "img-src" : d == "font" ? "font-src"
                                : d == "video" || d == "audio" ? "media-src" : d == "iframe" ? "frame-src" : d == "worker" ? "worker-src"
                                                                                                                              : "connect-src";
        const bool approved = d == "script" && (from || cspApprovedScripts_.count(url.href()));
        const std::string_view nonce = from ? from->attribute(doc_->atoms().intern("nonce")) : std::string_view();
        if (const std::string refused = approved ? std::string() : csp_.checkUrl(directive, url, doc_->url, nonce, from == nullptr); !refused.empty()) {
            std::string error = "Refused to load " + url.href() + ": it violates the Content-Security-Policy directive \"" + refused + "\"";
            consoleMessage(ConsoleLevel::Error, error);
            return error;
        }
    }
    switch (mixedContentFor(doc_->url, url, destination)) {
    case MixedContent::Block: {
        std::string error = "Mixed Content: blocked " + url.href();
        consoleMessage(ConsoleLevel::Error, error);
        return error;
    }
    case MixedContent::Upgrade:
        url.scheme = "https";
        break;
    case MixedContent::Allow:
        // (Content of this computer with http in a page with https: the page is not all secure from here on.)
        if ((url.scheme == "http" || url.scheme == "ws") && doc_->url.origin().rfind("https://", 0) == 0)
            for (Page* page = this; page; page = page->parent_)
                page->insecureContent_ = true;
        break;
    }
    return std::string();
}

void Page::consoleMessage(ConsoleLevel level, std::string_view text)
{
    if (view_.host) {
        view_.host->consoleMessage(view_, int(level), std::string(text));
        return;
    }
    if (std::getenv("WEBKIT_CONSOLE"))
        std::fprintf(stderr, "[console] %.*s\n", int(text.size()), text.data());
}

void Page::alert(const std::string& message)
{
    if (view_.uiDelegate)
        view_.uiDelegate->runJavaScriptAlertPanel(view_, message, [] {});
}

bool Page::confirm(const std::string& message)
{
    auto result = std::make_shared<bool>(false);
    if (view_.uiDelegate)
        view_.uiDelegate->runJavaScriptConfirmPanel(view_, message, [result](bool ok) { *result = ok; });
    return *result;
}

bool Page::prompt(const std::string& message, const std::string& defaultText, std::string& out)
{
    auto result = std::make_shared<std::pair<bool, std::string>>(false, std::string());
    if (view_.uiDelegate)
        view_.uiDelegate->runJavaScriptTextInputPanel(view_, message, defaultText, [result](bool ok, const std::string& text) {
            *result = {ok, text};
        });
    out = result->second;
    return result->first;
}

void Page::scriptMessage(const std::string& name, const std::string& body)
{
    UserContentController& controller = *config_.userContentController;
    if (ScriptMessageHandler* h = controller.handler(name))
        h->didReceiveScriptMessage(controller, ScriptMessage{name, body, doc_ ? doc_->url.href() : std::string()});
}

bool Page::openWindow(const Url& url, const std::string& target)
{
    if (!view_.uiDelegate || (!userGesture_ && !config_.javaScriptCanOpenWindowsAutomatically))
        return false;
    NavigationAction action;
    action.request = URLRequest(url.href());
    action.targetIsMainFrame = false;
    action.navigationType = userGesture_ ? NavigationType::LinkActivated : NavigationType::Other;
    WebView* opened = view_.uiDelegate->createWebView(view_, config_, action, WindowFeatures());
    if (!opened)
        return false;
    opened->page().openedByScript = true;
    opened->load(action.request);
    (void)target;
    return true;
}

void Page::closeWindow()
{
    if (!openedByScript || !view_.uiDelegate)
        return;
    auto alive = alive_;
    platform_.runLoop().post([this, alive] {
        if (*alive)
            view_.uiDelegate->webViewDidClose(view_);
    });
}

void Page::titleChanged()
{
    if (!doc_)
        return;
    if (history.current_ >= 0)
        history.entries_[std::size_t(history.current_)].item.title = doc_->title();
    changed();
}

// ------------------------------------------------------------------------------------------------- forms ---

namespace {

bool isListedControl(const Element& e)
{
    return e.hasTag(names::input) || e.hasTag(names::select) || e.hasTag(names::textarea) || e.hasTag(names::button);
}

std::string controlValueOf(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->valueDirty)
        return r->value.str();
    if (e.hasTag(names::textarea))
        return e.textContent();
    return std::string(e.attribute(names::value));
}

bool isChecked(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->checkedDirty)
        return r->checked;
    return e.hasAttribute(names::checked);
}

std::string optionValue(const Element& option)
{
    if (option.hasAttribute(names::value))
        return std::string(option.attribute(names::value));
    // The text with its white space collapsed.
    std::string out;
    for (char c : option.textContent()) {
        if (isAsciiSpace(c)) {
            if (!out.empty() && out.back() != ' ')
                out += ' ';
        } else {
            out += c;
        }
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

}  // namespace

std::vector<Element*> formControls(Element& form)
{
    std::vector<Element*> out;
    const std::string id(form.id().view());
    Document& doc = form.document();
    for (Node* n = doc.firstChild(); n; n = n->traverseNext()) {
        Element* e = toElement(n);
        if (!e || !isListedControl(*e))
            continue;
        if (e->hasAttribute(names::form) ? (!id.empty() && e->attribute(names::form) == id) : form.contains(e)) {
            // (a control in a nested form belongs to that form)
            Element* owner = nullptr;
            for (Element* p = e->parentElement(); p; p = p->parentElement())
                if (p->hasTag(names::form)) {
                    owner = p;
                    break;
                }
            if (!e->hasAttribute(names::form) && owner != &form)
                continue;
            out.push_back(e);
        }
    }
    return out;
}

std::vector<Element*> selectOptions(Element& select)
{
    std::vector<Element*> out;
    for (Node* n = select.firstChild(); n; n = n->traverseNext(&select))
        if (Element* e = toElement(n); e && e->hasTag(names::option))
            out.push_back(e);
    return out;
}

int selectedIndexOf(Element& select)
{
    // As the bindings have it: the chosen option, else the last with the attribute, else the first enabled one.
    std::vector<Element*> options = selectOptions(select);
    if (select.hasAttribute(names::multiple)) {
        // (Each option has its own state: the first selected one.)
        for (std::size_t i = 0; i < options.size(); ++i)
            if (optionSelected(*options[i]))
                return int(i);
        return -1;
    }
    if (const ElementRare* r = select.rareIfExists(); r && r->valueDirty)
        return r->selectedIndex < int(options.size()) ? r->selectedIndex : -1;
    int last = -1;
    for (std::size_t i = 0; i < options.size(); ++i)
        if (options[i]->hasAttribute(names::selected))
            last = int(i);
    if (last >= 0 || select.hasAttribute(names::multiple))
        return last;
    for (std::size_t i = 0; i < options.size(); ++i)
        if (!options[i]->hasAttribute(names::disabled))
            return int(i);
    return -1;
}

void Page::submitForm(Element& form, Element* submitter)
{
    if (!doc_)
        return;
    AtomTable& atoms = doc_->atoms();
    auto attr = [&](const char* formName, Atom formAttr) -> std::string {
        if (submitter && submitter->hasAttribute(atoms.intern(formName)))
            return std::string(submitter->attribute(atoms.intern(formName)));
        return std::string(form.attribute(formAttr));
    };
    const std::string action = attr("formaction", names::action);
    Url target = action.empty() ? doc_->url : doc_->completeUrl(action);
    if (!target.valid)
        return;
    if (const std::string refused = csp_.checkUrl("form-action", target, doc_->url); !refused.empty()) {
        consoleMessage(ConsoleLevel::Error, "Refused to send a form to " + target.href() + ": it violates the Content-Security-Policy directive \"" +
                                                refused + "\"");
        return;
    }
    const std::string method = asciiLower(attr("formmethod", names::method));
    const std::string enctype = asciiLower(attr("formenctype", names::enctype));
    const std::string targetName = attr("formtarget", names::target);

    struct Entry
    {
        Entry(std::string n, std::string v, const WebFile* f = nullptr) : first(std::move(n)), second(std::move(v)), file(f) {}
        std::string first, second;
        const WebFile* file;  ///< a file: `second` is its name
    };
    const WebFile noFile;
    std::vector<Entry> entries;
    for (Element* e : formControls(form)) {
        if (e->hasAttribute(names::disabled))
            continue;
        const std::string name(e->attribute(names::name));
        if (e->hasTag(names::select)) {
            if (name.empty())
                continue;
            std::vector<Element*> options = selectOptions(*e);
            if (e->hasAttribute(names::multiple)) {
                for (Element* o : options)
                    if (optionSelected(*o))
                        entries.emplace_back(name, optionValue(*o));
            } else if (const int i = selectedIndexOf(*e); i >= 0) {
                entries.emplace_back(name, optionValue(*options[std::size_t(i)]));
            }
            continue;
        }
        const std::string type = e->hasTag(names::button) ? asciiLower(e->hasAttribute(names::type) ? e->attribute(names::type) : "submit")
                                 : e->hasTag(names::textarea) ? std::string("textarea")
                                                              : asciiLower(e->attribute(names::type));
        if (type == "submit" || type == "image" || type == "button" || type == "reset") {
            if (e != submitter || name.empty())
                continue;
            if (type == "image") {
                entries.emplace_back(name + ".x", "0");
                entries.emplace_back(name + ".y", "0");
                continue;
            }
            entries.emplace_back(name, controlValueOf(*e));
            continue;
        }
        if (name.empty())
            continue;
        if (type == "file") {
            const ElementRare* r = e->rareIfExists();
            if (r && r->files)
                for (const WebFile& f : *r->files)
                    entries.emplace_back(name, f.name, &f);
            if (!r || !r->files || r->files->empty())
                entries.emplace_back(name, std::string(), &noFile);
            continue;
        }
        if (type == "checkbox" || type == "radio") {
            if (isChecked(*e))
                entries.emplace_back(name, e->hasAttribute(names::value) ? std::string(e->attribute(names::value)) : std::string("on"));
            continue;
        }
        std::string value = controlValueOf(*e);
        if (type == "textarea") {
            // Line breaks go as CR LF.
            std::string crlf;
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (value[i] == '\n' && (i == 0 || value[i - 1] != '\r'))
                    crlf += '\r';
                crlf += value[i];
            }
            value = std::move(crlf);
        }
        entries.emplace_back(name, value);
    }

    URLRequest request;
    if (method == "post") {
        request.httpMethod = "POST";
        if (enctype == "multipart/form-data") {
            const std::string boundary = "----WebKitFormBoundary" + std::to_string(std::uint64_t(monotonicMilliseconds() * 1000));
            const auto quoted = [](const std::string& s) {
                std::string out;
                for (char c : s)
                    out += c == '"' ? std::string("%22") : c == '\r' ? std::string("%0D") : c == '\n' ? std::string("%0A") : std::string(1, c);
                return out;
            };
            for (const auto& kv : entries) {
                request.httpBody += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + (kv.file ? quoted(kv.first) : kv.first) + "\"";
                if (kv.file)
                    request.httpBody += "; filename=\"" + quoted(kv.second) + "\"\r\nContent-Type: " +
                                        (kv.file->type.empty() ? std::string("application/octet-stream") : kv.file->type);
                request.httpBody += "\r\n\r\n";
                if (!kv.file)
                    request.httpBody += kv.second;
                else if (kv.file->data)
                    request.httpBody += *kv.file->data;
                request.httpBody += "\r\n";
            }
            request.httpBody += "--" + boundary + "--\r\n";
            request.headers.emplace_back("Content-Type", "multipart/form-data; boundary=" + boundary);
        } else if (enctype == "text/plain") {
            for (const auto& kv : entries)
                request.httpBody += kv.first + "=" + kv.second + "\r\n";
            request.headers.emplace_back("Content-Type", "text/plain");
        } else {
            for (const auto& kv : entries)
                request.httpBody += (request.httpBody.empty() ? "" : "&") + formUrlEncode(kv.first) + "=" + formUrlEncode(kv.second);
            request.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
        }
    } else {
        std::string query;
        for (const auto& kv : entries)
            query += (query.empty() ? "" : "&") + formUrlEncode(kv.first) + "=" + formUrlEncode(kv.second);
        target.query = query;
        target.hasQuery = true;
    }
    request.url = target.href();
    if (targetName == "_blank") {
        openWindow(target, targetName);
        return;
    }
    startNavigation(request, NavigationType::FormSubmitted, false, -1, true);
}

// ------------------------------------------------------------------------------------- style, layout, paint ---

LayoutBox* Page::updateLayout()
{
    if (!doc_)
        return nullptr;
    if (doc_->version - laidOutVersion_ == outsideChanges_) {
        laidOutVersion_ = doc_->version;  // (only nodes out of the document changed)
        outsideChanges_ = 0;
    }
    const bool stylesValid = doc_->version == laidOutVersion_ && epoch_ == laidOutEpoch_;
    if (stylesValid && layoutEpoch_ == laidOutLayoutEpoch_)
        return layoutResult.root;
    animations_.setNow(monotonicMilliseconds());
    hiddenStyled_.clear();
    oldStyles_.clear();
    const bool restyled = !stylesValid && restyleChanged();
    // (No sheet came, went or changed: a pass for the document uses the rules again.)
    bool sameRules = resolver_ && epoch_ == laidOutEpoch_ && doc_->version - laidOutVersion_ == styleChanges_ + outsideChanges_;
    // (An animation gives another value at another time: no comparison.)
    verifyStylePending_ = (verifyStylePending_ || (restyled && verifyRestyle)) && !animations_.active();
    // Only what the painter reads changed (a color on :hover, an opacity that animates): the boxes stay.
    const bool kept = restyled && styleOnly_ && layoutEpoch_ == laidOutLayoutEpoch_ && layoutResult.root && keepBoxes();
    oldStyles_.clear();
    styleOnly_ = true;
    styleChanged_.clear();
    styleOverflow_ = false;
    styleChanges_ = 0;
    outsideChanges_ = 0;
    if (kept) {
        laidOutVersion_ = doc_->version;
        ++paintOnlyUpdates;
        needsPaint_ = true;
        verifyPending_ = verifyPaintOnly;
        if (animations_.active())
            scheduleFrame();
        return layoutResult.root;
    }
    // A layout that changes the size of a query container computes the styles again (at most twice more).
    for (int pass = 0;; ++pass) {
        layoutResult = LayoutResult();
        layoutArena_.reset();
        if ((stylesValid || restyled) && pass == 0) {
            // The styles stay; the boxes are about to be made again.
            for (Node* n = doc_->firstChild(); n; n = n->traverseNextShadowIncluding())
                if (Element* e = toElement(n))
                    e->box = nullptr;
        } else if (sameRules) {
            styleArena_.reset();
            resolver_->resolveDocument();
            ++fullStylePasses;
            fullStyleBytes_ = styleArena_.usedBytes();
        } else {
            std::vector<std::shared_ptr<css::StyleSheet>> sheets;
            collectSheets(sheets);
            StyleEnvironment env;
            env.media = media();
            env.minimumFontSize = config_.minimumFontSize;
            env.containers = &containerSizes_;
            env.animator = &animations_;
            env.fonts = &platform_.fonts();
            resolver_.reset();
            styleArena_.reset();
            resolverSheets_ = std::move(sheets);
            resolver_ = std::make_unique<StyleResolver>(*doc_, env, styleArena_, resolverSheets_);
            resolver_->resolveDocument();
            ++fullStylePasses;
            fullStyleBytes_ = styleArena_.usedBytes();
            sameRules = true;
        }
        usesContainerQueries_ = resolver_->usesContainerQueries();
        layoutResult = layoutDocument(*doc_, layoutArena_, platform_, portWidth(), portHeight(), false, scrollbarsAlways());
        ++layoutPasses;
        // The viewport or a box with overflow: auto got or lost a scroll bar that takes room: the boxes again (at most
        // three times; after the first, bars are only added, so that the passes end).
        for (int bars = 0; bars < 3; ++bars) {
            const bool viewportBars = findViewportBars(bars > 0);
            if (!viewportBars && !layoutResult.barsChanged)
                break;
            layoutArena_.reset();
            for (Node* n = doc_->firstChild(); n; n = n->traverseNextShadowIncluding())
                if (Element* e = toElement(n))
                    e->box = nullptr;
            layoutResult = layoutDocument(*doc_, layoutArena_, platform_, portWidth(), portHeight(), bars > 0, scrollbarsAlways());
            ++layoutPasses;
        }
        if (!usesContainerQueries_ || !measureContainers() || pass == 2)
            break;
    }
    laidOutVersion_ = doc_->version;
    laidOutEpoch_ = epoch_;
    laidOutLayoutEpoch_ = layoutEpoch_;
    clampScroll();
    placeStickyBoxes();
    needsPaint_ = true;
    laidOut_ = true;
    if (!frames_.empty())
        sizeFrames();
    if (animations_.active())
        scheduleFrame();  // (a style pass started an animation or a transition)
    return layoutResult.root;
}

void Page::runAnimations()
{
    std::vector<Ref<Element>> changed;
    std::vector<Animations::Event> events;
    animations_.tick(lastFrame_, changed, events);
    for (const Ref<Element>& e : changed) {
        if (!e->isConnected() || &e->document() != doc_.get())
            continue;
        ++doc_->version;
        restyleBelow(e.get(), true);
    }
    if (!changed.empty())
        invalidate();
    const std::uint64_t gen = generation_;
    for (const Animations::Event& e : events) {
        if (gen != generation_ || !bindings_ || !doc_)
            return;
        Ref<Event> ev(new Event(doc_->atoms().intern(e.type), e.transition ? EventInterface::TransitionEvent : EventInterface::AnimationEvent));
        ev->bubbles = true;
        ev->isTrusted = true;
        ev->timeStamp = lastFrame_;
        ev->data = DomString(e.name);
        ev->loaded = e.elapsed;
        bindings_->dispatch(*e.target, *ev);
        if (bindings_)
            bindings_->runMicrotasks();
    }
    if (animations_.active())
        scheduleFrame();
}

bool Page::restyleChanged()
{
    // Only such changes came since the last pass, and the old styles in the arena are not more than the live ones.
    if (!resolver_ || epoch_ != laidOutEpoch_ || doc_->version - laidOutVersion_ != styleChanges_ + outsideChanges_ ||
        styleOverflow_ || styleArena_.usedBytes() > 2 * fullStyleBytes_ + 65536)
        return false;
    std::vector<Element*> list;
    for (const Ref<Element>& e : styleChanged_)
        if (e->isConnected() && &e->document() == doc_.get())
            list.push_back(e.get());
    // The roots under another root go with it.
    std::unordered_set<const Node*> roots(list.begin(), list.end()), done;
    for (Element* e : list) {
        if (!done.insert(e).second)
            continue;
        bool inner = false;
        for (Node* p = parentOrHost(*e); p && !inner; p = parentOrHost(*p))
            inner = roots.count(p) != 0;
        if (inner)
            continue;
        if (styleOnly_) {
            oldStyles_.push_back(OldStyle{Ref<Element>(e), e->style, e->beforeStyle, e->afterStyle});
            for (Node* n = e->firstChild(); n; n = n->traverseNextShadowIncluding(e))
                if (Element* below = toElement(n))
                    oldStyles_.push_back(OldStyle{Ref<Element>(below), below->style, below->beforeStyle, below->afterStyle});
        }
        if (!resolver_->resolveSubtree(*e))
            return false;  // (the full pass computes all of them again)
    }
    return true;
}

bool Page::verifyPaintOnly = false;
std::uint64_t Page::paintOnlyMismatches = 0;
bool Page::verifyRestyle = false;
std::uint64_t Page::restyleMismatches = 0;

bool Page::keepBoxes()
{
    // Each style that was replaced must give the same layout as the new one. A form control keeps copies of its style
    // for its parts: it needs new boxes when its style changed at all.
    auto same = [](const ComputedStyle* before, const ComputedStyle* now) {
        return before == now || (before && now && sameLayout(*before, *now));
    };
    for (const OldStyle& o : oldStyles_) {
        const Element& e = *o.element;
        if (!same(o.style, e.style) || !same(o.before, e.beforeStyle) || !same(o.after, e.afterStyle))
            return false;
        if (e.box && e.box->control != Control::None && o.style && std::memcmp(o.style, e.style, sizeof(ComputedStyle)) != 0)
            return false;
    }
    // The boxes point to the old styles: these get the new values (and keep the font that layout found).
    auto renew = [](const ComputedStyle* before, const ComputedStyle*& now) {
        if (!before || before == now)
            return;
        ComputedStyle& target = const_cast<ComputedStyle&>(*before);
        platform::Font* font = target.font;
        target = *now;
        target.font = font;
        now = before;
    };
    for (const OldStyle& o : oldStyles_) {
        Element& e = *o.element;
        renew(o.style, e.style);
        renew(o.before, e.beforeStyle);
        renew(o.after, e.afterStyle);
    }
    // (A transform can change what the page and its scroll containers can scroll to.)
    updateScrollExtents(layoutResult, portWidth(), portHeight());
    clampScroll();
    return true;
}

bool Page::measureContainers()
{
    std::unordered_map<const Element*, ContainerSize> sizes;
    std::vector<Ref<Element>> refs;
    for (Node* n = doc_->firstChild(); n; n = n->traverseNextShadowIncluding()) {
        Element* e = toElement(n);
        if (!e || !e->style || e->style->containerType == ContainerType::Normal || !e->box)
            continue;
        sizes[e] = ContainerSize{e->box->contentWidth(), e->box->contentHeight()};
        refs.emplace_back(e);
    }
    const bool changed = sizes.size() != containerSizes_.size() ||
                         std::any_of(sizes.begin(), sizes.end(), [&](const auto& kv) {
                             auto it = containerSizes_.find(kv.first);
                             return it == containerSizes_.end() || it->second.width != kv.second.width ||
                                    it->second.height != kv.second.height;
                         });
    containerSizes_ = std::move(sizes);
    containerRefs_ = std::move(refs);
    return changed;
}

void Page::clampScroll()
{
    const float maxX = std::max(0.f, layoutResult.documentWidth - portWidth());
    const float maxY = std::max(0.f, layoutResult.documentHeight - portHeight());
    pageScrollX = std::clamp(pageScrollX, 0.f, maxX);
    pageScrollY = std::clamp(pageScrollY, 0.f, maxY);
}

void Page::scrollTo(float x, float y)
{
    updateLayout();
    const float oldX = pageScrollX, oldY = pageScrollY;
    pageScrollX = std::isnan(x) ? 0 : x;
    pageScrollY = std::isnan(y) ? 0 : y;
    clampScroll();
    if (pageScrollX == oldX && pageScrollY == oldY)
        return;
    scrollEventPending_ = true;
    needsPaint_ = true;
    scheduleFrame();
    placeStickyBoxes();
    showScrollbars(nullptr);
}

void Page::elementScrolled(Element& element)
{
    needsPaint_ = true;
    scheduleFrame();
    placeStickyBoxes();
    showScrollbars(&element);
}

void Page::placeStickyBoxes()
{
    if (layoutResult.root && layoutResult.hasSticky)
        placeSticky(layoutResult.root, pageScrollX, pageScrollY, portWidth(), portHeight());
}

// ------------------------------------------------------------------------------------------------ scroll bars ---

ScrollThumbs Page::viewportThumbs()
{
    // (overflow: hidden on the root or the body takes the bar of its axis away.)
    bool barX = true, barY = true;
    for (const Element* e : {static_cast<const Element*>(doc_->documentElement()), static_cast<const Element*>(doc_->body())})
        if (e && e->style) {
            barX = barX && !e->style->scrollbarsNone && e->style->overflowX != Overflow::Hidden && e->style->overflowX != Overflow::Clip;
            barY = barY && !e->style->scrollbarsNone && e->style->overflowY != Overflow::Hidden && e->style->overflowY != Overflow::Clip;
        }
    const bool styled = viewportBarOwner() != nullptr;
    if (styled || barWidth_ > 0 || barHeight_ > 0)
        return roomScrollbars(portWidth(), portHeight(), barWidth_, barHeight_, layoutResult.documentWidth, layoutResult.documentHeight,
                              pageScrollX, pageScrollY, !styled);
    return scrollThumbs(viewportWidth(), viewportHeight(), layoutResult.documentWidth, layoutResult.documentHeight, pageScrollX,
                        pageScrollY, barX, barY);
}

const Element* Page::viewportBarOwner() const
{
    // (As in Safari: the body first, then the root.)
    for (const Element* e : {static_cast<const Element*>(doc_->body()), static_cast<const Element*>(doc_->documentElement())})
        if (e && e->style && e->style->scrollbarWidth >= 0)
            return e;
    return nullptr;
}

bool Page::scrollbarsAlways() const
{
    switch (config_.scrollbarMode) {
    case WebViewConfiguration::ScrollbarMode::Always:
        return true;
    case WebViewConfiguration::ScrollbarMode::WhenScrolling:
        return false;
    default:
        return platform_.scrollbarsAlwaysShow();
    }
}

bool Page::findViewportBars(bool onlyAdd)
{
    const Element* owner = viewportBarOwner();
    const float system = scrollbarsAlways() ? kSystemScrollbar : 0;
    const float width = owner ? owner->style->scrollbarWidth : system, height = owner ? owner->style->scrollbarHeight : system;
    // overflow: hidden on the root or the body takes the bar of its axis away; overflow: scroll on the root always
    // shows it.
    bool barX = true, barY = true, alwaysX = false, alwaysY = false;
    for (const Element* e : {static_cast<const Element*>(doc_->documentElement()), static_cast<const Element*>(doc_->body())})
        if (e && e->style) {
            barX = barX && !e->style->scrollbarsNone && e->style->overflowX != Overflow::Hidden && e->style->overflowX != Overflow::Clip;
            barY = barY && !e->style->scrollbarsNone && e->style->overflowY != Overflow::Hidden && e->style->overflowY != Overflow::Clip;
        }
    if (const Element* root = doc_->documentElement(); root && root->style) {
        alwaysX = root->style->overflowX == Overflow::Scroll;
        alwaysY = root->style->overflowY == Overflow::Scroll;
    }
    float w = barY && (alwaysY || layoutResult.documentHeight > portHeight() + 0.5f) ? width : 0;
    float h = barX && (alwaysX || layoutResult.documentWidth > portWidth() + 0.5f) ? height : 0;
    if (onlyAdd) {
        w = std::max(w, barWidth_);
        h = std::max(h, barHeight_);
    }
    if (w == barWidth_ && h == barHeight_)
        return false;
    barWidth_ = w;
    barHeight_ = h;
    return true;
}

void Page::showScrollbars(Element* owner)
{
    barOwner_ = owner;
    barViewport_ = !owner;
    if (barTimer_)
        platform_.runLoop().cancelTimer(barTimer_);
    barTimer_ = platform_.runLoop().addTimer(1200, [this, alive = alive_] {
        if (!*alive)
            return;
        barTimer_ = 0;
        if (thumbPressed_)
            return;
        barOwner_ = nullptr;
        barViewport_ = false;
        needsPaint_ = true;
        scheduleFrame();
    });
}

bool Page::pressThumb(float cx, float cy, Element* under)
{
    const bool always = scrollbarsAlways();
    // (A thumb is thin: a press near it counts.)
    auto on = [&](const Rect& r, float x, float y) { return r.w > 0 && x >= r.x - 4 && x < r.x + r.w + 4 && y >= r.y - 4 && y < r.y + r.h + 4; };
    auto take = [&](const ScrollThumbs& t, float x, float y, Element* owner) {
        if (!on(t.vertical, x, y) && !on(t.horizontal, x, y))
            return false;
        thumbPressed_ = true;
        thumbVertical_ = on(t.vertical, x, y);
        thumbGrab_ = thumbVertical_ ? y - t.vertical.y : x - t.horizontal.x;
        showScrollbars(owner);
        return true;
    };
    // A press in the track of a bar, off its thumb: one page toward the press (-1, 1), or 0. `w`, `h`: the far edges
    // of the port, where the tracks are.
    auto page = [&](const Rect& thumb, bool vertical, float x, float y, float w, float h) {
        if (thumb.w <= 0)
            return 0;
        const float across = vertical ? x : y, along = vertical ? y : x;
        const float lane = vertical ? thumb.x : thumb.y, edge = vertical ? w : h;
        const float start = vertical ? thumb.y : thumb.x, length = vertical ? thumb.h : thumb.w;
        if (across < lane - 4 || across >= edge)
            return 0;
        return along < start ? -1 : along >= start + length ? 1 : 0;
    };
    if (always || barViewport_ || viewportBarOwner()) {
        const ScrollThumbs t = viewportThumbs();
        if (take(t, cx, cy, nullptr))
            return true;
        const float w = portWidth(), h = portHeight();
        const int dy = page(t.vertical, true, cx, cy, viewportWidth(), viewportHeight());
        const int dx = page(t.horizontal, false, cx, cy, viewportWidth(), viewportHeight());
        if (dx || dy) {
            scrollTo(pageScrollX + float(dx) * std::round(w * 0.9f), pageScrollY + float(dy) * std::round(h * 0.9f));
            showScrollbars(nullptr);
            return true;
        }
    }
    for (Element* e = under; e; e = e->parentElement()) {
        Rect r;
        if (!e->box || !e->box->scrolls() || !(always || e == barOwner_.get() || e->box->style->scrollbarWidth >= 0) || !elementRect(*e, r))
            continue;
        const LayoutBox& b = *e->box;
        const ScrollThumbs t = scrollThumbs(b);
        float x = cx + pageScrollX, y = cy + pageScrollY;
        if (!localPoint(&b, x, y))
            continue;
        x -= r.x, y -= r.y;
        if (take(t, x, y, e))
            return true;
        const float w = b.portWidth(), h = b.portHeight();
        const int dy = page(t.vertical, true, x, y, b.w - b.border[1], b.h - b.border[2]);
        const int dx = page(t.horizontal, false, x, y, b.w - b.border[1], b.h - b.border[2]);
        if (!dx && !dy)
            continue;
        ElementRare& rare = e->rare();
        const float left = std::clamp(rare.scrollLeft + float(dx) * std::round(w * 0.9f), 0.f, std::max(0.f, b.scrollWidth - w));
        const float top = std::clamp(rare.scrollTop + float(dy) * std::round(h * 0.9f), 0.f, std::max(0.f, b.scrollHeight - h));
        if (left != rare.scrollLeft || top != rare.scrollTop) {
            rare.scrollLeft = left;
            rare.scrollTop = top;
            Ref<Element> keep(e);
            fireSimpleEvent(*e, "scroll");
            elementScrolled(*e);
        }
        showScrollbars(e);
        return true;
    }
    return false;
}

void Page::dragThumb(float cx, float cy)
{
    auto to = [&](float at, float travel, float max, float start) { return travel > 0 ? (at - thumbGrab_ - start) / travel * max : 0; };
    if (barViewport_) {
        const ScrollThumbs t = viewportThumbs();
        if (thumbVertical_)
            scrollTo(pageScrollX, to(cy, t.travelY, layoutResult.documentHeight - portHeight(), t.startY));
        else
            scrollTo(to(cx, t.travelX, layoutResult.documentWidth - portWidth(), t.startX), pageScrollY);
        return;
    }
    Ref<Element> e = barOwner_;
    Rect rect;
    float px = cx + pageScrollX, py = cy + pageScrollY;
    if (!e || !e->box || !elementRect(*e, rect) || !localPoint(e->box, px, py))
        return;
    const LayoutBox& b = *e->box;
    const ScrollThumbs t = scrollThumbs(b);
    ElementRare& r = e->rare();
    const float maxX = std::max(0.f, b.scrollWidth - b.portWidth());
    const float maxY = std::max(0.f, b.scrollHeight - b.portHeight());
    const float x = thumbVertical_ ? r.scrollLeft : std::clamp(to(px - rect.x - b.border[3], t.travelX, maxX, t.startX), 0.f, maxX);
    const float y = thumbVertical_ ? std::clamp(to(py - rect.y - b.border[0], t.travelY, maxY, t.startY), 0.f, maxY) : r.scrollTop;
    if (x == r.scrollLeft && y == r.scrollTop)
        return;
    r.scrollLeft = x;
    r.scrollTop = y;
    fireSimpleEvent(*e, "scroll");
    elementScrolled(*e);
}

void Page::setViewport(float width, float height)
{
    if (width == viewWidth && height == viewHeight)
        return;
    viewWidth = std::max(1.f, width);
    viewHeight = std::max(1.f, height);
    // The styles hold when no media query has another result and no length used a viewport unit: only a layout then.
    if (resolver_ && epoch_ == laidOutEpoch_ && !resolver_->viewportChanges(viewportWidth(), viewportHeight()))
        ++layoutEpoch_;
    else
        ++epoch_;
    resizeEventPending_ = true;
    invalidate();
    chooseImagesAgain();
}

void Page::chooseImagesAgain()
{
    if (!doc_)
        return;
    // An image with candidates, or in a picture: another candidate or another source may be the one now.
    std::vector<Ref<Element>> images;
    for (Node* n = doc_->firstChild(); n; n = n->traverseNextShadowIncluding()) {
        Element* e = toElement(n);
        if (!e || !e->isHtml() || !e->hasTag(names::img))
            continue;
        const Element* parent = toElement(e->parent());
        if (e->hasAttribute(names::srcset) || (parent && parent->isHtml() && parent->hasTag(names::picture)))
            images.emplace_back(e);
    }
    for (const Ref<Element>& e : images)
        loadImage(*e);
}

void Page::setZoom(float z)
{
    z = std::clamp(z, 0.25f, 5.f);
    if (z == zoom)
        return;
    zoom = z;
    ++epoch_;
    resizeEventPending_ = true;
    invalidate();
}

void Page::setDark(bool dark)
{
    if (dark == media_.dark)
        return;
    media_.dark = dark;
    for (Frame& f : frames_)
        if (f.page)
            f.page->setDark(dark);
    ++epoch_;
    invalidate();
    chooseImagesAgain();
}

void Page::setDeviceScale(float scale)
{
    if (scale <= 0 || scale == deviceScale)
        return;
    deviceScale = scale;
    ++epoch_;
    invalidate();
}

void Page::invalidate()
{
    needsPaint_ = true;
    if (parent_)
        parent_->invalidate();  // (its list holds this page's items: they change)
    scheduleFrame();
}

void Page::scheduleFrame()
{
    if (frameScheduled_)
        return;
    frameScheduled_ = true;
    const double now = monotonicMilliseconds();
    const double delay = std::max(0.0, 16.0 - (now - lastFrame_));
    auto alive = alive_;
    platform_.runLoop().addTimer(delay, [this, alive] {
        if (*alive)
            frame();
    });
}

void Page::frame()
{
    frameScheduled_ = false;
    lastFrame_ = monotonicMilliseconds();
    if (!doc_ || !bindings_)
        return;
    const std::uint64_t gen = generation_;
    if (resizeEventPending_) {
        resizeEventPending_ = false;
        updateLayout();
        fireSimpleEvent(bindings_->window(), "resize");
        if (gen != generation_)
            return;
    }
    if (scrollEventPending_) {
        scrollEventPending_ = false;
        fireSimpleEvent(*doc_, "scroll", true);
        if (gen != generation_)
            return;
    }
    if (animations_.active()) {
        runAnimations();
        if (gen != generation_ || !doc_ || !bindings_)
            return;
    }
    bindings_->animationFrame(lastFrame_);
    bindings_->runMicrotasks();
    if (gen != generation_)
        return;
    updateLayout();
    if (!lazyFrames_.empty())
        startLazyFrames();
    if (laidOut_) {
        laidOut_ = false;
        bindings_->layoutDone();
        bindings_->runMicrotasks();
        if (gen != generation_)
            return;
        updateLayout();
        laidOut_ = false;
    }
    if (needsPaint_) {
        paint();
        if (parent_)
            parent_->invalidate();  // (it draws this page's list)
        else if (view_.host)
            view_.host->setNeedsDisplay(view_);
    }
}

bool Page::renderBlocked() const
{
    return !firstPainted_ && blockingSheets_ > 0 && monotonicMilliseconds() - committedAt_ < kRenderBlockMs;
}

const DisplayList& Page::paint()
{
    if (renderBlocked()) {
        // (Nothing yet: the page without its style would show for a moment.)
        displayList_.clear();
        damage_ = Damage();
        return displayList_;
    }
    updateLayout();
    if (!needsPaint_)
        return displayList_;
    needsPaint_ = false;
    firstPainted_ = true;
    if (bindings_)
        bindings_->updateCanvases();
    // The list of the paint before stays for the damage: the two lists change places.
    const bool compare = !parent_ && !damage_.all;
    if (compare)
        std::swap(displayList_, paintedList_);
    displayList_.clear();
    if (!layoutResult.root) {
        damage_ = Damage();
        return displayList_;
    }
    PaintOptions options;
    options.viewportWidth = viewportWidth();
    options.viewportHeight = viewportHeight();
    options.scrollX = pageScrollX;
    options.scrollY = pageScrollY;
    options.focused = focused_.get();
    options.caretVisible = viewFocused_ && caretOn_ && editableFocus();
    options.image = [this](const char* url) -> std::shared_ptr<platform::Image> {
        if (!url)
            return nullptr;
        return image(url, false)->image;
    };
    if (!frames_.empty())
        options.frame = [this](const Element& iframe) -> const DisplayList* {
            Page* page = frameOf(iframe);
            return page ? &page->paint() : nullptr;
        };
    options.media = [this](const Element& element) {
        MediaControlsState state;
        const MediaInfo info = mediaInfo(const_cast<Element&>(element));
        state.ready = info.readyState > 0;
        state.paused = info.paused;
        state.time = info.time;
        state.duration = info.duration;
        state.show = info.paused || (hover_ && (hover_.get() == &element || element.contains(hover_.get())));
        return state;
    };
    options.transparentCanvas = parent_ != nullptr;
    options.scrollbarsAlways = scrollbarsAlways();
    options.scrollbarOwner = barOwner_.get();
    const ScrollThumbs thumbs = viewportThumbs();
    const Element* barOwner = viewportBarOwner();
    if (options.scrollbarsAlways || barViewport_ || barOwner)
        options.viewportThumbs = &thumbs;
    options.viewportBarParts = barOwner ? barOwner->rareIfExists() : nullptr;
#if WEBKIT_WITH_SELECTION
    const SelectedText selected = selectedNodes();
    Rect caret;
    if (!selected.empty())
        options.selected = &selected;
    options.selectionActive = viewFocused_;
    if (selectionCaret(caret))
        options.caret = &caret;
#endif
    paintDocument(layoutResult.root, platform_, options, displayList_);
    for (const bool styles : {false, true}) {
        // For tests. After an update that kept the boxes: the same paint from new boxes must give the same list.
        // After a style pass for a part of the tree: the same paint from new styles of all elements.
        if (!(styles ? verifyStylePending_ : verifyPending_))
            continue;
        (styles ? verifyStylePending_ : verifyPending_) = false;
        DisplayList kept;
        kept.items = displayList_.items;
        kept.text = displayList_.text;
        const std::uint64_t passes = fullStylePasses, layouts = layoutPasses;
        ++(styles ? epoch_ : layoutEpoch_);
        updateLayout();
        fullStylePasses = passes, layoutPasses = layouts;  // (not passes of the page)
        paintDocument(layoutResult.root, platform_, options, displayList_);
        bool same = kept.items.size() == displayList_.items.size() && kept.text == displayList_.text;
        if (!same && styles)
            std::fprintf(stderr, "restyle mismatch: %zu items, %zu with all styles new\n", kept.items.size(), displayList_.items.size());
        for (std::size_t i = 0; same && i < kept.items.size(); ++i) {
            const DisplayItem& a = kept.items[i];
            const DisplayItem& b = displayList_.items[i];
            same = a.kind == b.kind && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.font == b.font &&
                   std::memcmp(&a.color, &b.color, sizeof a.color) == 0 && a.alpha == b.alpha && a.index == b.index &&
                   a.textOffset == b.textOffset && a.textLength == b.textLength && std::memcmp(a.colors, b.colors, sizeof a.colors) == 0 &&
                   std::memcmp(a.widths, b.widths, sizeof a.widths) == 0 && std::memcmp(a.m, b.m, sizeof a.m) == 0 &&
                   a.blur == b.blur && a.spread == b.spread && a.dx == b.dx && a.dy == b.dy;
            if (!same)
                std::fprintf(stderr, "%s mismatch at item %zu of %zu: kind %d at %g,%g %gx%g; with %s: kind %d at %g,%g %gx%g\n",
                             styles ? "restyle" : "paint-only", i, kept.items.size(), int(a.kind), a.x, a.y, a.w, a.h,
                             styles ? "all styles new" : "layout", int(b.kind), b.x, b.y, b.w, b.h);
        }
        if (!same)
            ++(styles ? restyleMismatches : paintOnlyMismatches);
    }
    cullDisplayList(displayList_);
    if (compare) {
        // The scroll moves the old picture when it is a whole number of device pixels.
        const float moveX = paintedScrollX_ - pageScrollX, moveY = paintedScrollY_ - pageScrollY;
        const float deviceX = moveX * zoom * deviceScale, deviceY = moveY * zoom * deviceScale;
        Damage d;
        if (std::abs(deviceX - std::round(deviceX)) < 1e-3f && std::abs(deviceY - std::round(deviceY)) < 1e-3f)
            diffDisplayLists(paintedList_, displayList_, moveX, moveY, d);
        if (d.all) {
            damage_ = Damage();
        } else {
            for (DamageRect& r : damage_.rects)
                r.x += d.scrollX, r.y += d.scrollY;
            damage_.scrollX += d.scrollX;
            damage_.scrollY += d.scrollY;
            const std::vector<DamageRect> waiting = std::move(damage_.rects);
            damage_.rects.clear();
            for (const DamageRect& r : waiting) {
                // (A rectangle that the scroll moved stays inside the viewport.)
                const float l = std::max(0.f, r.x), t = std::max(0.f, r.y);
                addDamage(damage_, DamageRect{l, t, std::min(displayList_.width, r.x + r.w) - l, std::min(displayList_.height, r.y + r.h) - t});
            }
            for (const DamageRect& r : d.rects)
                addDamage(damage_, r);
        }
    }
    paintedScrollX_ = pageScrollX;
    paintedScrollY_ = pageScrollY;
    return displayList_;
}

Damage Page::takeDamage()
{
    paint();
    Damage out = std::move(damage_);
    damage_ = Damage();
    damage_.all = false;
    return out;
}

// ---------------------------------------------------------------------------------------------------- frames ---

ScriptHost* frameHost(std::uint64_t id)
{
    auto it = frameRegistry().find(id);
    return it == frameRegistry().end() ? nullptr : it->second;
}

void Page::resolveHiddenStyle(Element& element)
{
    if (!resolver_ || !element.isConnected())
        return;
    std::vector<Element*> chain;  // the element and the elements above it
    for (Element* e = &element; e; e = e->parentElement())
        chain.push_back(e);
    // The highest element that is not shown has a style; the elements below it get theirs here.
    std::size_t i = chain.size();
    while (i > 0 && chain[i - 1]->style && chain[i - 1]->style->display != Display::None)
        --i;
    if (i == 0 || !chain[i - 1]->style)
        return;
    for (std::size_t k = i - 1; k-- > 0;)
        if (hiddenStyled_.insert(chain[k]).second)
            resolver_->resolve(*chain[k], chain[k + 1]->style);
}

Bindings* Page::scriptPeer()
{
    // A frame shares the script context of its parent when the two documents have one origin: about:blank and srcdoc
    // documents have the parent's. A sandbox without allow-same-origin gives the frame an origin of its own.
    if (!parent_ || !owner_ || !doc_ || !parent_->doc_ || !parent_->bindings_)
        return nullptr;
    const Atom sandbox = owner_->document().atoms().intern("sandbox");
    if (owner_->hasAttribute(sandbox) && owner_->attribute(sandbox).find("allow-same-origin") == std::string_view::npos)
        return nullptr;
    // (A srcdoc document has the URL of its parent.)
    if (doc_->url.href() != "about:blank" && doc_->url.href() != parent_->doc_->url.href()) {
        const std::string origin = doc_->url.origin();
        if (origin == "null" || origin != parent_->doc_->url.origin())
            return nullptr;
    }
    return parent_->bindings_.get();
}

std::uint64_t Page::frameIdOf(Element& iframe)
{
    const Page* page = frameOf(iframe);
    return page ? page->frameId_ : 0;
}

std::vector<std::uint64_t> Page::childFrameIds()
{
    std::vector<std::uint64_t> ids;
    for (const Frame& f : frames_)
        ids.push_back(f.page->frameId_);
    return ids;
}

Page* Page::frameOf(const Element& iframe) const
{
    for (const Frame& f : frames_)
        if (f.element.get() == &iframe)
            return f.page.get();
    return nullptr;
}

void Page::startFrame(Element& iframe)
{
    if (!doc_ || &iframe.document() != doc_.get() || !iframe.isConnected())
        return;
    const std::string src(trimSpace(iframe.attribute(names::src)));
    const Url url = src.empty() ? Url() : doc_->completeUrl(src);
    // No frame in a frame of the same document, and none deeper than a few levels.
    int depth = 0;
    for (const Page* p = this; p; p = p->parent_, ++depth)
        if (depth > 8 || (url.valid && p->doc_ && p->doc_->url.withoutFragment() == url.withoutFragment()))
            return;
    Page* page = frameOf(iframe);
    if (!page && equalsIgnoringCase(iframe.attribute(names::loading), "lazy") && !nearViewport(iframe)) {
        // Later, if it comes near the viewport: a frame costs a script context.
        if (std::none_of(lazyFrames_.begin(), lazyFrames_.end(), [&](const Ref<Element>& e) { return e.get() == &iframe; }))
            lazyFrames_.emplace_back(&iframe);
        return;
    }
    const bool created = !page;
    if (!page) {
        frames_.push_back(Frame{Ref<Element>(&iframe), std::make_unique<Page>(view_, config_, this, &iframe)});
        page = frames_.back().page.get();
        page->setDeviceScale(deviceScale);
        page->setDark(media_.dark);
        page->setViewport(300, 150);
        if (bindings_)
            bindings_->framesChanged(frames_.size());
    }
    // The load event of this page waits for the frame.
    for (Frame& f : frames_)
        if (f.page.get() == page && !f.loading && !loadFired_) {
            f.loading = true;
            ++pending_;
        }
    if (iframe.hasAttribute(names::srcdoc)) {
        page->loadHtml(std::string(iframe.attribute(names::srcdoc)), doc_->url);
    } else if (url.valid && url.scheme != "javascript" && url.href() != "about:blank") {
        if (created) {
            // A new frame has an empty document (about:blank) until its own comes: scripts find a document in it.
            page->initialBlank_ = true;
            page->loadHtml(std::string(), Url::parse("about:blank"));
            page->initialBlank_ = false;
            page->replaceBlank_ = true;
        }
        page->load(URLRequest(url.href()), NavigationType::Other);
    } else {
        page->loadHtml(std::string(), Url::parse("about:blank"));
    }
}

void Page::dropFrames(bool all)
{
    bool dropped = false;
    for (auto it = frames_.begin(); it != frames_.end();) {
        if (all || !it->element->isConnected() || &it->element->document() != doc_.get()) {
            if (it->loading && !all)
                --pending_;
            if (mouseFrame_ == it->page.get())
                mouseFrame_ = nullptr;
            if (hoverFrame_ == it->page.get())
                hoverFrame_ = nullptr;
            if (dragFrame_ == it->page.get())
                dragFrame_ = nullptr;
            droppedFrames_.push_back(std::move(it->page));
            it = frames_.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    if (dropped && !all) {
        if (bindings_)
            bindings_->framesChanged(frames_.size());
        auto alive = alive_;
        platform_.runLoop().post([this, alive] {
            if (!*alive)
                return;
            droppedFrames_.clear();
            checkLoadComplete();  // (a frame that loaded is gone)
        });
    }
}

bool Page::nearViewport(const Element& element)
{
    Rect r;
    if (!element.box || !elementRect(element, r, true))
        return false;
    const float w = viewportWidth(), h = viewportHeight();
    return r.y < pageScrollY + 2 * h && r.y + r.h > pageScrollY - h && r.x < pageScrollX + 2 * w && r.x + r.w > pageScrollX - w;
}

void Page::startLazyFrames()
{
    std::vector<Ref<Element>> ready;
    for (auto it = lazyFrames_.begin(); it != lazyFrames_.end();) {
        if (!(*it)->isConnected() || &(*it)->document() != doc_.get()) {
            it = lazyFrames_.erase(it);
        } else if (nearViewport(**it)) {
            ready.push_back(*it);
            it = lazyFrames_.erase(it);
        } else {
            ++it;
        }
    }
    for (const Ref<Element>& e : ready)
        startFrame(*e);
}

void Page::sizeFrames()
{
    for (Frame& f : frames_)
        if (const LayoutBox* b = f.element->box)
            f.page->setViewport(b->contentWidth(), b->contentHeight());
}

void Page::frameDone()
{
    if (!parent_ || !owner_ || initialBlank_)
        return;
    Page* parent = parent_;
    Ref<Element> owner(owner_);
    if (doc_ && doc_->url.href() == "about:blank" && !loading) {
        parent->frameLoaded(*owner);
        return;
    }
    auto alive = parent->alive_;
    const std::uint64_t gen = parent->generation_;
    platform_.runLoop().post([parent, owner, alive, gen] {
        if (*alive && gen == parent->generation_ && parent->frameOf(*owner))
            parent->frameLoaded(*owner);
    });
}

void Page::frameLoaded(Element& owner)
{
    Ref<Element> keep(&owner);
    const std::uint64_t gen = generation_;
    fireSimpleEvent(owner, "load");
    if (gen != generation_)
        return;
    for (Frame& f : frames_)
        if (f.element.get() == keep.get() && f.loading) {
            f.loading = false;
            --pending_;
            checkLoadComplete();
            return;
        }
}

}  // namespace webkit
