// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Dedicated workers and shared workers (WEBKIT_WITH_SHARED_WORKERS). A worker is a script context of its own with the global of a worker, on the thread of its owner:
// its tasks run between the owner's. A message goes from one context to the other as JSON text with tags (the prelude
// writes and reads it) and the bytes of its buffers apart; a buffer in the transfer list moves without a copy.

#include <cstdlib>
#include <cstring>
#include <map>

#include "dom/document.hpp"
#include "js/bindings_internal.hpp"
#include "net/loader.hpp"
#include "webkit/platform.hpp"

namespace webkit {

#if WEBKIT_WITH_SHARED_WORKERS
extern const char kSharedWorkerScript[];
extern const std::size_t kSharedWorkerScriptSize;
#endif

namespace {

void freeBytes(void* data, void*) { std::free(data); }

}  // namespace

std::shared_ptr<Message> takeMessage(script::CallInfo& c, int first)
{
    auto m = std::make_shared<Message>();
    m->json = c.arg(first).toString();
    const script::Value buffers = c.arg(first + 1), moved = c.arg(first + 2);
    for (std::uint32_t i = 0, n = buffers.length(); i < n; ++i) {
        const script::Value b = buffers.get(i);
        Bytes bytes;
        if (moved.get(i).toBool()) {
            b.takeBytes(&bytes.data, &bytes.size, &bytes.release, &bytes.owner);
        } else {
            const script::Value::Bytes in = b.bytes();
            if (in.size) {
                bytes.data = std::malloc(in.size);
                if (!bytes.data)
                    throw script::Error(script::ErrorCode::RangeError, "out of memory");
                std::memcpy(bytes.data, in.data, in.size);
                bytes.size = in.size;
                bytes.release = freeBytes;
            }
        }
        m->buffers.push_back(std::move(bytes));
    }
    return m;
}

script::Value buffersIn(script::Context& ctx, Message& m)
{
    script::Value list = ctx.array(m.buffers.size());
    for (Bytes& b : m.buffers) {
        script::Value buffer = ctx.newArrayBuffer(0);
        if (b.data && b.size) {
            buffer = ctx.newArrayBuffer(b.data, b.size, b.release, b.owner);
            b.release = nullptr;  // (the buffer has them now)
        }
        list.push(buffer);
    }
    return list;
}

/// A worker, the host of its context: its document is a document of its own (the worker's URL, for relative URLs);
/// the rest is the owner's.
struct Bindings::Impl::Worker final : ScriptHost
{
    Worker(Impl& owner, Url url, bool module, std::string name, Value deliver, Value fail)
        : owner(owner), url(std::move(url)), module(module), name(std::move(name)), deliver(std::move(deliver)),
          fail(std::move(fail))
    {
        doc->url = this->url;
    }
    ~Worker() override
    {
        *alive = false;
        if (loading)
            owner.host.loader().cancel(load);
        bindings.reset();
    }

    Impl& owner;
    Url url;
    bool module;
    std::string name;
    Value deliver, fail;  ///< of the owner's context: the Worker object's handlers
    Ref<Document> doc{new Document()};
    std::unique_ptr<Bindings> bindings;  ///< once its script came
    std::vector<std::pair<int, std::shared_ptr<Message>>> waiting;  ///< messages that came before its script ran, each with its client
    bool started = false;  ///< its script ran: messages go to it
    bool closing = false;  ///< close() or terminate(): nothing more runs in it
    bool loading = false;
    std::uint64_t load = 0;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    std::vector<std::pair<std::string, std::string>> noStorage;
#if WEBKIT_WITH_SHARED_WORKERS
    /// A SharedWorker object of a page or a frame. The owner of the worker is the top page.
    struct Client
    {
        Impl* impl;
        std::shared_ptr<bool> alive;
        Value deliver, fail;  ///< of its context
    };
    std::map<int, Client> clients;
    int lastClient = 0;
    std::string sharedKey;  ///< not empty: it is a shared worker, for this URL and name

