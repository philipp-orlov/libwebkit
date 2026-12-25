// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/service_worker.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "js/bindings_internal.hpp"
#include "net/cors.hpp"
#include "net/mixed_content.hpp"
#include "net/public_suffix.hpp"
#include "page/csp.hpp"
#include "page/page.hpp"
#include "webkit/platform.hpp"

namespace webkit {

namespace {

constexpr double kIdleMs = 30000;  ///< a worker without events stops after this time

std::uint64_t newId()
{
    static std::uint64_t last = 0;
    return ++last;
}

// The text of a registration in the store: fields, each as its length, a colon and its bytes.
void put(std::string& out, std::string_view field) { out.append(std::to_string(field.size())).append(":").append(field); }

struct Fields
{
    std::string_view text;
    bool ok = true;
    std::string next()
    {
        const std::size_t colon = text.find(':');
        const std::size_t size = colon == std::string_view::npos ? 0 : std::size_t(std::strtoull(std::string(text.substr(0, colon)).c_str(), nullptr, 10));
        if (colon == std::string_view::npos || size > text.size() - colon - 1) {
            ok = false;
            return std::string();
        }
        std::string field(text.substr(colon + 1, size));
        text.remove_prefix(colon + 1 + size);
        return field;
    }
    std::size_t count() { return std::size_t(std::strtoull(next().c_str(), nullptr, 10)); }
};

void putVersion(std::string& out, const ServiceWorkerVersion& v)
{
    for (const std::string& field : {v.url, std::string(v.module ? "module" : "classic"), v.source, v.tlsVersion, v.tlsIssuer})
        put(out, field);
    put(out, std::to_string(v.csp.size()));
    for (const std::string& header : v.csp)
        put(out, header);
    put(out, std::to_string(v.imports.size()));
    for (const auto& [url, text] : v.imports)
        put(out, url), put(out, text);
}

std::shared_ptr<ServiceWorkerVersion> readVersion(Fields& in, const char* state)
{
    auto v = std::make_shared<ServiceWorkerVersion>();
    v->id = newId();
    v->state = state;
    v->url = in.next();
    v->module = in.next() == "module";
    v->source = in.next();
    v->tlsVersion = in.next();
    v->tlsIssuer = in.next();
    for (std::size_t n = in.count(); in.ok && n; --n)
        v->csp.push_back(in.next());
    for (std::size_t n = in.count(); in.ok && n; --n) {
        const std::string url = in.next();
        v->imports[url] = in.next();
    }
    return in.ok ? v : nullptr;
}

/// The rule of a secure context, for a document that has a worker.
bool canHaveWorkers(const Url& url) { return url.scheme == "https" || (url.scheme == "http" && isLoopbackHost(url.host)); }

std::string headerOf(const ResourceRequest& rq, std::string_view name)
{
    for (const auto& h : rq.headers)
        if (equalsIgnoringCase(h.first, name))
            return h.second;
    return std::string();
}

/// Call the hook of the worker's or the page's script as a task.
void callHook(Bindings::Impl& d, const std::function<std::vector<script::Value>()>& args)
{
    if (!d.serviceWorkerHook.isFunction())
        return;
    d.enter();
    d.guarded([&] { d.serviceWorkerHook.call(args()); });
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
}

}  // namespace

// ------------------------------------------------------------------------------------------ registrations ---

ServiceWorkers::ServiceWorkers(Page& top) : top_(top), loader_(top.platform_.runLoop(), top.loader_.fetcher()) {}

ServiceWorkers::~ServiceWorkers()
{
    *alive_ = false;
    events_.clear();
    for (const auto& started : started_)
        if (const Version v = started.lock())
            v->host.reset();
    stopped_.clear();
}

void ServiceWorkers::later(std::function<void()> task)
{
    top_.platform_.runLoop().post([alive = alive_, task = std::move(task)] {
        if (*alive)
            task();
    });
}

std::string ServiceWorkers::clientId(const Page& page) { return std::to_string(page.frameId_) + "-" + std::to_string(page.generation_); }

std::string ServiceWorkers::keyOf(const Page& page, const Url& url)
{
    if (page.parent_)
        return page.storageKey(url.origin());
    return (url.host.empty() ? url.origin() : registrableDomain(url.host)) + "^" + url.origin();
}

bool ServiceWorkers::scriptsAllowed(const std::string& key) const
{
    if (!top_.config_.siteScriptSettings)
        return top_.config_.javaScriptEnabled;
    // (The site of the top page: the key begins with it.)
    return top_.config_.siteScriptSettings("https://" + key.substr(0, key.find('^')) + "/").javaScript;
}

std::vector<ServiceWorkers::Registration>& ServiceWorkers::registrations(const std::string& key)
{
    std::vector<Registration>& list = registrations_[key];
    const auto& records = top_.store_->serviceWorkers(key);
    const auto stored = [&](const std::string& scope) {
        return std::find_if(records.begin(), records.end(), [&](const auto& kv) { return kv.first == scope; });
    };
    // The data of the site was deleted: its registrations go too.
    for (std::size_t i = list.size(); i-- > 0;)
        if (const Registration r = list[i]; (r->active || r->waiting) && stored(r->scope) == records.end()) {
            r->gone = true;
            list.erase(list.begin() + std::ptrdiff_t(i));
        }
    for (const auto& [scope, text] : records) {
        if (std::any_of(list.begin(), list.end(), [&, &scope = scope](const Registration& r) { return r->scope == scope; }))
            continue;
        Fields in{text};
        auto r = std::make_shared<ServiceWorkerRegistration>();
        r->id = newId();
        r->key = key;
        r->scope = scope;
        const std::string has = in.next();
        if (has.find('a') != std::string::npos)
            r->active = readVersion(in, "activated");
        if (has.find('w') != std::string::npos)
            r->waiting = readVersion(in, "installed");
        if (in.ok && (r->active || r->waiting))
            list.push_back(std::move(r));
    }
    return list;
}

void ServiceWorkers::record(const std::string& key, const std::string& name, const std::string* text)
{
    auto& records = top_.store_->serviceWorkers(key);
    auto it = std::find_if(records.begin(), records.end(), [&](const auto& kv) { return kv.first == name; });
    if (!text) {
        if (it != records.end())
            records.erase(it);
    } else if (it != records.end()) {
        it->second = *text;
    } else {
        records.emplace_back(name, *text);
    }
    top_.store_->storageChanged(StorageBackend::Area::ServiceWorkers, key, &name, text);
}

void ServiceWorkers::save(const ServiceWorkerRegistration& r)
{
    if (r.gone || (!r.active && !r.waiting)) {
        record(r.key, r.scope, nullptr);
        return;
    }
    std::string text;
    put(text, std::string(r.active ? "a" : "") + (r.waiting ? "w" : ""));
    if (r.active)
        putVersion(text, *r.active);
    if (r.waiting)
        putVersion(text, *r.waiting);
    record(r.key, r.scope, &text);
}

ServiceWorkers::Registration ServiceWorkers::match(const std::string& key, const Url& url)
{
    if (!canHaveWorkers(url) || !scriptsAllowed(key))
        return nullptr;
    const std::string href = url.withoutFragment();
    Registration best;
    for (const Registration& r : registrations(key))
        if (href.compare(0, r->scope.size(), r->scope) == 0 && (!best || r->scope.size() > best->scope.size()))
            best = r;
    return best;
}

std::vector<ServiceWorkers::Registration> ServiceWorkers::list(const std::string& key) { return registrations(key); }

ServiceWorkers::Registration ServiceWorkers::find(std::uint64_t id) const
{
    for (const auto& [key, list] : registrations_)
        for (const Registration& r : list)
            if (r->id == id)
                return r;
    return nullptr;
}

ServiceWorkerView ServiceWorkers::viewOf(const ServiceWorkerRegistration& r)
{
    ServiceWorkerView view;
    view.id = r.id;
    view.scope = r.scope;
    int i = 0;
    for (const Version& v : {r.installing, r.waiting, r.active}) {
        if (v)
            view.workers[i] = ServiceWorkerView::Worker{v->id, v->url, v->state == "parsed" ? "installing" : v->state};
        ++i;
    }
    return view;
}

std::vector<Page*> ServiceWorkers::pages(const std::string& key) const
{
    std::vector<Page*> all{&top_}, out;
    for (std::size_t i = 0; i < all.size(); ++i) {
        for (const Page::Frame& f : all[i]->frames_)
            all.push_back(f.page.get());
        if (Page* page = all[i]; page->doc_ && page->bindings_ && page->doc_->url.isHttp() && page->storageKey(page->doc_->url.origin()) == key)
            out.push_back(page);
    }
    return out;
}

bool ServiceWorkers::controls(const Registration& r) const
{
    const auto list = pages(r->key);
    return std::any_of(list.begin(), list.end(), [&](const Page* page) { return page->controller_ == r; });
}

void ServiceWorkers::tell(const Registration& r, bool found)
{
    // (The view is of this moment: a script sees each state.)
    later([this, key = r->key, r, view = viewOf(*r), found] {
        const auto say = [&](Bindings::Impl& d) {
            callHook(d, [&] { return std::vector<script::Value>{d.str("state"), d.serviceWorkerView(&view), script::Value(found)}; });
        };
        for (Page* page : pages(key))
            say(page->bindings_->impl());
        for (const Version& v : {r->installing, r->waiting, r->active})
            if (v && v->host && v->host->ready())
                say(v->host->impl());
    });
}

void ServiceWorkers::controllerChanged(Page& page)
{
    later([this, id = clientId(page), key = keyOf(page, page.doc_->url)] {
        for (Page* p : pages(key))
            if (clientId(*p) == id) {
                Bindings::Impl& d = p->bindings_->impl();
                callHook(d, [&] { return std::vector<script::Value>{d.str("controller")}; });
                return;
            }
    });
}

// ------------------------------------------------------------------------------------- install and activate ---

void ServiceWorkers::fetchScript(const std::string& key, const Url& url, const char* destination, std::function<void(ResourceResponse&&)> done)
{
    loader_.setUserAgent(top_.userAgent());
    ResourceRequest rq;
    rq.url = url;
    rq.firstParty = key.substr(0, key.find('^'));
    rq.sameOriginRedirects = true;
    if (destination[0] == 's' && destination[1] == 'e')
        rq.headers.emplace_back("Service-Worker", "script");
    rq.headers.emplace_back("Accept", "*/*");
    rq.headers.emplace_back("Sec-Fetch-Dest", destination);
    rq.headers.emplace_back("Sec-Fetch-Mode", "same-origin");
    rq.headers.emplace_back("Sec-Fetch-Site", "same-origin");
    loader_.load(std::move(rq), std::move(done));
}

namespace {

bool isScriptType(const std::string& mime) { return mime.find("javascript") != std::string::npos || mime.find("ecmascript") != std::string::npos; }

/// The error of a script that cannot be a worker; empty when it can.
std::string scriptError(const ResourceResponse& r)
{
    if (r.status == 0)
        return "TypeError: The script does not load: " + r.error;
    if (!r.ok())
        return "TypeError: A bad HTTP response code (" + std::to_string(r.status) + ") was received when fetching the script.";
    if (r.redirected)
        return "SecurityError: The script resource is behind a redirect, which is disallowed.";
    if (!isScriptType(r.mimeType))
        return "SecurityError: The script has an unsupported MIME type ('" + r.mimeType + "').";
    return std::string();
}

std::shared_ptr<ServiceWorkerVersion> versionFrom(const ResourceResponse& r, const Url& url, bool module)
{
    auto v = std::make_shared<ServiceWorkerVersion>();
    v->id = newId();
    v->url = url.href();
    v->module = module;
    v->source = decodeText(r.body, "utf-8", false);
    for (const auto& h : r.headers)
        if (equalsIgnoringCase(h.first, "content-security-policy"))
            v->csp.push_back(h.second);
    v->tlsVersion = r.tlsVersion;
    v->tlsIssuer = r.tlsIssuer;
    return v;
}

}  // namespace

void ServiceWorkers::add(Page& page, Url script, const std::string& scopeText, bool module, Reply reply)
{
    const Url document = page.doc_->url;
    const std::string key = keyOf(page, document);
    const auto refuse = [&](std::string error) { later([reply, error = std::move(error)] { reply(error, nullptr); }); };
    script.fragment.clear();
    script.hasFragment = false;
    if (!canHaveWorkers(document))
        return refuse("SecurityError: The document is not secure.");
    if (!script.valid || !script.isHttp())
        return refuse("TypeError: The URL protocol of the script is not supported.");
    Url scope = Url::parse(scopeText.empty() ? "./" : scopeText, scopeText.empty() ? &script : &document);
    if (!scope.valid || !scope.isHttp())
        return refuse("TypeError: The URL protocol of the scope is not supported.");
    if (script.origin() != document.origin() || scope.origin() != document.origin())
        return refuse("SecurityError: The origin of the script or of the scope does not match the origin of the document.");
    if (const std::string blocked = page.checkRequest(script, "worker"); !blocked.empty())
        return refuse("SecurityError: " + blocked);
    fetchScript(key, script, "serviceworker", [this, key, script, scope = scope.withoutFragment(), module, reply](ResourceResponse&& r) {
        if (const std::string error = scriptError(r); !error.empty())
            return reply(error, nullptr);
        // The widest scope: the folder of the script, or what its server allows.
        const std::string allowed = r.header("service-worker-allowed");
        const Url widest = Url::parse(allowed.empty() ? "./" : allowed, &script);
        if (!widest.valid || scope.compare(0, widest.withoutFragment().size(), widest.withoutFragment()) != 0)
            return reply("SecurityError: The path of the scope ('" + scope + "') is not under the max scope allowed ('" + widest.href() + "').", nullptr);
        auto& list = registrations(key);
        const auto it = std::find_if(list.begin(), list.end(), [&](const Registration& known) { return known->scope == scope; });
        Registration registration = it == list.end() ? nullptr : *it;
        const Version version = versionFrom(r, script, module);
        if (registration) {
            const Version newest = registration->installing ? registration->installing : registration->waiting ? registration->waiting : registration->active;
            if (newest && newest->url == version->url && newest->module == module && newest->source == version->source) {
                const ServiceWorkerView view = viewOf(*registration);
                return reply(std::string(), &view);
            }
        } else {
            registration = std::make_shared<ServiceWorkerRegistration>();
            registration->id = newId();
            registration->key = key;
            registration->scope = scope;
            list.push_back(registration);
        }
        install(registration, version, reply);
    });
}

void ServiceWorkers::install(const Registration& r, const Version& version, Reply reply)
{
    if (r->installing) {
        stop(r->installing);
        r->installing->state = "redundant";
    }
    r->installing = version;
    version->state = "parsed";
    start(r, version).whenReady([this, r, version, reply](bool ok) {
        if (r->installing != version)
            return reply("AbortError: Another registration of the scope came.", nullptr);
        const auto dropEmpty = [this, r] {
            if (r->active || r->waiting || r->installing)
                return;
            r->gone = true;
            auto& list = registrations_[r->key];
            list.erase(std::remove(list.begin(), list.end(), r), list.end());
        };
        if (!ok) {
            r->installing = nullptr;
            stop(version);
            dropEmpty();
            return reply("TypeError: ServiceWorker script evaluation failed", nullptr);
        }
        version->state = "installing";
        const ServiceWorkerView view = viewOf(*r);
        reply(std::string(), &view);
        tell(r, true);
        send(r, version, [](Bindings::Impl& d, std::uint64_t event) {
            callHook(d, [&] { return std::vector<script::Value>{d.str("install"), script::Value(double(event))}; });
        }, [this, r, version, dropEmpty](bool installed) {
            if (r->installing != version)
                return;
            r->installing = nullptr;
            if (!installed) {
                version->state = "redundant";
                stop(version);
                tell(r);
                dropEmpty();
                return;
            }
            if (r->waiting) {
                r->waiting->state = "redundant";
                stop(r->waiting);
            }
            version->state = "installed";
            r->waiting = version;
            save(*r);
            tell(r);
            activate(r);
        });
    });
}

void ServiceWorkers::activate(const Registration& r)
{
    const Version version = r->waiting;
    if (!version || r->gone || (r->active && !version->skipWaiting && controls(r)))
        return;
    const Version old = r->active;
    r->waiting = nullptr;
    r->active = version;
    version->state = "activating";
    tell(r);
    if (old) {
        old->state = "redundant";
        // (What the pages asked it before goes on for a moment.)
        stopWhenIdle(old);
        for (Page* page : pages(r->key))
            if (page->controller_ == r)
                controllerChanged(*page);
    }
    save(*r);
    send(r, version, [](Bindings::Impl& d, std::uint64_t event) {
        callHook(d, [&] { return std::vector<script::Value>{d.str("activate"), script::Value(double(event))}; });
    }, [this, r, version](bool) {
        if (version->state != "activating")
            return;
        version->state = "activated";
        tell(r);
        for (auto& waiting : std::exchange(version->whenActivated, {}))
            waiting();
    });
}

void ServiceWorkers::importsChanged(const Registration& r, const Version& version, std::function<void(bool)> done)
{
    auto left = std::make_shared<std::size_t>(version->imports.size());
    if (!*left)
        return done(false);
    auto changed = std::make_shared<bool>(false);
    for (const auto& [url, text] : version->imports) {
        ResourceRequest rq;
        rq.url = Url::parse(url);
        rq.firstParty = r->key.substr(0, r->key.find('^'));
        rq.headers.emplace_back("Accept", "*/*");
        loader_.load(std::move(rq), [left, changed, text = text, done](ResourceResponse&& a) {
            if (a.ok() && decodeText(a.body, a.charset, false) != text)
                *changed = true;
            if (--*left == 0)
                done(*changed);
        });
    }
}

void ServiceWorkers::update(std::uint64_t id, Reply reply)
{
    const Registration r = find(id);
    const Version newest = !r ? nullptr : r->installing ? r->installing : r->waiting ? r->waiting : r->active;
    if (!newest) {
        later([reply] { reply("InvalidStateError: The registration has no worker.", nullptr); });
        return;
    }
    const Url url = Url::parse(newest->url);
    fetchScript(r->key, url, "serviceworker", [this, r, newest, url, reply](ResourceResponse&& response) {
        if (const std::string error = scriptError(response); !error.empty())
            return reply(error, nullptr);
        const Version version = versionFrom(response, url, newest->module);
        const auto same = [r, reply] {
            const ServiceWorkerView view = viewOf(*r);
            reply(std::string(), &view);
        };
        if (r->gone || (r->installing && r->installing != newest))
            return same();
        if (version->source != newest->source)
            return install(r, version, reply);
        importsChanged(r, newest, [this, r, version, reply, same](bool changed) {
            if (changed && !r->gone && !r->installing)
                install(r, version, reply);
            else
                same();
        });
    });
}

void ServiceWorkers::softUpdate(const Registration& r)
{
    if (r->updating || r->gone)
        return;
    r->updating = true;
    top_.platform_.runLoop().addTimer(1000, [this, alive = alive_, r] {
        if (*alive)
            update(r->id, [r](const std::string&, const ServiceWorkerView*) { r->updating = false; });
    });
}

bool ServiceWorkers::remove(std::uint64_t id)
{
    const Registration r = find(id);
    if (!r)
        return false;
    r->gone = true;
    save(*r);
    auto& list = registrations_[r->key];
    list.erase(std::remove(list.begin(), list.end(), r), list.end());
    if (!controls(r))
        for (const Version& v : {r->installing, r->waiting, r->active})
            if (v)
                stopWhenIdle(v);
    return true;
}

// ------------------------------------------------------------------------------------------------- events ---

ServiceWorkerHost& ServiceWorkers::start(const Registration& r, const Version& version)
{
    if (!version->host) {
        started_.erase(std::remove_if(started_.begin(), started_.end(), [&](const auto& w) { const Version v = w.lock(); return !v || v == version; }), started_.end());
        started_.push_back(version);
        version->host = std::make_unique<ServiceWorkerHost>(*this, r, version);
    }
    return *version->host;
}

void ServiceWorkers::send(const Registration& r, const Version& version, Send call, std::function<void(bool)> finished,
                          std::shared_ptr<ResourceRequest> request, Answer answer)
{
    const std::uint64_t id = newId();
    events_[id] = Event{version, std::move(finished), std::move(request), std::move(answer)};
    ServiceWorkerHost& host = start(r, version);
    host.lastEvent = monotonicMilliseconds();
    host.whenReady([this, id, version, call = std::move(call)](bool ok) {
        if (!events_.count(id))
            return;
        if (ok)
            call(version->host->impl(), id);
        else
            done(id, false);
    });
}

void ServiceWorkers::done(std::uint64_t id, bool ok)
{
    const auto it = events_.find(id);
    if (it == events_.end())
        return;
    Event event = std::move(it->second);
    events_.erase(it);
    // (In a task of its own: the worker's script calls this.)
    later([this, event = std::move(event), ok] {
        if (event.answer)
            event.answer(nullptr);
        if (event.finished)
            event.finished(ok);
        stopWhenIdle(event.version);
    });
}

void ServiceWorkers::stop(const Version& version)
{
    std::vector<std::uint64_t> open;
    for (const auto& [id, event] : events_)
        if (event.version == version)
            open.push_back(id);
    for (const std::uint64_t id : open)
        done(id, false);
    if (version->host)
        stopped_.push_back(std::move(version->host));
    later([this] { stopped_.clear(); });
}

void ServiceWorkers::stopWhenIdle(const Version& version)
{
    if (!version->host)
        return;
    version->host->lastEvent = monotonicMilliseconds();
    top_.platform_.runLoop().addTimer(kIdleMs + 10, [this, alive = alive_, version] {
        if (!*alive || !version->host || monotonicMilliseconds() - version->host->lastEvent < kIdleMs)
            return;
        for (const auto& [id, event] : events_)
            if (event.version == version)
                return;
        stop(version);
    });
}

bool ServiceWorkers::intercept(Page& page, const std::shared_ptr<ResourceRequest>& rq, Answer answer)
{
    const bool navigation = headerOf(*rq, "sec-fetch-mode") == "navigate";
    Registration r = navigation ? match(keyOf(page, rq->url), rq->url) : page.controller_;
    if (!r)
        return false;
    if (navigation)
        activate(r);  // (a version that waited for the pages to go)
    const Version version = r->active;
    if (!version)
        return false;
    const std::string client = navigation ? std::string() : clientId(page);
    const std::string next = navigation ? std::to_string(page.frameId_) + "-" + std::to_string(page.generation_ + 1) : std::string();
    auto take = [this, page = &page, alive = page.alive_, rq, navigation, answer](ResourceResponse* response) {
        if (!*alive)
            return;
        if (response && response->status >= 300 && response->status < 400 && !response->header("location").empty()) {
            // A redirect that the worker made: the request goes to its target.
            const Url target = Url::parse(response->header("location"), &rq->url);
            if (target.valid && target.isHttp()) {
                rq->url = target;
                rq->method = "GET";
                rq->body.clear();
                if (navigation && intercept(*page, rq, answer))
                    return;
                return answer(nullptr);
            }
        }
        answer(response);
    };
    auto call = [rq, navigation, client, next](Bindings::Impl& d, std::uint64_t event) {
        callHook(d, [&] {
            script::Value headers = d.ctx.array();
            for (const auto& h : rq->headers)
                if (!cors::isForbiddenRequestHeader(h.first)) {
                    headers.push(d.str(asciiLower(h.first)));
                    headers.push(d.str(h.second));
                }
            script::Value body = script::Value::null();
            if (!rq->body.empty()) {
                body = d.ctx.newUint8ArrayUncleared(rq->body.size());
                std::memcpy(body.bytes().data, rq->body.data(), rq->body.size());
            }
            // (An image with crossorigin has an Origin; a module script names no mode.)
            std::string mode = headerOf(*rq, "sec-fetch-mode");
            if (mode.empty() || (mode == "no-cors" && !headerOf(*rq, "origin").empty()))
                mode = "cors";
            std::string destination = headerOf(*rq, "sec-fetch-dest");
            if (destination.empty())
                destination = "script";
            else if (destination == "empty")
                destination.clear();
            return std::vector<script::Value>{d.str("fetch"), script::Value(double(event)), d.str(rq->method), d.str(rq->url.withoutFragment()), headers, body,
                                              d.str(mode), d.str(destination), script::Value(rq->credentials), d.str(rq->referrer), d.str(client), d.str(next)};
        });
    };
    if (version->state == "activated")
        send(r, version, std::move(call), nullptr, rq, std::move(take));
    else  // (the events of a page wait for the activate event)
        version->whenActivated.push_back([this, r, version, call, rq, take] { send(r, version, call, nullptr, rq, take); });
    return true;
}

void ServiceWorkers::respond(std::uint64_t id, ResourceResponse* response)
{
    const auto it = events_.find(id);
    if (it == events_.end() || !it->second.answer)
        return;
    const Answer answer = std::exchange(it->second.answer, nullptr);
    if (!response) {
        later([answer] { answer(nullptr); });
        return;
    }
    const ResourceRequest& rq = *it->second.request;
    const bool navigation = headerOf(rq, "sec-fetch-mode") == "navigate";
    // The address of a document is the one that was asked for, or that of a redirect in its origin.
    if (!response->url.valid || (navigation && (!response->redirected || response->url.origin() != rq.url.origin())))
        response->url = rq.url;
    response->referrer = rq.referrer;
    response->tlsVersion = it->second.version->tlsVersion;
    response->tlsIssuer = it->second.version->tlsIssuer;
    auto kept = std::make_shared<ResourceResponse>(std::move(*response));
    later([answer, kept] { answer(kept.get()); });
}

bool ServiceWorkers::takesPieces(std::uint64_t id) const
{
#if WEBKIT_WITH_EVENT_STREAMS
    const auto it = events_.find(id);
    return it != events_.end() && it->second.request && it->second.request->onBody;
#else
    (void)id;
    return false;
#endif
}

void ServiceWorkers::piece(std::uint64_t id, std::string bytes, bool end, const std::string& error)
{
#if WEBKIT_WITH_EVENT_STREAMS
    const auto it = events_.find(id);
    if (it == events_.end() || !it->second.request || !it->second.request->onBody)
        return;
    later([rq = it->second.request, bytes = std::move(bytes), end, error]() mutable { rq->onBody(std::move(bytes), end, error); });
#else
    (void)id, (void)bytes, (void)end, (void)error;
#endif
}

void ServiceWorkers::post(std::uint64_t worker, std::shared_ptr<Message> message, const ServiceWorkerClient& from)
{
    const auto deliver = [&](const Registration& r) {
        for (const Version& v : {r->installing, r->waiting, r->active})
            if (v && v->id == worker) {
                send(r, v, [message, from](Bindings::Impl& d, std::uint64_t event) {
                    callHook(d, [&] {
                        return std::vector<script::Value>{d.str("message"), script::Value(double(event)), d.str(message->json), buffersIn(d.ctx, *message),
                                                          d.serviceWorkerClient(from)};
                    });
                }, nullptr);
                return true;
            }
        return false;
    };
    for (const auto& [key, list] : registrations_)
        for (const Registration& r : std::vector<Registration>(list))
            if (deliver(r))
                return;
    // (A registration that is gone still controls its pages.)
    std::vector<Page*> all{&top_};
    for (std::size_t i = 0; i < all.size(); ++i) {
        for (const Page::Frame& f : all[i]->frames_)
            all.push_back(f.page.get());
        if (const Registration r = all[i]->controller_; r && deliver(r))
            return;
    }
}

#if WEBKIT_WITH_NOTIFICATIONS
// ------------------------------------------------------------------------------------------- notifications ---

std::shared_ptr<Notifications> ServiceWorkerHost::notifications() { return owner.top().config_.notifications; }

void ServiceWorkers::showNotice(std::uint64_t registration, const std::string& body, const std::string& tag, Notice notice, std::function<void(bool)> shown)
{
    const Registration r = find(registration);
    const std::shared_ptr<Notifications>& n = top_.config_.notifications;
    if (!r || !r->active || !n) {
        later([shown = std::move(shown)] { shown(false); });
        return;
    }
    // (Far from the numbers of the bindings, which count from 1.)
    static std::uint64_t last = std::uint64_t(1) << 40;
    const std::uint64_t id = ++last;
    const Notifications::Notice out{r->key.substr(r->key.find('^') + 1), notice.title, body, tag};
    notices_[id] = std::move(notice);
    n->show(id, out, [this, alive = alive_, &loop = top_.platform_.runLoop(), id, shown = std::move(shown)](const std::string& what) {
        loop.post([this, alive, id, shown, what] {
            if (!*alive)
                return;
            if (what == "show" || what == "error")
                shown(what == "show");
            if (what == "error")
                notices_.erase(id);
            else if (what != "show")
                noticeEvent(id, what);
        });
    });
}

void ServiceWorkers::closeNotice(std::uint64_t id)
{
    if (notices_.erase(id) && top_.config_.notifications)
        top_.config_.notifications->close(id);  // (the script closed it: no event)
}

void ServiceWorkers::noticeEvent(std::uint64_t id, const std::string& what)
{
    const auto it = notices_.find(id);
    if (it == notices_.end())
        return;
    const Notice notice = it->second;
    if (what == "close")
        notices_.erase(it);
    if (what == "click")
        noticeClick_ = monotonicMilliseconds();
    const Registration r = find(notice.registration);
    if (!r || !r->active)
        return;
    send(r, r->active, [id, what, notice](Bindings::Impl& d, std::uint64_t event) {
        callHook(d, [&] {
            return std::vector<script::Value>{d.str("notice"), script::Value(double(event)), d.str("notification" + what), script::Value(double(id)), d.str(notice.title),
                                              d.str(notice.options)};
        });
    }, nullptr);
}

bool ServiceWorkers::openWindow(const Url& url)
{
    if (monotonicMilliseconds() - noticeClick_ > 5000)
        return false;
    noticeClick_ = -1e9;
    const bool before = std::exchange(top_.userGesture_, true);
    const bool opened = top_.openWindow(url, "_blank");
    top_.userGesture_ = before;
    return opened;
}
#endif

// ---------------------------------------------------------------------------------------- what a worker asks ---

void ServiceWorkers::skipWaiting(ServiceWorkerHost& host)
{
    const Registration r = host.registration.lock();
    const Version v = host.version.lock();
    if (!r || !v)
        return;
    v->skipWaiting = true;
    if (r->waiting == v)
        later([this, r] { activate(r); });
}

bool ServiceWorkers::claim(ServiceWorkerHost& host)
{
    const Registration r = host.registration.lock();
    if (!r || r->active != host.version.lock())
        return false;
    for (Page* page : pages(r->key))
        if (page->controller_ != r && match(r->key, page->doc_->url) == r) {
            page->controller_ = r;
            controllerChanged(*page);
        }
    return true;
}

std::vector<ServiceWorkerClient> ServiceWorkers::clients(ServiceWorkerHost& host, bool uncontrolled)
{
    std::vector<ServiceWorkerClient> out;
    const Registration r = host.registration.lock();
    if (r)
        for (Page* page : pages(r->key))
            if (uncontrolled || page->controller_ == r)
                out.push_back(page->serviceWorkerClient());
    return out;
}

void ServiceWorkers::postToClient(ServiceWorkerHost& host, const std::string& client, std::shared_ptr<Message> message)
{
    const Registration r = host.registration.lock();
    const Version v = host.version.lock();
    if (!r || !v)
        return;
    later([this, key = r->key, client, message, id = v->id, url = v->url, state = v->state] {
        for (Page* page : pages(key))
            if (clientId(*page) == client) {
                Bindings::Impl& d = page->bindings_->impl();
                callHook(d, [&] {
                    return std::vector<script::Value>{d.str("message"), d.str(message->json), buffersIn(d.ctx, *message),
                                                      d.serviceWorkerView(ServiceWorkerView::Worker{id, url, state})};
                });
                return;
            }
    });
}

bool ServiceWorkers::navigateClient(ServiceWorkerHost& host, const std::string& client, const Url& url)
{
    const Registration r = host.registration.lock();
    if (!r || url.origin() != Url::parse(r->scope).origin())
        return false;
    for (Page* page : pages(r->key))
        if (clientId(*page) == client && page->controller_ == r) {
            page->navigate(url, false);
            return true;
        }
    return false;
}

// ------------------------------------------------------------------------------------------ a running worker ---

struct ServiceWorkerHost::Policy
{
    csp::PolicyList list;
};

ServiceWorkerHost::ServiceWorkerHost(ServiceWorkers& owner, const ServiceWorkers::Registration& r, const ServiceWorkers::Version& v)
    : owner(owner), registration(r), version(v), lastEvent(monotonicMilliseconds()),
      loader_(owner.top_.platform_.runLoop(), owner.top_.loader_.fetcher()), firstParty_(r->key.substr(0, r->key.find('^'))), key_(r->key),
      policy_(std::make_unique<Policy>())
{
    doc_->url = Url::parse(v->url);
    for (const std::string& header : v->csp)
        policy_->list.add(header);
    loader_.setUserAgent(userAgent());
    // The modules that the script imports come from the registration; the first time, from the network.
    loader_.setIntercept([this, alive = alive_](const std::shared_ptr<ResourceRequest>& rq, std::function<void(ResourceResponse*)> answer) {
        const auto v = this->version.lock();
        if (!rq->moduleScript || !v)
            return false;
        const std::string url = rq->url.href();
        if (const auto it = v->imports.find(url); it != v->imports.end()) {
            platform().runLoop().post([answer, text = it->second, at = rq->url] {
                ResourceResponse r;
                r.status = 200;
                r.url = at;
                r.mimeType = "text/javascript";
                r.charset = "utf-8";
                r.body = text;
                answer(&r);
            });
            return true;
        }
        ResourceRequest network = *rq;
        network.skipServiceWorker = true;
        loader_.load(std::move(network), [answer, v, url](ResourceResponse&& r) {
            if (r.ok())
                v->imports[url] = decodeText(r.body, r.charset, false);
            answer(&r);
        });
        return true;
    });
    platform().runLoop().post([this, alive = alive_] {
        if (*alive)
            run();
    });
}

ServiceWorkerHost::~ServiceWorkerHost()
{
    *alive_ = false;
    loader_.cancelAll(0);
    bindings_.reset();
}

void ServiceWorkerHost::run()
{
    const auto v = version.lock();
    if (!v)
        return;
    bindings_ = std::make_unique<Bindings>(*this, std::vector<std::string>());
    Bindings::Impl& d = bindings_->impl();
    d.guarded([&] { d.global.get("__setUpWorker").call({d.str(""), d.str("ServiceWorkerGlobalScope")}); });
    callHook(d, [&] { return std::vector<script::Value>{d.str("setup")}; });
    if (v->module) {
        bindings_->runModule(v->source, doc_->url, [this, alive = alive_] {
            if (*alive)
                finishStart();
        });
    } else {
        bindings_->runScript(v->source, v->url);
        finishStart();
    }
}

void ServiceWorkerHost::finishStart()
{
    ready_ = true;
    for (auto& f : std::exchange(waiting_, {}))
        whenReady(std::move(f));
}

void ServiceWorkerHost::whenReady(std::function<void(bool)> f)
{
    if (!ready_) {
        waiting_.push_back(std::move(f));
        return;
    }
    platform().runLoop().post([this, alive = alive_, f = std::move(f)] {
        if (*alive)
            f(!failed_);
    });
}

std::optional<std::string> ServiceWorkerHost::importScript(Url url)
{
    const auto v = version.lock();
    if (!v)
        return std::nullopt;
    if (const auto it = v->imports.find(url.href()); it != v->imports.end())
        return it->second;
    if (v->state != "parsed" && v->state != "installing")
        return std::nullopt;  // (a script that was not there at the installation)
    ResourceRequest rq;
    const std::string asked = url.href();
    rq.url = std::move(url);
    rq.blocked = checkRequest(rq.url, "script");
    rq.firstParty = firstParty_;
    rq.referrer = doc_->url.href();
    const ResourceResponse r = loader_.loadNow(std::move(rq));
    if (!r.ok())
        return std::nullopt;
    return v->imports[asked] = decodeText(r.body, r.charset, false);
}

platform::Platform& ServiceWorkerHost::platform() { return owner.top_.platform_; }
CookieJar& ServiceWorkerHost::cookies() { return owner.top_.cookies(); }
bool ServiceWorkerHost::strictFingerprintProtection() { return owner.top_.strictFingerprintProtection(); }
bool ServiceWorkerHost::jitAllowed()
{
    const auto& config = owner.top_.config_;
    return config.siteScriptSettings ? config.siteScriptSettings("https://" + firstParty_ + "/").jit : config.jitEnabled;
}
bool ServiceWorkerHost::webAssemblyAllowed()
{
    const auto& config = owner.top_.config_;
    return config.siteScriptSettings ? config.siteScriptSettings("https://" + firstParty_ + "/").webAssembly : config.webAssemblyEnabled;
}
const css::MediaEnvironment& ServiceWorkerHost::media() { return owner.top_.media(); }
std::string ServiceWorkerHost::userAgent() { return owner.top_.userAgent(); }
bool ServiceWorkerHost::runtimeCodeAllowed() { return policy_->list.allowsEval(); }

std::vector<std::pair<std::string, std::string>>& ServiceWorkerHost::databases(const std::string&) { return owner.top_.store_->indexedDatabases(key_); }

std::vector<std::pair<std::string, std::string>>& ServiceWorkerHost::caches(const std::string&) { return owner.top_.store_->caches(key_); }

void ServiceWorkerHost::cacheChanged(const std::string&, const std::string& name, const std::string* value)
{
    owner.top_.store_->storageChanged(StorageBackend::Area::Caches, key_, &name, value);
}

void ServiceWorkerHost::storageChanged(const std::string&, bool databases, const std::string* name, const std::string* value)
{
    if (databases)
        owner.top_.store_->storageChanged(StorageBackend::Area::IndexedDB, key_, name, value);
}

void ServiceWorkerHost::consoleMessage(ConsoleLevel level, std::string_view text) { owner.top_.consoleMessage(level, text); }

std::string ServiceWorkerHost::checkRequest(Url& url, const char* destination)
{
    const bool script = std::string_view(destination) == "script";
    if (const std::string refused = policy_->list.checkUrl(script ? "script-src" : "connect-src", url, doc_->url, {}, true); !refused.empty())
        return "Refused to load " + url.href() + ": it violates the Content-Security-Policy directive \"" + refused + "\"";
    if (mixedContentFor(doc_->url, url, destination) == MixedContent::Block)
        return "Mixed Content: blocked " + url.href();
    return std::string();
}

}  // namespace webkit
