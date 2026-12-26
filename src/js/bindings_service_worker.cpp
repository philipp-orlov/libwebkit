// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The natives of service_worker.js (WEBKIT_WITH_SERVICE_WORKERS): the caches of an origin, the registrations for a page,
// and what a service worker asks. The workers are in page/service_worker.cpp.
//
// The caches are records of the data store (StorageBackend::Area::Caches): one for each cache, and one for each response: 'n' or 'o' (opaque: no script reads it), the metadata as one line of
// JSON, and the body in base64.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

#include "js/bindings_internal.hpp"
#include "net/loader.hpp"
#include "page/page.hpp"
#include "page/service_worker.hpp"

namespace webkit {

extern const char kServiceWorkerScript[];
extern const std::size_t kServiceWorkerScriptSize;

namespace {

const std::string kCacheRecord = "c";
const std::string kEntryRecord = "e";
constexpr char kMark = '\x01';  ///< between the name of the cache and the number of the response
constexpr std::size_t kCacheLimit = std::size_t(100) << 20;  ///< the text of the caches of one origin

const char kOpaqueKey = 0;
void finalizeOpaque(void* data) { delete static_cast<std::shared_ptr<ResourceResponse>*>(data); }

std::string encode(std::string_view in)
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < in.size(); i += 3) {
        std::uint32_t n = 0;
        for (std::size_t k = 0; k < 3; ++k)
            n = n << 8 | (i + k < in.size() ? std::uint8_t(in[i + k]) : 0);
        for (int k = 0; k < 4; ++k)
            out += std::size_t(k) <= in.size() - i ? digits[n >> (18 - 6 * k) & 63] : '=';
    }
    return out;
}

std::string decode(std::string_view in)
{
    static const auto values = [] {
        std::array<std::uint8_t, 256> t{};
        int i = 0;
        for (const char ch : std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"))
            t[std::uint8_t(ch)] = std::uint8_t(i++);
        return t;
    }();
    std::string out;
    out.reserve(in.size() / 4 * 3);
    for (std::size_t i = 0; i + 4 <= in.size(); i += 4) {
        const std::uint32_t n = std::uint32_t(values[std::uint8_t(in[i])]) << 18 | std::uint32_t(values[std::uint8_t(in[i + 1])]) << 12 |
                                std::uint32_t(values[std::uint8_t(in[i + 2])]) << 6 | values[std::uint8_t(in[i + 3])];
        out += char(n >> 16);
        if (in[i + 2] != '=')
            out += char(n >> 8);
        if (in[i + 3] != '=')
            out += char(n);
    }
    return out;
}

/// The name of the cache of an entry record.
std::string_view cacheOf(std::string_view record)
{
    return record.substr(kEntryRecord.size(), record.rfind(kMark) - kEntryRecord.size());
}

bool isEntry(const std::string& record) { return record.compare(0, kEntryRecord.size(), kEntryRecord) == 0; }

}  // namespace

std::optional<std::string> importForServiceWorker(ServiceWorkerHost& worker, const std::string& url) { return worker.importScript(Url::parse(url)); }

script::Value Bindings::Impl::opaqueResponse(std::shared_ptr<ResourceResponse> response)
{
    auto* data = new std::shared_ptr<ResourceResponse>(std::move(response));
    return ctx.native(&kOpaqueKey, data, finalizeOpaque, data);
}

script::Value Bindings::Impl::serviceWorkerView(const ServiceWorkerView::Worker& w)
{
    Value out = ctx.array();
    out.push(Value(double(w.id)));
    out.push(str(w.url));
    out.push(str(w.state));
    return out;
}

script::Value Bindings::Impl::serviceWorkerView(const ServiceWorkerView* view)
{
    if (!view)
        return Value::null();
    Value out = ctx.array();
    out.push(Value(double(view->id)));
    out.push(str(view->scope));
    for (const auto& w : view->workers)
        out.push(w ? serviceWorkerView(*w) : Value::null());
    return out;
}

script::Value Bindings::Impl::serviceWorkerClient(const ServiceWorkerClient& client)
{
    Value out = ctx.array();
    out.push(str(client.id));
    out.push(str(client.url));
    out.push(Value(client.top));
    out.push(Value(client.visible));
    out.push(Value(client.focused));
    return out;
}