    void tellClient(int id, bool failed, Message* m)
    {
        const auto it = clients.find(id);
        if (it == clients.end() || !*it->second.alive)
            return;
        const Client client = it->second;
        const Impl::Here here(*client.impl);
        if (failed)
            run(*client.impl, client.fail, {});
        else
            run(*client.impl, client.deliver, {client.impl->str(m->json), buffersIn(client.impl->ctx, *m)});
    }
#endif

    /// Call `fn` of `d`'s context as a task: microtasks after it, errors to its console.
    static void run(Impl& d, const Value& fn, std::initializer_list<Value> args)
    {
        d.enter();
        d.guarded([&] { fn.call(args); });
        d.leave();
        if (d.scriptDepth == 0)
            d.microtaskCheckpoint();
    }

    void start(ResourceResponse&& r)
    {
        loading = false;
        if (!r.ok()) {
#if WEBKIT_WITH_SHARED_WORKERS
            if (!sharedKey.empty()) {
                std::vector<int> all;
                for (const auto& [id, client] : clients)
                    all.push_back(id);
                const std::shared_ptr<bool> keep = alive;
                for (const int id : all)
                    if (*keep)
                        tellClient(id, true, nullptr);
                if (*keep)
                    close();
                return;
            }
#endif
            run(owner, fail, {});  // (an error event without a message)
            return;
        }
        doc->url = r.url;
        bindings = std::make_unique<Bindings>(*this, std::vector<std::string>());
        Impl& d = *bindings->impl_;
#if WEBKIT_WITH_SHARED_WORKERS
        if (!sharedKey.empty()) {
            d.guarded([&] { d.global.get("__setUpWorker").call({d.str(name), d.str("SharedWorkerGlobalScope")}); });
            d.installSharedWorkers();
        } else
#endif
        d.guarded([&] { d.global.get("__setUpWorker").call({d.str(name)}); });
        std::string source = decodeText(r.body, r.charset, false);
        if (module) {
            bindings->runModule(std::move(source), r.url, [this, keep = alive] {
                if (*keep)
                    ready();
            });
        } else {
            bindings->runScript(source, r.url.href());
            ready();
        }
    }

    void ready()
    {
        started = true;
        std::vector<std::pair<int, std::shared_ptr<Message>>> list;
        list.swap(waiting);
        for (auto& [client, m] : list)
            receive(*m, client);
    }

    void receive(Message& m, [[maybe_unused]] int client = 0)
    {
        if (closing || !bindings)
            return;
        Impl& d = *bindings->impl_;
        const Impl::Here here(d);
#if WEBKIT_WITH_SHARED_WORKERS
        if (!sharedKey.empty()) {
            run(d, d.sharedWorkerHook, {Value(client), d.str(m.json), buffersIn(d.ctx, m)});
            return;
        }
#endif
        run(d, d.global.get("__workerReceive"), {d.str(m.json), buffersIn(d.ctx, m)});
    }

    /// Stop it after the current task; the owner lets it go.
    void close()
    {
        if (closing)
            return;
        closing = true;
        waiting.clear();
        Impl& o = owner;
        Worker* self = this;
        platform().runLoop().post([&o, self, keep = alive] {
            if (!*keep)
                return;
            for (auto it = o.workers.begin(); it != o.workers.end(); ++it)
                if (it->second.get() == self) {
                    o.workers.erase(it);
                    return;
                }
        });
    }

