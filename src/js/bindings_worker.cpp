// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Dedicated workers. A worker is a script context of its own with the global of a worker, on the thread of its owner:
// its tasks run between the owner's. A message goes from one context to the other as JSON text with tags (the prelude
// writes and reads it) and the bytes of its buffers apart; a buffer in the transfer list moves without a copy.

#include <cstdlib>
#include <cstring>

#include "dom/document.hpp"
#include "js/bindings_internal.hpp"
#include "net/loader.hpp"
#include "webkit/platform.hpp"

namespace webkit {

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
    std::vector<std::shared_ptr<Message>> waiting;  ///< messages that came before its script ran
    bool started = false;  ///< its script ran: messages go to it
    bool closing = false;  ///< close() or terminate(): nothing more runs in it
    bool loading = false;
    std::uint64_t load = 0;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    std::vector<std::pair<std::string, std::string>> noStorage;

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
            run(owner, fail, {});  // (an error event without a message)
            return;
        }
        doc->url = r.url;
        bindings = std::make_unique<Bindings>(*this, std::vector<std::string>());
        Impl& d = *bindings->impl_;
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
        std::vector<std::shared_ptr<Message>> list;
        list.swap(waiting);
        for (auto& m : list)
            receive(*m);
    }

    void receive(Message& m)
    {
        if (closing || !bindings)
            return;
        Impl& d = *bindings->impl_;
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
    void uncaughtError(const std::string& message) override
    {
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
        ResourceRequest rq;
        rq.url = w->url;
        rq.blocked = host.checkRequest(rq.url, "worker");
        rq.firstParty = host.firstParty();
        rq.referrer = host.document().url.withoutFragment();
        rq.referrerPolicy = host.document().referrerPolicy;
        w->loading = true;
        w->load = host.loader().load(std::move(rq), [w, keep = w->alive](ResourceResponse&& r) {
            if (*keep)
                w->start(std::move(r));
        });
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
                w->waiting.push_back(m);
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
            if (*keep)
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