void Bindings::Impl::nativesOfServiceWorkers()
{
    const Url& url = originUrl();
    const std::string origin = url.origin();
    if (origin == "null" || !url.isHttp() || !global.get("isSecureContext").toBool())
        return;
    Value native = ctx.object();

    // The caches.
    using Records = std::vector<std::pair<std::string, std::string>>;
    const auto records = [this, origin]() -> Records& { return host.caches(origin); };
    const auto findRecord = [](Records& r, const std::string& name) {
        return std::find_if(r.begin(), r.end(), [&](const auto& kv) { return kv.first == name; });
    };
    const auto drop = [this, origin](Records& r, Records::iterator it) {
        const std::string name = it->first;
        r.erase(it);
        host.cacheChanged(origin, name, nullptr);
    };
    const auto add = [this, origin, records](const std::string& name, std::string text) {
        records().emplace_back(name, text);
        host.cacheChanged(origin, name, &text);
    };
    method(native, "cacheNames", [this, records](CallInfo&) {
        Value out = ctx.array();
        for (const auto& kv : records())
            if (kv.first.compare(0, kCacheRecord.size(), kCacheRecord) == 0)
                out.push(str(std::string_view(kv.first).substr(kCacheRecord.size())));
        return out;
    });
    method(native, "openCache", [records, findRecord, add](CallInfo& c) {
        const std::string name = kCacheRecord + c.arg(0).toString();
        if (findRecord(records(), name) == records().end())
            add(name, "-");
        return Value::undefined();
    }, 1);
    method(native, "deleteCache", [records, findRecord, drop](CallInfo& c) {
        Records& r = records();
        const std::string cache = c.arg(0).toString();
        const auto it = findRecord(r, kCacheRecord + cache);
        if (it == r.end())
            return Value(false);
        drop(r, it);
        for (std::size_t i = r.size(); i-- > 0;)
            if (isEntry(r[i].first) && cacheOf(r[i].first) == cache)
                drop(r, r.begin() + std::ptrdiff_t(i));
        return Value(true);
    }, 1);
    // [record, metadata, ...] of the responses, the first one first.
    method(native, "entries", [this, records](CallInfo& c) {
        const std::string cache = c.arg(0).toString();
        Value out = ctx.array();
        for (const auto& kv : records())
            if (isEntry(kv.first) && cacheOf(kv.first) == cache) {
                out.push(str(kv.first));
                out.push(str(std::string_view(kv.second).substr(1, kv.second.find('\n') - 1)));
            }
        return out;
    }, 1);
    method(native, "body", [this, records, findRecord](CallInfo& c) {
        Records& r = records();
        const auto it = findRecord(r, c.arg(0).toString());
        if (it == r.end() || !isEntry(it->first))
            return Value::null();
        std::string_view text = it->second;
        const bool opaque = text[0] == 'o';
        text.remove_prefix(text.find('\n') + 1);
        if (opaque) {
            // Its own first line: the status and the content type.
            FetchResponse f;
            const std::string head(text.substr(0, text.find('\n')));
            f.status = std::atoi(head.c_str());
            f.url = c.arg(1).toString();
            if (const std::size_t space = head.find(' '); space != std::string::npos)
                f.headers.emplace_back("content-type", head.substr(space + 1));
            f.body = decode(text.substr(text.find('\n') + 1));
            return opaqueResponse(std::make_shared<ResourceResponse>(responseFromFetch(std::move(f))));
        }
        const std::string bytes = decode(text);
        Value out = ctx.newUint8ArrayUncleared(bytes.size());
        if (!bytes.empty())
            std::memcpy(out.bytes().data, bytes.data(), bytes.size());
        return out;
    }, 2);
    // (cache, metadata, bytes or an opaque response). False: no room.
    method(native, "put", [records, findRecord, add](CallInfo& c) {
        const std::string cache = c.arg(0).toString();
        std::string text;
        if (auto* opaque = static_cast<std::shared_ptr<ResourceResponse>*>(c.arg(2).nativeHandle(&kOpaqueKey)))
            text = "o" + c.arg(1).toString() + "\n" + std::to_string((*opaque)->status) + " " + (*opaque)->header("content-type") + "\n" + encode((*opaque)->body);
        else if (const Value::Bytes b = c.arg(2).bytes(); true)
            text = "n" + c.arg(1).toString() + "\n" + encode(std::string_view(reinterpret_cast<const char*>(b.data), b.size));
        Records& r = records();
        std::size_t total = text.size();
        for (const auto& kv : r)
            if (isEntry(kv.first))
                total += kv.second.size();
        if (total > kCacheLimit)
            return Value(false);
        if (findRecord(r, kCacheRecord + cache) == r.end())
            return Value(true);  // (the cache was deleted: the entry goes with it)
        // (The time makes the name one of its own, also beside a worker of another process.)
        static std::uint64_t last = 0;
        add(kEntryRecord + cache + kMark + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-" + std::to_string(++last), std::move(text));
        return Value(true);
    }, 3);
    method(native, "drop", [records, findRecord, drop](CallInfo& c) {
        Records& r = records();
        if (const auto it = findRecord(r, c.arg(0).toString()); it != r.end() && isEntry(it->first))
            drop(r, it);
        return Value::undefined();
    }, 1);

    ServiceWorkers* workers = host.serviceWorkers();
    ServiceWorkerHost* self = host.serviceWorker();
    if (workers && (self || !host.isWorker())) {
        Page* page = self ? nullptr : static_cast<Page*>(&host);
        // The key of the storage of this origin.
        const auto key = [page, self] { return self ? self->registration.lock() ? self->registration.lock()->key : std::string() : ServiceWorkers::keyOf(*page, page->document().url); };
        // reply(error, view): the function goes with these bindings, and the reply, which can outlive them, has its number.
        const auto replyTo = [this](const Value& function) {
            const std::uint64_t id = ++lastWorkerReply;
            workerReplies[id] = function;
            return [this, alive = alive, id](const std::string& error, const ServiceWorkerView* view) {
                if (!*alive)
                    return;
                const auto it = workerReplies.find(id);
                if (it == workerReplies.end())
                    return;
                const Value fn = std::move(it->second);
                workerReplies.erase(it);
                enter();
                guarded([&] { fn.call({error.empty() ? Value::null() : str(error), serviceWorkerView(view)}); });
                leave();
                if (scriptDepth == 0)
                    microtaskCheckpoint();
            };
        };
        method(native, "setHook", [this](CallInfo& c) {
            serviceWorkerHook = c.arg(0);
            return Value::undefined();
        }, 1);
        method(native, "match", [this, workers, key](CallInfo& c) {
            const auto r = workers->match(key(), Url::parse(c.arg(0).toString()));
            const ServiceWorkerView view = r ? ServiceWorkers::viewOf(*r) : ServiceWorkerView();
            return serviceWorkerView(r ? &view : nullptr);
        }, 1);
        method(native, "list", [this, workers, key](CallInfo&) {
            Value out = ctx.array();
            for (const auto& r : workers->list(key())) {
                const ServiceWorkerView view = ServiceWorkers::viewOf(*r);
                out.push(serviceWorkerView(&view));
            }
            return out;
        });
        method(native, "update", [workers, replyTo](CallInfo& c) {
            workers->update(std::uint64_t(c.arg(0).toDouble()), replyTo(c.arg(1)));
            return Value::undefined();
        }, 2);
        method(native, "unregister", [workers](CallInfo& c) { return Value(workers->remove(std::uint64_t(c.arg(0).toDouble()))); }, 1);
        method(native, "post", [workers, page](CallInfo& c) {
            workers->post(std::uint64_t(c.arg(0).toDouble()), takeMessage(c, 1), page ? page->serviceWorkerClient() : ServiceWorkerClient());
            return Value::undefined();
        }, 4);
#if WEBKIT_WITH_NOTIFICATIONS
        // showNotice(registration, title, body, tag, options, done(ok))
        method(native, "showNotice", [this, workers](CallInfo& c) {
            const auto call = serviceCaller(newServiceCall(c.arg(5)));
            const auto done = [call](bool ok) { call([ok] { return std::vector<Value>{Value(ok)}; }, true); };
            workers->showNotice(std::uint64_t(c.arg(0).toDouble()), c.arg(2).toString(), c.arg(3).toString(),
                                {std::uint64_t(c.arg(0).toDouble()), c.arg(1).toString(), c.arg(4).toString()}, done);
            return Value::undefined();
        }, 6);
        // [id, title, options, ...]
        method(native, "notices", [this, workers](CallInfo& c) {
            Value out = ctx.array();
            for (const auto& [id, n] : workers->notices())
                if (n.registration == std::uint64_t(c.arg(0).toDouble())) {
                    out.push(Value(double(id)));
                    out.push(str(n.title));
                    out.push(str(n.options));
                }
            return out;
        }, 1);
        method(native, "closeNotice", [workers](CallInfo& c) {
            workers->closeNotice(std::uint64_t(c.arg(0).toDouble()));
            return Value::undefined();
        }, 1);
        if (self)
            method(native, "openWindow", [workers](CallInfo& c) { return Value(workers->openWindow(Url::parse(c.arg(0).toString()))); }, 1);
#endif
        if (page) {
            method(native, "register", [this, workers, page, replyTo](CallInfo& c) {
                workers->add(*page, host.document().completeUrl(c.arg(0).toString()), c.arg(1).isNullish() ? std::string() : c.arg(1).toString(), c.arg(2).toBool(),
                             replyTo(c.arg(3)));
                return Value::undefined();
            }, 4);
            method(native, "controller", [this, page](CallInfo&) {
                const auto& r = page->serviceWorkerController();
                return r && r->active ? serviceWorkerView(ServiceWorkerView::Worker{r->active->id, r->active->url, r->active->state}) : Value::null();
            });
        }
    }
    if (workers && self) {
        const auto event = [](CallInfo& c) { return std::uint64_t(c.arg(0).toDouble()); };
        method(native, "self", [this, self](CallInfo&) {
            const auto r = self->registration.lock();
            const ServiceWorkerView view = r ? ServiceWorkers::viewOf(*r) : ServiceWorkerView();
            return serviceWorkerView(r ? &view : nullptr);
        });
        method(native, "selfId", [self](CallInfo&) {
            const auto v = self->version.lock();
            return Value(v ? double(v->id) : 0.0);
        });
        method(native, "skipWaiting", [workers, self](CallInfo&) {
            workers->skipWaiting(*self);
            return Value::undefined();
        });
        method(native, "claim", [workers, self](CallInfo&) {
            return Value(workers->claim(*self));
        });
        method(native, "clients", [this, workers, self](CallInfo& c) {
            Value out = ctx.array();
            for (const ServiceWorkerClient& client : workers->clients(*self, c.arg(0).toBool()))
                out.push(serviceWorkerClient(client));
            return out;
        }, 1);
        method(native, "toClient", [workers, self](CallInfo& c) {
            workers->postToClient(*self, c.arg(0).toString(), takeMessage(c, 1));
            return Value::undefined();
        }, 4);
        method(native, "navigate", [workers, self](CallInfo& c) {
            return Value(workers->navigateClient(*self, c.arg(0).toString(), Url::parse(c.arg(1).toString())));
        }, 2);
        method(native, "done", [workers, event](CallInfo& c) {
            workers->done(event(c), c.arg(1).toBool());
            return Value::undefined();
        }, 2);
        method(native, "decline", [workers, event](CallInfo& c) {
            workers->respond(event(c), nullptr);
            return Value::undefined();
        }, 1);
        method(native, "takesPieces", [workers, event](CallInfo& c) { return Value(workers->takesPieces(event(c))); }, 1);
        // (event, status, statusText, [name, value, ...], url, redirected, bytes, streamed); the status 0: a network error.
        method(native, "respond", [workers, event](CallInfo& c) {
            FetchResponse f;
            f.status = c.arg(1).toInt();
            f.statusText = c.arg(2).toString();
            const Value headers = c.arg(3);
            for (std::uint32_t i = 0, n = headers.length(); i + 1 < n; i += 2)
                f.headers.emplace_back(headers.get(i).toString(), headers.get(i + 1).toString());
            f.url = c.arg(4).toString();
            f.redirected = c.arg(5).toBool();
            if (const Value bytes = c.arg(6); !bytes.isNullish()) {
                const Value::Bytes b = bytes.bytes();
                f.body.assign(reinterpret_cast<const char*>(b.data), b.size);
            }
            ResourceResponse r = responseFromFetch(std::move(f));
            r.fromWorker = ResourceResponse::FromWorker::Readable;
            if (r.status == 0)
                r.error = "the service worker gave an error";
#if WEBKIT_WITH_EVENT_STREAMS
            r.streamed = c.arg(7).toBool();
#endif
            workers->respond(event(c), &r);
            return Value::undefined();
        }, 8);
        method(native, "respondOpaque", [workers, event](CallInfo& c) {
            if (auto* opaque = static_cast<std::shared_ptr<ResourceResponse>*>(c.arg(1).nativeHandle(&kOpaqueKey))) {
                ResourceResponse r = **opaque;
                r.fromWorker = ResourceResponse::FromWorker::Opaque;
                workers->respond(event(c), &r);
            }
            return Value::undefined();
        }, 2);
        method(native, "piece", [workers, event](CallInfo& c) {
            const Value::Bytes b = c.arg(1).isNullish() ? Value::Bytes() : c.arg(1).bytes();
            workers->piece(event(c), std::string(reinterpret_cast<const char*>(b.data), b.size), c.arg(2).toBool(), c.arg(3).isNullish() ? std::string() : c.arg(3).toString());
            return Value::undefined();
        }, 4);
    }
    global.defineProperty("__serviceWorkers", native, script::PropertyFlags::Configurable);
}

void Bindings::Impl::installServiceWorkers()
{
    static EmbeddedScript code;
    if (global.get("__serviceWorkers").isObject())
        runEmbedded(code, std::string_view(kServiceWorkerScript, kServiceWorkerScriptSize), "webkit:service-worker");
}

}  // namespace webkit