    // The owner's, or nothing for a worker.
    Document& document() override { return *doc; }
    platform::Platform& platform() override { return owner.host.platform(); }
    Loader& loader() override { return owner.host.loader(); }
    CookieJar& cookies() override { return owner.host.cookies(); }
    std::string firstParty() override { return owner.host.firstParty(); }
    bool strictFingerprintProtection() override { return owner.host.strictFingerprintProtection(); }
    bool jitAllowed() override { return owner.host.jitAllowed(); }
    bool webAssemblyAllowed() override { return owner.host.webAssemblyAllowed(); }
    LayoutBox* updateLayout() override { return nullptr; }
    void updateStyle() override {}
    const css::MediaEnvironment& media() override { return owner.host.media(); }
    float viewportWidth() override { return 0; }
    float viewportHeight() override { return 0; }
    float scrollX() override { return 0; }
    float scrollY() override { return 0; }
    void scrollTo(float, float) override {}
    void elementScrolled(Element&) override {}
    void focusElement(Element*, bool) override {}
    Element* focusedElement() override { return nullptr; }
    void scheduleAnimationFrame() override {}
    void navigate(const Url&, bool) override {}
    void reload() override {}
    void historyGo(int) override {}
    int historyLength() override { return 0; }
    void historyPush(const Url&, const std::string&, bool) override {}
    std::string historyState() override { return std::string(); }
    std::vector<std::pair<std::string, std::string>>& storage(const std::string&, bool) override { return noStorage; }
    std::vector<std::pair<std::string, std::string>>& databases(const std::string& origin) override
    {
        return owner.host.databases(origin);
    }
#if WEBKIT_WITH_SERVICE_WORKERS
    std::vector<std::pair<std::string, std::string>>& caches(const std::string& origin) override { return owner.host.caches(origin); }
    void cacheChanged(const std::string& origin, const std::string& name, const std::string* value) override { owner.host.cacheChanged(origin, name, value); }
#endif
    void storageChanged(const std::string& origin, bool databases, const std::string* name, const std::string* value) override
    {
        if (databases)
            owner.host.storageChanged(origin, true, name, value);
    }
    void consoleMessage(ConsoleLevel level, std::string_view text) override { owner.host.consoleMessage(level, text); }
    std::string checkRequest(Url& url, const char* destination) override { return owner.host.checkRequest(url, destination); }
    bool runtimeCodeAllowed() override { return owner.host.runtimeCodeAllowed(); }
    void alert(const std::string&) override {}
    bool confirm(const std::string&) override { return false; }
    bool prompt(const std::string&, const std::string&, std::string&) override { return false; }
    void scriptMessage(const std::string& handler, const std::string& body) override { owner.host.scriptMessage(handler, body); }
    bool openWindow(const Url&, const std::string&) override { return false; }
    void closeWindow() override {}
    std::string userAgent() override { return owner.host.userAgent(); }
    void titleChanged() override {}
    void submitForm(Element&, Element*) override {}
    bool isWorker() const override { return true; }
#if WEBKIT_WITH_NOTIFICATIONS
    // (Not for the worker of a frame of another origin.)
    std::shared_ptr<Notifications> notifications() override
    {
        return bindings && bindings->impl_->originUrl().origin() == owner.originUrl().origin() ? owner.host.notifications() : nullptr;
    }
#endif
    void uncaughtError(const std::string& message) override
    {
#if WEBKIT_WITH_SHARED_WORKERS
        if (!sharedKey.empty())
            return owner.host.consoleMessage(ConsoleLevel::Error, message);
#endif
        // An error event at the Worker object, after the current task.
        Impl& o = owner;
        Worker* self = this;
        platform().runLoop().post([&o, self, keep = alive, message] {
            if (*keep)
                run(o, self->fail, {o.str(message), o.str(self->url.href()), Value(0), Value(0)});
        });
    }
};

void Bindings::Impl::WorkerDeleter::operator()(Worker* worker) const { delete worker; }

void Bindings::Impl::load(Worker& w, const char* destination)
{
    ResourceRequest rq;
    rq.url = w.url;
    rq.blocked = host.checkRequest(rq.url, "worker");
    rq.firstParty = host.firstParty();
    rq.referrer = host.document().url.withoutFragment();
    rq.referrerPolicy = host.document().referrerPolicy;
    rq.headers.emplace_back("Sec-Fetch-Dest", destination);
    rq.headers.emplace_back("Sec-Fetch-Mode", "same-origin");
    rq.headers.emplace_back("Sec-Fetch-Site", "same-origin");
    w.loading = true;
    w.load = w.owner.host.loader().load(std::move(rq), [w = &w, keep = w.alive](ResourceResponse&& r) {
        if (*keep)
            w->start(std::move(r));
    });
}

void Bindings::Impl::installWorkers()
{
    // The owner's side: start a worker (url, module, name, deliver(json, buffers), fail(message, ...)), post to it,
    // stop it.
    method(global, "__workerStart", [this](CallInfo& c) {
        if (workers.size() >= 20)  // (a limit against hostile pages)
            throwDom("QuotaExceededError", "Failed to construct 'Worker': a page can have 20 workers.");
        const int id = ++nextWorker;
        std::unique_ptr<Worker, WorkerDeleter> made(
            new Worker(*this, Url::parse(c.arg(0).toString()), c.arg(1).toBool(), c.arg(2).toString(), c.arg(3), c.arg(4)));
        Worker* w = made.get();
        workers.emplace(id, std::move(made));
        load(*w, "worker");
        return Value(id);
    }, 5);
    method(global, "__workerPost", [this](CallInfo& c) {
        auto it = workers.find(c.arg(0).toInt());
        if (it == workers.end() || it->second->closing)
            return Value::undefined();
        Worker* w = it->second.get();
        std::shared_ptr<Message> m = takeMessage(c, 1);
        host.platform().runLoop().post([w, keep = w->alive, m] {
            if (!*keep)
                return;
            if (w->started)
                w->receive(*m);
            else
                w->waiting.emplace_back(0, m);
        });
        return Value::undefined();
    }, 4);
    method(global, "__workerTerminate", [this](CallInfo& c) {
        auto it = workers.find(c.arg(0).toInt());
        if (it != workers.end())
            it->second->close();
        return Value::undefined();
    }, 1);

    // The worker's side: post to the owner, close, and importScripts (it waits for each script).
    method(global, "__workerPostToOwner", [this](CallInfo& c) {
        if (!host.isWorker())
            return Value::undefined();
        auto* w = static_cast<Worker*>(&host);
        std::shared_ptr<Message> m = takeMessage(c, 0);
        host.platform().runLoop().post([w, keep = w->alive, m] {
            if (!*keep)
                return;
            const Impl::Here here(w->owner);  // (the buffers are of the page that has the worker, which can be a frame)
            Worker::run(w->owner, w->deliver, {w->owner.str(m->json), buffersIn(w->owner.ctx, *m)});
        });
        return Value::undefined();
    }, 3);
    method(global, "__workerClose", [this](CallInfo&) {
        if (host.isWorker())
            static_cast<Worker*>(&host)->close();
        return Value::undefined();
    });
    method(global, "__workerImport", [this](CallInfo& c) {
#if WEBKIT_WITH_SERVICE_WORKERS
        if (ServiceWorkerHost* worker = host.serviceWorker()) {
            const std::optional<std::string> text = importForServiceWorker(*worker, c.arg(0).toString());
            if (!text)
                throwDom("NetworkError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" + c.arg(0).toString() + "' failed to load.");
            ctx.eval(*text, c.arg(0).toString(), script::Language::JavaScript);
            return Value::undefined();
        }
#endif
        ResourceRequest rq;
        rq.url = Url::parse(c.arg(0).toString());
        rq.blocked = host.checkRequest(rq.url, "script");
        rq.firstParty = host.firstParty();
        rq.referrer = host.document().url.withoutFragment();
        rq.referrerPolicy = host.document().referrerPolicy;
        ResourceResponse r = host.loader().loadNow(std::move(rq));
        if (!r.ok())
            throwDom("NetworkError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" +
                                         c.arg(0).toString() + "' failed to load.");
        ctx.eval(decodeText(r.body, r.charset, false), r.url.href(), script::Language::JavaScript);
        return Value::undefined();
    }, 1);
}

#if WEBKIT_WITH_SHARED_WORKERS
void Bindings::Impl::nativesOfSharedWorkers()
{
    Value native = ctx.object();
    if (host.isWorker()) {
#if WEBKIT_WITH_SERVICE_WORKERS
        if (host.serviceWorker())
            return;
#endif
        auto* w = static_cast<Worker*>(&host);
        if (w->sharedKey.empty())
            return;
        method(native, "setHook", [this](CallInfo& c) {
            sharedWorkerHook = c.arg(0);
            return Value::undefined();
        }, 1);
        method(native, "toClient", [this, w](CallInfo& c) {
            host.platform().runLoop().post([w, keep = w->alive, client = c.arg(0).toInt(), m = takeMessage(c, 1)] {
                if (*keep)
                    w->tellClient(client, false, m.get());
            });
            return Value::undefined();
        }, 4);
    } else {
        // connect(url, module, name, deliver(json, buffers), fail()) → [worker, client]
        method(native, "connect", [this](CallInfo& c) {
            Bindings* top = host.topBindings();
            if (!top)
                throwDom("InvalidStateError", "Failed to construct 'SharedWorker': the page is gone.");
            // A frame of another origin has its own: the worker loads and stores as its owner may.
            const std::string origin = originUrl().origin();
            Impl& owner = origin != "null" && top->impl_->originUrl().origin() == origin ? *top->impl_ : *this;
            const Url url = Url::parse(c.arg(0).toString());
            const std::string key = url.href() + "\n" + c.arg(2).toString();
            int id = 0;
            Worker* w = nullptr;
            for (const auto& [n, worker] : owner.workers)
                if (worker->sharedKey == key && !worker->closing)
                    id = n, w = worker.get();
            if (!w) {
                if (owner.workers.size() >= 20)
                    throwDom("QuotaExceededError", "Failed to construct 'SharedWorker': a page can have 20 workers.");
                id = ++owner.nextWorker;
                std::unique_ptr<Worker, WorkerDeleter> made(new Worker(owner, url, c.arg(1).toBool(), c.arg(2).toString(), Value(), Value()));
                w = made.get();
                w->sharedKey = key;
                owner.workers.emplace(id, std::move(made));
                load(*w, "sharedworker");
            }
            const int client = ++w->lastClient;
            w->clients[client] = Worker::Client{this, alive, c.arg(3), c.arg(4)};
            sharedOwner = &owner;
            sharedOwnerAlive = owner.alive;
            Value out = ctx.array();
            out.push(Value(id));
            out.push(Value(client));
            return out;
        }, 5);
        method(native, "post", [this](CallInfo& c) {
            if (!sharedOwner || !*sharedOwnerAlive)
                return Value::undefined();
            const auto it = sharedOwner->workers.find(c.arg(0).toInt());
            if (it == sharedOwner->workers.end() || it->second->closing)
                return Value::undefined();
            Worker* w = it->second.get();
            host.platform().runLoop().post([w, keep = w->alive, client = c.arg(1).toInt(), m = takeMessage(c, 2)] {
                if (!*keep)
                    return;
                if (w->started)
                    w->receive(*m, client);
                else
                    w->waiting.emplace_back(client, m);
            });
            return Value::undefined();
        }, 5);
    }
    global.defineProperty("__sharedWorkers", native, script::PropertyFlags::Configurable);
}

void Bindings::Impl::installSharedWorkers()
{
    static EmbeddedScript code;
    if (global.get("__sharedWorkers").isObject())
        runEmbedded(code, std::string_view(kSharedWorkerScript, kSharedWorkerScriptSize), "webkit:shared-worker");
}

void Bindings::Impl::leaveSharedWorkers()
{
    if (!sharedOwner || !*sharedOwnerAlive)
        return;
    for (const auto& [id, w] : sharedOwner->workers) {
        if (w->sharedKey.empty())
            continue;
        for (auto it = w->clients.begin(); it != w->clients.end();)
            it = it->second.impl == this ? w->clients.erase(it) : std::next(it);
        if (w->clients.empty())
            w->close();  // (the last page that has it is gone)
    }
}
#endif

void Bindings::frameMessage(Message& message, const std::string& origin, std::uint64_t source)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    if (!d.frameListener.isFunction())
        return;
    d.enter();
    d.guarded([&] { d.frameListener.call({d.str(message.json), buffersIn(d.ctx, message), d.str(origin), Value(double(source))}); });
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
}

void Bindings::framesChanged(std::size_t count)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Value changed = d.global.get("__framesChanged");
    if (!changed.isFunction())
        return;
    d.enter();
    d.guarded([&] { changed.call({Value(double(count))}); });
    d.leave();
}

void Bindings::fontsSettled()
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Value settled = d.global.get("__fontsSettled");
    if (!settled.isFunction())
        return;
    d.enter();
    d.guarded([&] { settled.call({}); });
    d.leave();
}

}  // namespace webkit
