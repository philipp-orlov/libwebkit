// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The window: its properties, location, history, storage, navigator, screen, URL and URLSearchParams, TextEncoder
// and TextDecoder, base64, crypto, the load primitive under fetch and XMLHttpRequest, mutation observers, and the
// message handlers of the embedding app.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <random>

#include "base/string.hpp"
#include "css/parser.hpp"
#include "dom/flat_tree.hpp"
#include "dom/rare.hpp"
#include "hash/digests.hpp"
#include "js/bindings_internal.hpp"
#include "net/cors.hpp"
#include "net/loader.hpp"
#include "wasm/js.hpp"
#include "webkit/platform.hpp"

#ifdef WEBKIT_WITH_ZIP
#include <zip/zip.hpp>
#endif

namespace webkit {

#if WEBKIT_WITH_EVENT_STREAMS
extern const char kEventSourceScript[];
extern const std::size_t kEventSourceScriptSize;
#endif
extern const char kScriptPrelude[];
extern const std::size_t kScriptPreludeSize;

namespace {

const char kUrlKey = 0;
const char kParamsKey = 0;
const char kStorageKey = 0;
const char kHistoryKey = 0;
const char kObserverKey = 0;

using Pairs = std::vector<std::pair<std::string, std::string>>;

struct UrlRef
{
    std::shared_ptr<Url> url;
};

/// URLSearchParams: its own list, or the query of a URL it belongs to.
struct ParamsRef
{
    std::shared_ptr<Url> url;
    Pairs own;

    Pairs list() const
    {
        if (!url)
            return own;
        return parse(url->query);
    }
    void store(const Pairs& p)
    {
        if (!url) {
            own = p;
            return;
        }
        url->query = serialize(p);
        url->hasQuery = !url->query.empty();
    }
    static Pairs parse(std::string_view q)
    {
        Pairs out;
        if (!q.empty() && q[0] == '?')
            q.remove_prefix(1);
        std::size_t at = 0;
        while (at <= q.size() && !q.empty()) {
            std::size_t amp = q.find('&', at);
            if (amp == std::string_view::npos)
                amp = q.size();
            std::string_view part = q.substr(at, amp - at);
            if (!part.empty()) {
                const std::size_t eq = part.find('=');
                out.emplace_back(formUrlDecode(part.substr(0, eq)),
                                 eq == std::string_view::npos ? std::string() : formUrlDecode(part.substr(eq + 1)));
            }
            at = amp + 1;
            if (amp >= q.size())
                break;
        }
        return out;
    }
    static std::string serialize(const Pairs& p)
    {
        std::string out;
        for (const auto& kv : p) {
            if (!out.empty())
                out += '&';
            out += formUrlEncode(kv.first);
            out += '=';
            out += formUrlEncode(kv.second);
        }
        return out;
    }
};

struct StorageRef
{
    ScriptHost* host;
    std::string origin;
    bool session;
    Pairs& items() { return host->storage(origin, session); }
    void changed(const std::string* name, const std::string* value)
    {
        if (!session)
            host->storageChanged(origin, false, name, value);
    }
};

void finalizeUrl(void* p) { delete static_cast<UrlRef*>(p); }
void finalizeParams(void* p) { delete static_cast<ParamsRef*>(p); }
void finalizeStorage(void* p) { delete static_cast<StorageRef*>(p); }

void finalizeObserver(void* p)
{
    auto* o = static_cast<MutationObserverState*>(p);
    if (o->impl) {
        auto& list = o->impl->observers;
        list.erase(std::remove(list.begin(), list.end(), o), list.end());
    }
    delete o;
}

const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void randomBytes(std::uint8_t* out, std::size_t n)
{
#if defined(__APPLE__)
    arc4random_buf(out, n);
#else
    static std::random_device device;
    for (std::size_t i = 0; i < n; ++i)
        out[i] = std::uint8_t(device());
#endif
}

}  // namespace

// ------------------------------------------------------------------------------------------- mutation observers ---

void Bindings::Impl::queueRecord(MutationObserverState& o, const Value& record)
{
    o.records.push_back(record);
    if (deliveryQueued)
        return;
    deliveryQueued = true;
    ctx.enqueueMicrotask(deliverObservers);
}

void Bindings::Impl::childListChanged(Node& parent, Node* added, Node* removed)
{
    if (observers.empty())
        return;
    Value record;
    for (MutationObserverState* o : observers) {
        for (const auto& r : o->registrations) {
            if (!r.childList || (r.target.get() != &parent && !(r.subtree && r.target->contains(&parent))))
                continue;
            if (record.isNull()) {
                record = ctx.object();
                record.set("type", str("childList"));
                record.set("target", wrap(&parent));
                Value a = ctx.array(), b = ctx.array();
                if (added)
                    a.push(wrap(added));
                if (removed)
                    b.push(wrap(removed));
                a.setPrototype(nodeListProto);
                b.setPrototype(nodeListProto);
                record.set("addedNodes", a);
                record.set("removedNodes", b);
                Node* prev = added ? added->previousSibling() : parent.document().removedPrevious;
                Node* next = added ? added->nextSibling() : parent.document().removedNext;
                record.set("previousSibling", wrapOrNull(prev));
                record.set("nextSibling", wrapOrNull(next));
                record.set("attributeName", Value::null());
                record.set("attributeNamespace", Value::null());
                record.set("oldValue", Value::null());
            }
            queueRecord(*o, record);
            break;
        }
    }
}

void Bindings::Impl::attributeMutated(Element& element, Atom name, const std::string* oldValue)
{
    if (observers.empty())
        return;
    for (MutationObserverState* o : observers) {
        for (const auto& r : o->registrations) {
            if (!r.attributes || (r.target.get() != &element && !(r.subtree && r.target->contains(&element))))
                continue;
            if (!r.attributeFilter.empty() &&
                std::find(r.attributeFilter.begin(), r.attributeFilter.end(), name) == r.attributeFilter.end())
                continue;
            Value record = ctx.object();
            record.set("type", str("attributes"));
            record.set("target", wrap(&element));
            Value empty = ctx.array();
            empty.setPrototype(nodeListProto);
            record.set("addedNodes", empty);
            record.set("removedNodes", empty);
            record.set("previousSibling", Value::null());
            record.set("nextSibling", Value::null());
            record.set("attributeName", atomValue(name));
            record.set("attributeNamespace", Value::null());
            record.set("oldValue", r.attributeOldValue && oldValue ? str(*oldValue) : Value::null());
            queueRecord(*o, record);
            break;
        }
    }
}

void Bindings::Impl::characterDataChanged(CharacterData& node, const std::string& oldValue)
{
    if (observers.empty())
        return;
    for (MutationObserverState* o : observers) {
        for (const auto& r : o->registrations) {
            if (!r.characterData || (r.target.get() != &node && !(r.subtree && r.target->contains(&node))))
                continue;
            Value record = ctx.object();
            record.set("type", str("characterData"));
            record.set("target", wrap(&node));
            Value empty = ctx.array();
            empty.setPrototype(nodeListProto);
            record.set("addedNodes", empty);
            record.set("removedNodes", empty);
            record.set("previousSibling", Value::null());
            record.set("nextSibling", Value::null());
            record.set("attributeName", Value::null());
            record.set("attributeNamespace", Value::null());
            record.set("oldValue", r.characterDataOldValue ? str(oldValue) : Value::null());
            queueRecord(*o, record);
            break;
        }
    }
}

// The first context makes the image of the code; the next ones read each function from the image at its first call, and the
// functions that a page never calls cost it nothing.
void Bindings::Impl::runEmbedded(EmbeddedScript& script, std::string_view source, const char* name)
{
    guarded([&] {
        std::unique_lock<std::mutex> hold(script.lock);
        script::Assembly code;
        if (script.made && !script.image.empty())
            code = ctx.loadImage(script.image.data(), script.image.size(), source, name, true);
        if (code) {
            hold.unlock();
            ctx.run(code);
            return;
        }
        code = ctx.compile(source, name, script::Language::JavaScript);
        if (script.made) {
            hold.unlock();
            ctx.run(code);
            return;
        }
        ctx.run(code);
        script.made = true;
        try {
            script.image = code.serialize();
        } catch (const std::exception&) {
            script.image.clear();
        }
    });
}

// ------------------------------------------------------------------------------------------------------- window ---

void Bindings::Impl::installWindow(const std::vector<std::string>& messageHandlers)
{
    Value& g = global;
    for (const char* name : {"window", "self", "globalThis", "top", "parent", "frames"})
        g.defineProperty(name, g, script::PropertyFlags::Configurable | script::PropertyFlags::Enumerable);
    g.defineProperty("opener", Value::null(), script::PropertyFlags::Hidden);
    // The <iframe> of this document, for a document of the parent's origin (its wrapper is of the parent's realm).
    accessor(g, "frameElement", [this](CallInfo&) -> Value {
        ScriptHost* parent = frameHost(host.parentFrameId());
        Bindings* b = parent ? parent->scriptBindings() : nullptr;
        Element* owner = host.frameOwner();
        return b && owner && b->impl().group == group ? b->impl().wrap(owner) : Value::null();
    });
    g.defineProperty("length", Value(0), script::PropertyFlags::Hidden);
    accessor(g, "closed", [](CallInfo&) { return Value(false); });
    // window.name keeps the string of what is set.
    accessor(g, "name", [this](CallInfo&) { return str(windowName); },
             [this](CallInfo& c) {
                 windowName = c.arg(0).toString();
                 return Value();
             });
    g.defineProperty("status", str(""), script::PropertyFlags::Default);
    // window.event: replaceable, as the web has it (a page may declare its own `event`).
    accessor(g, "event", [this](CallInfo&) { return currentEvent; }, [this](CallInfo& c) {
        global.defineProperty("event", c.arg(0), script::PropertyFlags::Default);
        return Value();
    });
    // import() in a classic script reads `%module` from the global (a module gets its own): it resolves by the URL of
    // the running script, else by the document's base URL.
    Value classic = ctx.object();
    classic.set("import", ctx.function("import", [this](CallInfo& c) -> Value {
        Url base = host.document().baseUrl();
        if (currentScript && currentScript->hasAttribute(names::src))
            base = Url::parse(std::string(currentScript->attribute(names::src)), &base);
        return importModule(c.arg(0).toString(), base);
    }, 1));
    g.defineProperty("%module", classic, script::PropertyFlags::Hidden);
    accessor(g, "isSecureContext", [this](CallInfo&) {
        // (The text of a blob: URL has the origin of its page.)
        const Url& own = originUrl();
        const Url u = own.scheme == "blob" ? Url::parse(own.origin()) : own;
        return Value(u.scheme == "https" || u.scheme == "file" || u.host == "localhost" || u.host == "127.0.0.1");
    });
    accessor(g, "origin", [this](CallInfo&) { return str(originUrl().origin()); });
    accessor(g, "innerWidth", [this](CallInfo&) { return Value(double(host.viewportWidth())); });
    accessor(g, "innerHeight", [this](CallInfo&) { return Value(double(host.viewportHeight())); });
    accessor(g, "outerWidth", [this](CallInfo&) { return Value(double(host.viewportWidth())); });
    accessor(g, "outerHeight", [this](CallInfo&) { return Value(double(host.viewportHeight() + 80)); });
    for (const char* k : {"scrollX", "pageXOffset"})
        accessor(g, k, [this](CallInfo&) { return Value(double(host.scrollX())); });
    for (const char* k : {"scrollY", "pageYOffset"})
        accessor(g, k, [this](CallInfo&) { return Value(double(host.scrollY())); });
    for (const char* k : {"screenX", "screenY", "screenLeft", "screenTop"})
        accessor(g, k, [](CallInfo&) { return Value(0); });
    accessor(g, "devicePixelRatio", [this](CallInfo&) { return Value(double(host.media().devicePixelRatio)); });
    auto scroll = [this](CallInfo& c, bool by) {
        double x = host.scrollX(), y = host.scrollY();
        if (c.arg(0).isObject()) {
            const Value o = c.arg(0);
            if (o.has("left"))
                x = o.get("left").toDouble() + (by ? x : 0);
            if (o.has("top"))
                y = o.get("top").toDouble() + (by ? y : 0);
        } else {
            x = c.arg(0).toDouble() + (by ? x : 0);
            y = c.arg(1).toDouble() + (by ? y : 0);
        }
        host.scrollTo(float(std::isnan(x) ? 0 : x), float(std::isnan(y) ? 0 : y));
        return Value::undefined();
    };
    method(g, "scrollTo", [scroll](CallInfo& c) { return scroll(c, false); }, 2);
    method(g, "scroll", [scroll](CallInfo& c) { return scroll(c, false); }, 2);
    method(g, "scrollBy", [scroll](CallInfo& c) { return scroll(c, true); }, 2);
    method(g, "alert", [this](CallInfo& c) {
        host.alert(c.size() ? c.arg(0).toString() : std::string());
        return Value::undefined();
    }, 0);
    method(g, "confirm", [this](CallInfo& c) { return Value(host.confirm(c.size() ? c.arg(0).toString() : std::string())); }, 0);
    method(g, "prompt", [this](CallInfo& c) {
        std::string result;
        if (!host.prompt(c.size() ? c.arg(0).toString() : std::string(), c.size() > 1 ? c.arg(1).toString() : std::string(), result))
            return Value::null();
        return str(result);
    }, 0);
    method(g, "print", [](CallInfo&) { return Value::undefined(); });
    method(g, "stop", [](CallInfo&) { return Value::undefined(); });
    method(g, "focus", [](CallInfo&) { return Value::undefined(); });
    method(g, "blur", [](CallInfo&) { return Value::undefined(); });
    method(g, "close", [this](CallInfo&) {
        host.closeWindow();
        return Value::undefined();
    });
    method(g, "open", [this](CallInfo& c) {
        const std::string target = c.size() > 1 && !c.arg(1).isUndefined() ? c.arg(1).toString() : std::string("_blank");
        Url u = c.size() && !c.arg(0).isUndefined() && !c.arg(0).toString().empty()
                    ? host.document().completeUrl(c.arg(0).toString())
                    : Url::parse("about:blank");
        if (!u.valid)
            throwDom("SyntaxError", "'" + c.arg(0).toString() + "' is not a valid URL.");
        if (target == "_self" || target == "_top" || target == "_parent") {
            host.navigate(u, false);
            return global;
        }
        return host.openWindow(u, target) ? global : Value::null();
    }, 0);
    method(g, "postMessage", [this](CallInfo& c) {
        // To this window: a message event, later.
        Value data = c.arg(0);
        Value clone;
        if (!ctx.cloneData(data, clone))
            clone = data;
        auto aliveFlag = alive;
        const std::string origin = host.document().url.origin();
        Value fn = ctx.function("deliver", [this, clone, origin](CallInfo&) -> Value {
            Ref<Event> ev(new Event(host.document().atoms().intern("message"), EventInterface::MessageEvent));
            ev->filename = DomString(origin);
            Value w = wrap(ev.get());
            setPayload(*ev, clone);
            w.defineProperty("source", global, script::PropertyFlags::Enumerable);
            dispatchEvent(*windowTarget, *ev, &self);
            return Value::undefined();
        });
        Timer t;
        t.callback = fn;
        const int id = ++nextTimer;
        t.platformId = host.platform().runLoop().addTimer(0, [this, aliveFlag, id] {
            if (*aliveFlag)
                timerFired(id);
        });
        timers.emplace(id, std::move(t));
        return Value::undefined();
    }, 1);
    method(g, "__task", [this](CallInfo& c) {
        // The function in a task soon: no clamp of nested timers (IndexedDB runs each request in a task).
        Timer t;
        t.callback = c.arg(0);
        const int id = ++nextTimer;
        t.platformId = host.platform().runLoop().addTimer(0, [this, aliveFlag = alive, id] {
            if (*aliveFlag)
                timerFired(id);
        });
        timers.emplace(id, std::move(t));
        return Value::undefined();
    }, 1);
    method(g, "matchMedia", [this](CallInfo& c) {
        Value make = global.get("__makeMediaQueryList");
        if (!make.isFunction())
            return Value::null();
        return make.call({str(c.arg(0).toString())});
    }, 1);
    method(g, "__matchesMedia", [this](CallInfo& c) {
        css::MediaQueryList list = css::parseMediaQueryList(c.arg(0).toString());
        return Value(css::evaluate(list, host.media()));
    }, 1);
    method(g, "structuredClone", [this](CallInfo& c) {
        Value copy;
        if (c.arg(0).isObject() && !ctx.cloneData(c.arg(0), copy))
            throwDom("DataCloneError", "The value cannot be cloned.");
        return c.arg(0).isObject() ? copy : c.arg(0);
    }, 1);
    // Frames (prelude.js): the pages of the frames by id, and messages to them.
    method(g, "__frameSelf", [this](CallInfo&) { return Value(double(host.frameId())); });
    method(g, "__frameInfo", [this](CallInfo& c) -> Value {
        // [parent, top, frame count, URL, shows its first empty document] of the frame, or null when it went.
        ScriptHost* f = frameHost(std::uint64_t(c.arg(0).toDouble()));
        if (!f)
            return Value::null();
        std::uint64_t top = f->frameId();
        for (ScriptHost* p = f; p && p->parentFrameId(); p = frameHost(p->parentFrameId()))
            top = p->parentFrameId();
        Value r = ctx.array();
        r.push(Value(double(f->parentFrameId())));
        r.push(Value(double(top)));
        r.push(Value(double(f->childFrameIds().size())));
        r.push(str(f->frameUrl()));
        r.push(Value(f->frameInitialBlank()));
        return r;
    }, 1);
    method(g, "__frameChildren", [this](CallInfo& c) -> Value {
        // The frames of the frame, in the order they were made; an empty list when it went.
        ScriptHost* f = frameHost(std::uint64_t(c.arg(0).toDouble()));
        Value r = ctx.array();
        if (f)
            for (const std::uint64_t id : f->childFrameIds())
                r.push(Value(double(id)));
        return r;
    }, 1);
    method(g, "__frameOfElement", [this](CallInfo& c) -> Value {
        Element* e = elementOf(c.arg(0));
        return Value(e ? double(host.frameIdOf(*e)) : 0.0);
    }, 1);
    method(g, "__frameWindow", [this](CallInfo& c) -> Value {
        // The global object of the frame when its document shares this context (a frame of this origin).
        ScriptHost* f = frameHost(std::uint64_t(c.arg(0).toDouble()));
        Bindings* b = f ? f->scriptBindings() : nullptr;
        return b && b->impl().group == group ? b->impl().global : Value::undefined();
    }, 1);
    method(g, "__framePost", [this](CallInfo& c) -> Value {
        // (id, json, buffers, moved, target origin: "*" or an origin) A task delivers it, if the frame's origin is the
        // target's then.
        const auto id = std::uint64_t(c.arg(0).toDouble());
        std::shared_ptr<Message> m = takeMessage(c, 1);
        const std::string target = c.arg(4).toString();
        const std::string origin = host.document().url.origin();
        const std::uint64_t source = host.frameId();
        host.platform().runLoop().post([id, m, target, origin, source] {
            ScriptHost* to = frameHost(id);
            Bindings* b = to ? to->scriptBindings() : nullptr;
            if (b && (target == "*" || Url::parse(to->frameUrl()).origin() == target))
                b->frameMessage(*m, origin, source);
        });
        return Value::undefined();
    }, 5);
    method(g, "__frameNavigate", [this](CallInfo& c) -> Value {
        ScriptHost* f = frameHost(std::uint64_t(c.arg(0).toDouble()));
        const Url u = host.document().completeUrl(c.arg(1).toString());
        if (f && u.valid)
            f->navigate(u, false);
        return Value::undefined();
    }, 2);
    method(g, "__frameListen", [this](CallInfo& c) {
        frameListener = c.arg(0);
        return Value::undefined();
    }, 1);
    method(g, "reportError", [this](CallInfo& c) {
        host.consoleMessage(ConsoleLevel::Error, "Uncaught " + c.arg(0).toString());
        return Value::undefined();
    }, 1);

    // base64
    method(g, "btoa", [this](CallInfo& c) {
        const Value s = ctx.str(c.arg(0).toString());
        std::u16string_view u = s.units();
        std::string bytes;
        bytes.reserve(u.size());
        for (char16_t ch : u) {
            if (ch > 0xFF)
                throwDom("InvalidCharacterError", "The string contains characters outside of the Latin1 range.");
            bytes += char(ch);
        }
        std::string out;
        for (std::size_t i = 0; i < bytes.size(); i += 3) {
            const std::uint32_t n = std::uint32_t(std::uint8_t(bytes[i])) << 16 |
                                    (i + 1 < bytes.size() ? std::uint32_t(std::uint8_t(bytes[i + 1])) << 8 : 0) |
                                    (i + 2 < bytes.size() ? std::uint32_t(std::uint8_t(bytes[i + 2])) : 0);
            out += kBase64[(n >> 18) & 63];
            out += kBase64[(n >> 12) & 63];
            out += i + 1 < bytes.size() ? kBase64[(n >> 6) & 63] : '=';
            out += i + 2 < bytes.size() ? kBase64[n & 63] : '=';
        }
        return str(out);
    }, 1);
    method(g, "atob", [this](CallInfo& c) {
        std::string in;
        for (char ch : c.arg(0).toString())
            if (!isAsciiSpace(ch))
                in += ch;
        if (in.size() % 4 == 0 && !in.empty() && in.back() == '=') {
            in.pop_back();
            if (!in.empty() && in.back() == '=')
                in.pop_back();
        }
        if (in.size() % 4 == 1)
            throwDom("InvalidCharacterError", "The string is not correctly encoded.");
        std::string out;
        std::uint32_t acc = 0;
        int bits = 0;
        for (char ch : in) {
            const char* p = std::strchr(kBase64, ch);
            if (!p || !ch)
                throwDom("InvalidCharacterError", "The string is not correctly encoded.");
            acc = (acc << 6) | std::uint32_t(p - kBase64);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out += char((acc >> bits) & 0xFF);
            }
        }
        return ctx.strFill8(out.size(), [&out](std::uint8_t* bytes) { std::memcpy(bytes, out.data(), out.size()); });
    }, 1);

    // crypto
    {
        Value crypto = ctx.object();
        method(crypto, "getRandomValues", [this](CallInfo& c) {
            if (!c.arg(0).isTypedArray())
                throwType("getRandomValues: the argument is not a typed array");
            Value::Bytes b = c.arg(0).bytes();
            if (b.size > 65536)
                throwDom("QuotaExceededError", "getRandomValues: more than 65536 bytes.");
            randomBytes(b.data, b.size);
            return c.arg(0);
        }, 1);
        method(crypto, "randomUUID", [this](CallInfo&) {
            std::uint8_t b[16];
            randomBytes(b, 16);
            b[6] = std::uint8_t((b[6] & 0x0F) | 0x40);
            b[8] = std::uint8_t((b[8] & 0x3F) | 0x80);
            static const char hex[] = "0123456789abcdef";
            std::string out;
            for (int i = 0; i < 16; ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                    out += '-';
                out += hex[b[i] >> 4];
                out += hex[b[i] & 15];
            }
            return str(out);
        });
        g.defineProperty("crypto", crypto, script::PropertyFlags::Hidden);
        // The digest of crypto.subtle.digest (the prelude makes its promise).
        method(g, "__digest", [this](CallInfo& c) {
            const std::string name = asciiUpper(c.arg(0).toString());
            const Value& data = c.arg(1);
            if (!data.isArrayBuffer() && !data.isTypedArray() && !data.isDataView())
                throwType("digest: the data is not an ArrayBuffer or a view of one");
            const Value::Bytes b = data.bytes();
            std::uint8_t out[64];
            std::size_t n;
            if (name == "SHA-1") {
                hash::Sha1 h;
                h.update(b.data, b.size);
                h.finish(out);
                n = 20;
            } else if (name == "SHA-256") {
                hash::Sha256 h;
                h.update(b.data, b.size);
                h.finish(out);
                n = 32;
            } else if (name == "SHA-384" || name == "SHA-512") {
                n = name == "SHA-384" ? 48 : 64;
                hash::Sha512 h(n);
                h.update(b.data, b.size);
                h.finish(out);
            } else {
                throwDom("NotSupportedError", "digest: the algorithm is not supported.");
            }
            Value buffer = ctx.newArrayBuffer(n);
            std::memcpy(buffer.bytes().data, out, n);
            return buffer;
        }, 2);
        // CompressionStream and DecompressionStream: __zip(format, bytes, unpack) gives an ArrayBuffer, or null when
        // the data is not valid.
#ifdef WEBKIT_WITH_ZIP
        method(g, "__zip", [this](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            const zip::Format format = name == "gzip" ? zip::Format::Gzip : name == "deflate" ? zip::Format::Zlib : zip::Format::Raw;
            const Value::Bytes b = c.arg(1).bytes();
            const std::string_view data(reinterpret_cast<const char*>(b.data), b.size);
            std::string out;
            const zip::Status status = c.arg(2).toBool() ? zip::inflate(format, data, out) : zip::deflate(format, data, out);
            if (status != zip::Status::Ok && status != zip::Status::End)
                return Value::null();
            Value buffer = ctx.newArrayBuffer(out.size());
            std::memcpy(buffer.bytes().data, out.data(), out.size());
            return buffer;
        }, 3);
#endif
        // The WebAssembly object, libwasm's (the prelude makes it at its first use).
        if (host.webAssemblyAllowed())
            method(g, "__webAssembly", [this](CallInfo&) { return wasm::js::makeWebAssembly(ctx); });
    }

    // performance
    {
        Value perf = ctx.object();
        const double origin = monotonicMilliseconds();
        const bool coarse = host.strictFingerprintProtection();  // (then a precision of 1 ms)
        method(perf, "now", [origin, coarse](CallInfo&) {
            const double now = monotonicMilliseconds() - origin;
            return Value(coarse ? std::floor(now) : now);
        });
        const double wall = std::chrono::duration<double, std::milli>(std::chrono::system_clock::now().time_since_epoch()).count();
        perf.set("timeOrigin", Value(coarse ? std::floor(wall) : wall));
        g.defineProperty("performance", perf, script::PropertyFlags::Hidden);
    }

    // navigator
    {
        Value nav = ctx.object();
        accessor(nav, "userAgent", [this](CallInfo&) { return str(host.userAgent()); });
        accessor(nav, "appVersion", [this](CallInfo&) {
            const std::string ua = host.userAgent();
            const std::size_t slash = ua.find('/');
            return str(slash == std::string::npos ? ua : ua.substr(slash + 1));
        });
        nav.set("appName", str("Netscape"));
        nav.set("appCodeName", str("Mozilla"));
        nav.set("product", str("Gecko"));
        nav.set("productSub", str("20030107"));
        nav.set("vendor", str("Apple Computer, Inc."));
        nav.set("vendorSub", str(""));
        // (As the system in the User-Agent of Page::userAgent.)
#if defined(_WIN32)
        nav.set("platform", str("Win32"));
#elif defined(__APPLE__)
        nav.set("platform", str("MacIntel"));
#else
        nav.set("platform", str("Linux x86_64"));
#endif
        nav.set("language", str("en-US"));
        Value languages = ctx.array();
        languages.push(str("en-US"));
        languages.push(str("en"));
        nav.set("languages", languages);
        nav.set("onLine", Value(true));
        nav.set("cookieEnabled", Value(true));
        nav.set("webdriver", Value(false));
        nav.set("doNotTrack", Value::null());
        nav.set("globalPrivacyControl", Value(true));  // (as the Sec-GPC header of the loader)
        nav.set("maxTouchPoints", Value(0));
        nav.set("pdfViewerEnabled", Value(false));
        nav.set("hardwareConcurrency", Value(4));
        method(nav, "javaEnabled", [](CallInfo&) { return Value(false); });
        method(nav, "vibrate", [](CallInfo&) { return Value(false); }, 1);
        method(nav, "sendBeacon", [this](CallInfo& c) {
            Url u = host.document().completeUrl(c.arg(0).toString());
            if (!u.valid || !u.isHttp())
                return Value(false);
            ResourceRequest rq;
            rq.url = u;
            rq.blocked = host.checkRequest(rq.url, "empty");
            rq.firstParty = host.firstParty();
            rq.method = "POST";
            if (c.size() > 1 && !c.arg(1).isNullish())
                rq.body = c.arg(1).isTypedArray() || c.arg(1).isArrayBuffer()
                              ? std::string(reinterpret_cast<const char*>(c.arg(1).bytes().data), c.arg(1).bytes().size)
                              : c.arg(1).toString();
            rq.headers.emplace_back("Content-Type", "text/plain;charset=UTF-8");
            host.loader().load(std::move(rq), [](ResourceResponse&&) {});
            return Value(true);
        }, 1);
        // No plugins: an empty PluginArray and MimeTypeArray.
        Value arrayProto = global.get("Array").get("prototype"), pluginsProto, mimeTypesProto;
        makeClass("PluginArray", pluginsProto, arrayProto);
        makeClass("MimeTypeArray", mimeTypesProto, arrayProto);
        for (Value* proto : {&pluginsProto, &mimeTypesProto}) {
            method(*proto, "item", [](CallInfo&) -> Value { return Value::null(); }, 1);
            method(*proto, "namedItem", [](CallInfo&) -> Value { return Value::null(); }, 1);
        }
        method(pluginsProto, "refresh", [](CallInfo&) -> Value { return Value::undefined(); });
        Value plugins = ctx.array(), mimeTypes = ctx.array();
        plugins.setPrototype(pluginsProto);
        mimeTypes.setPrototype(mimeTypesProto);
        nav.set("plugins", plugins);
        nav.set("mimeTypes", mimeTypes);
        g.defineProperty("navigator", nav, script::PropertyFlags::Hidden);
        g.defineProperty("clientInformation", nav, script::PropertyFlags::Hidden);
    }

    // screen
    {
        Value screen = ctx.object();
        accessor(screen, "width", [this](CallInfo&) { return Value(double(std::max(host.viewportWidth(), 1440.f))); });
        accessor(screen, "height", [this](CallInfo&) { return Value(double(std::max(host.viewportHeight(), 900.f))); });
        accessor(screen, "availWidth", [this](CallInfo&) { return Value(double(std::max(host.viewportWidth(), 1440.f))); });
        accessor(screen, "availHeight", [this](CallInfo&) { return Value(double(std::max(host.viewportHeight(), 875.f))); });
        screen.set("availLeft", Value(0));
        screen.set("availTop", Value(25));
        screen.set("colorDepth", Value(24));
        screen.set("pixelDepth", Value(24));
        Value orientation = ctx.object();
        orientation.set("type", str("landscape-primary"));
        orientation.set("angle", Value(0));
        orientation.set("addEventListener", ctx.function("addEventListener", [](CallInfo&) -> Value { return Value::undefined(); }));
        orientation.set("removeEventListener", ctx.function("removeEventListener", [](CallInfo&) -> Value { return Value::undefined(); }));
        screen.set("orientation", orientation);
        g.defineProperty("screen", screen, script::PropertyFlags::Hidden);
    }

    // location
    {
        Value location = ctx.object();
        Value locationProto;
        makeClass("Location", locationProto, Value());
        location.setPrototype(locationProto);
        auto url = [this]() -> const Url& { return host.document().url; };
        auto go = [this](const Url& u, bool replace) {
            if (!u.valid)
                throwDom("SyntaxError", "The URL is not valid.");
            host.navigate(u, replace);
        };
        auto part = [&](const char* prop, auto get, auto set) {
            accessor(location, prop, [this, url, get](CallInfo&) { return str(get(url())); },
                     [url, go, set](CallInfo& c) {
                         Url u = url();
                         set(u, c.arg(0).toString());
                         go(Url::parse(u.href()), false);
                         return Value::undefined();
                     });
        };
        accessor(location, "href", [this, url](CallInfo&) { return str(url().href()); }, [this, go](CallInfo& c) {
            go(host.document().completeUrl(c.arg(0).toString()), false);
            return Value::undefined();
        });
        part("protocol", [](const Url& u) { return u.protocol(); }, [](Url& u, std::string v) {
            if (!v.empty() && v.back() == ':')
                v.pop_back();
            u.scheme = asciiLower(v);
        });
        part("host", [](const Url& u) { return u.hostPort(); }, [](Url& u, std::string v) {
            u = Url::parse(u.protocol() + "//" + v + u.pathAndQuery() + u.hash());
        });
        part("hostname", [](const Url& u) { return u.host; }, [](Url& u, std::string v) { u.host = asciiLower(v); });
        part("port", [](const Url& u) { return u.port < 0 ? std::string() : std::to_string(u.port); },
             [](Url& u, std::string v) {
                 long p = -1;
                 u.port = parseHtmlInteger(v, p) ? int(p) : -1;
             });
        part("pathname", [](const Url& u) { return u.path; }, [](Url& u, std::string v) {
            u = Url::parse(v.empty() || v[0] != '/' ? "/" + v : v, &u);
        });
        part("search", [](const Url& u) { return u.search(); }, [](Url& u, std::string v) {
            if (!v.empty() && v[0] == '?')
                v.erase(0, 1);
            u.query = v;
            u.hasQuery = !v.empty();
        });
        part("hash", [](const Url& u) { return u.hash(); }, [](Url& u, std::string v) {
            if (!v.empty() && v[0] == '#')
                v.erase(0, 1);
            u.fragment = v;
            u.hasFragment = true;
        });
        accessor(location, "origin", [this, url](CallInfo&) { return str(url().origin()); });
        method(location, "assign", [this, go](CallInfo& c) {
            go(host.document().completeUrl(c.arg(0).toString()), false);
            return Value::undefined();
        }, 1);
        method(location, "replace", [this, go](CallInfo& c) {
            go(host.document().completeUrl(c.arg(0).toString()), true);
            return Value::undefined();
        }, 1);
        method(location, "reload", [this](CallInfo&) {
            host.reload();
            return Value::undefined();
        });
        method(location, "toString", [this, url](CallInfo&) { return str(url().href()); });
        location.set("ancestorOrigins", ctx.array());
        g.defineProperty("location", location, script::PropertyFlags::Enumerable);
    }

    // history
    {
        struct HistoryRef
        {
            std::shared_ptr<bool> alive;
            Impl* owner;
        };
        // (The object is the receiver of its members: a page can run those of a frame on its own history.)
        auto* ref = new HistoryRef{alive, this};
        Value history = ctx.native(&kHistoryKey, ref, [](void* p) { delete static_cast<HistoryRef*>(p); }, ref);
        const auto of = [this](CallInfo& c) -> Impl* {
            auto* r = static_cast<HistoryRef*>(c.thisValue().nativeHandle(&kHistoryKey));
            if (!r)
                throwType("Illegal invocation");
            return *r->alive ? r->owner : nullptr;
        };
        accessor(history, "length", [of](CallInfo& c) {
            Impl* d = of(c);
            return Value(d ? d->host.historyLength() : 0);
        });
        accessor(history, "state", [of](CallInfo& c) {
            Impl* d = of(c);
            const std::string s = d ? d->host.historyState() : std::string();
            Value v;
            if (s.empty() || !d->guarded([&] { v = d->ctx.parseJson(s); }))
                return Value::null();
            return v;
        });
        history.set("scrollRestoration", str("auto"));
        auto push = [of](CallInfo& c, bool replace) {
            Impl* d = of(c);
            if (!d)
                return Value::undefined();
            std::string state = c.arg(0).isUndefined() ? std::string() : c.arg(0).toJson();
            Url u = d->host.document().url;
            if (c.size() > 2 && !c.arg(2).isNullish()) {
                u = d->host.document().completeUrl(c.arg(2).toString());
                if (!u.valid || u.origin() != d->host.document().url.origin())
                    d->throwDom("SecurityError", "The URL cannot be used in a history state with a different origin.");
            }
            d->host.historyPush(u, state, replace);
            return Value::undefined();
        };
        method(history, "pushState", [push](CallInfo& c) { return push(c, false); }, 2);
        method(history, "replaceState", [push](CallInfo& c) { return push(c, true); }, 2);
        const auto go = [of](CallInfo& c, int delta) {
            if (Impl* d = of(c)) {
                if (delta == 0)
                    d->host.reload();
                else
                    d->host.historyGo(delta);
            }
            return Value::undefined();
        };
        method(history, "back", [go](CallInfo& c) { return go(c, -1); });
        method(history, "forward", [go](CallInfo& c) { return go(c, 1); });
        method(history, "go", [go](CallInfo& c) { return go(c, c.arg(0).toInt()); }, 0);
        g.defineProperty("history", history, script::PropertyFlags::Hidden);
    }

    // localStorage, sessionStorage
    {
        Value proto;
        makeClass("Storage", proto, Value());
        auto ref = [this](CallInfo& c) -> StorageRef& {
            auto* r = static_cast<StorageRef*>(c.thisValue().nativeHandle(&kStorageKey));
            if (!r)
                throwType("Illegal invocation");
            return *r;
        };
        method(proto, "getItem", [this, ref](CallInfo& c) {
            const std::string k = c.arg(0).toString();
            for (const auto& kv : ref(c).items())
                if (kv.first == k)
                    return str(kv.second);
            return Value::null();
        }, 1);
        method(proto, "setItem", [this, ref](CallInfo& c) {
            Pairs& items = ref(c).items();
            const std::string k = c.arg(0).toString(), v = c.arg(1).toString();
            std::size_t total = k.size() + v.size();
            for (const auto& kv : items)
                if (kv.first != k)
                    total += kv.first.size() + kv.second.size();
            if (total > 10u << 20)
                throwDom("QuotaExceededError", "The quota has been exceeded.");
            auto it = std::find_if(items.begin(), items.end(), [&](const auto& kv) { return kv.first == k; });
            if (it != items.end())
                it->second = v;
            else
                items.emplace_back(k, v);
            ref(c).changed(&k, &v);
            return Value::undefined();
        }, 2);
        method(proto, "removeItem", [ref](CallInfo& c) {
            Pairs& items = ref(c).items();
            const std::string k = c.arg(0).toString();
            items.erase(std::remove_if(items.begin(), items.end(), [&](const auto& kv) { return kv.first == k; }), items.end());
            ref(c).changed(&k, nullptr);
            return Value::undefined();
        }, 1);
        method(proto, "clear", [ref](CallInfo& c) {
            ref(c).items().clear();
            ref(c).changed(nullptr, nullptr);
            return Value::undefined();
        });
        method(proto, "key", [this, ref](CallInfo& c) {
            const Pairs& items = ref(c).items();
            const int i = c.arg(0).toInt();
            return i >= 0 && std::size_t(i) < items.size() ? str(items[std::size_t(i)].first) : Value::null();
        }, 1);
        accessor(proto, "length", [ref](CallInfo& c) { return Value(std::uint32_t(ref(c).items().size())); });
        auto make = [this, proto](bool session) {
            Value storage;
            const std::string origin = host.document().url.origin();
            if (origin == "null")
                return storage;  // (opaque origins have none: the prelude makes the getter throw)
            auto* r = new StorageRef{&host, origin, session};
            storage = ctx.native(&kStorageKey, r, finalizeStorage, r);
            storage.setPrototype(proto);
            return storage;
        };
        g.defineProperty("__localStorage", make(false), script::PropertyFlags::Hidden);
        g.defineProperty("__sessionStorage", make(true), script::PropertyFlags::Hidden);
    }

    // The text of IndexedDB databases (the prelude keeps them): __idbRead(name) → text or null, __idbWrite(name, text)
    // (null removes it), __idbNames() → names. None for an opaque origin.
    if (const std::string origin = host.document().url.origin(); origin != "null") {
        method(g, "__idbRead", [this, origin](CallInfo& c) {
            const std::string name = c.arg(0).toString();
            for (const auto& kv : host.databases(origin))
                if (kv.first == name)
                    return str(kv.second);
            return Value::null();
        }, 1);
        method(g, "__idbWrite", [this, origin](CallInfo& c) {
            Pairs& items = host.databases(origin);
            const std::string name = c.arg(0).toString();
            auto it = std::find_if(items.begin(), items.end(), [&](const auto& kv) { return kv.first == name; });
            if (!c.arg(1).isNullish()) {
                // The databases of an origin keep at most 50 MB of text: a database that would go over it is not kept.
                std::size_t total = c.arg(1).toString().size();
                for (const auto& kv : items)
                    if (kv.first != name)
                        total += kv.second.size();
                if (total > std::size_t(50) << 20) {
                    host.consoleMessage(ConsoleLevel::Error, "IndexedDB: the database \"" + name +
                                                                 "\" is not kept: the databases of an origin can have 50 MB.");
                    return Value::undefined();
                }
            }
            if (c.arg(1).isNullish()) {
                if (it != items.end())
                    items.erase(it);
                host.storageChanged(origin, true, &name, nullptr);
            } else {
                const std::string text = c.arg(1).toString();
                if (it != items.end())
                    it->second = text;
                else
                    items.emplace_back(name, text);
                host.storageChanged(origin, true, &name, &text);
            }
            return Value::undefined();
        }, 2);
        method(g, "__idbNames", [this, origin](CallInfo&) {
            Value a = ctx.array();
            for (const auto& kv : host.databases(origin))
                a.push(str(kv.first));
            return a;
        });
    }

    // URL
    {
        Value urlProto, paramsProto = ctx.object();  // (made now: url.searchParams has it, whatever a page sets)
        auto urlRef = [this](CallInfo& c) -> Url& {
            auto* r = static_cast<UrlRef*>(c.thisValue().nativeHandle(&kUrlKey));
            if (!r)
                throwType("Illegal invocation");
            return *r->url;
        };
        Value urlCtor = makeClass("URL", urlProto, Value(), [this](CallInfo& c) -> Value {
            if (!c.isConstructorCall())
                throwType("URL: use new");
            Url u;
            if (c.size() > 1 && !c.arg(1).isUndefined()) {
                Url base = Url::parse(c.arg(1).toString());
                if (!base.valid)
                    throwType("Invalid base URL: " + c.arg(1).toString());
                u = Url::parse(c.arg(0).toString(), &base);
            } else {
                u = Url::parse(c.arg(0).toString());
            }
            if (!u.valid)
                throwType("Invalid URL: " + c.arg(0).toString());
            auto* r = new UrlRef{std::make_shared<Url>(std::move(u))};
            ctx.attachNative(c.thisValue(), &kUrlKey, r, finalizeUrl, r);
            return Value::undefined();
        });
        urlCtor.set("canParse", ctx.function("canParse", [](CallInfo& c) -> Value {
            if (c.size() > 1 && !c.arg(1).isUndefined()) {
                Url base = Url::parse(c.arg(1).toString());
                return Value(base.valid && Url::parse(c.arg(0).toString(), &base).valid);
            }
            return Value(Url::parse(c.arg(0).toString()).valid);
        }, 1));
        urlCtor.set("parse", ctx.function("parse", [urlCtor](CallInfo& c) -> Value {
            try {
                return urlCtor.construct({c.arg(0), c.arg(1)});
            } catch (const script::Exception&) {
                return Value::null();
            }
        }, 1));
        auto part = [&](const char* prop, auto get, auto set) {
            accessor(urlProto, prop, [this, urlRef, get](CallInfo& c) { return str(get(urlRef(c))); },
                     [urlRef, set](CallInfo& c) {
                         Url& u = urlRef(c);
                         Url copy = u;
                         set(copy, c.arg(0).toString());
                         Url again = Url::parse(copy.href());
                         if (again.valid)
                             u = again;
                         return Value::undefined();
                     });
        };
        accessor(urlProto, "href", [this, urlRef](CallInfo& c) { return str(urlRef(c).href()); }, [this, urlRef](CallInfo& c) {
            Url u = Url::parse(c.arg(0).toString());
            if (!u.valid)
                throwType("Invalid URL: " + c.arg(0).toString());
            urlRef(c) = u;
            return Value::undefined();
        });
        part("protocol", [](const Url& u) { return u.protocol(); }, [](Url& u, std::string v) {
            if (const std::size_t colon = v.find(':'); colon != std::string::npos)
                v.resize(colon);
            u.scheme = asciiLower(v);
        });
        part("username", [](const Url& u) { return u.username; }, [](Url& u, std::string v) { u.username = v; });
        part("password", [](const Url& u) { return u.password; }, [](Url& u, std::string v) { u.password = v; });
        part("host", [](const Url& u) { return u.hostPort(); }, [](Url& u, std::string v) {
            u = Url::parse(u.protocol() + "//" + v + u.pathAndQuery() + u.hash());
        });
        part("hostname", [](const Url& u) { return u.host; }, [](Url& u, std::string v) { u.host = asciiLower(v); });
        part("port", [](const Url& u) { return u.port < 0 ? std::string() : std::to_string(u.port); }, [](Url& u, std::string v) {
            long p = -1;
            u.port = v.empty() ? -1 : parseHtmlInteger(v, p) ? int(p) : u.port;
            if (u.port == defaultPortOf(u.scheme))
                u.port = -1;
        });
        part("pathname", [](const Url& u) { return u.path; }, [](Url& u, std::string v) {
            Url p = Url::parse(v.empty() || v[0] != '/' ? "/" + v : v, &u);
            u.path = p.path;
        });
        part("search", [](const Url& u) { return u.search(); }, [](Url& u, std::string v) {
            if (!v.empty() && v[0] == '?')
                v.erase(0, 1);
            u.query = v;
            u.hasQuery = !v.empty();
        });
        part("hash", [](const Url& u) { return u.hash(); }, [](Url& u, std::string v) {
            if (!v.empty() && v[0] == '#')
                v.erase(0, 1);
            u.fragment = v;
            u.hasFragment = !v.empty();
        });
        accessor(urlProto, "origin", [this, urlRef](CallInfo& c) { return str(urlRef(c).origin()); });
        accessor(urlProto, "searchParams", [this, paramsProto](CallInfo& c) {
            Value self = c.thisValue();
            Value cached = self.get("__searchParams");
            if (cached.isObject())
                return cached;
            auto* ur = static_cast<UrlRef*>(self.nativeHandle(&kUrlKey));
            if (!ur)
                throwType("Illegal invocation");
            auto* r = new ParamsRef{ur->url, {}};
            Value v = ctx.native(&kParamsKey, r, finalizeParams, r);
            v.setPrototype(paramsProto);
            self.defineProperty("__searchParams", v, script::PropertyFlags::None);
            return v;
        });
        method(urlProto, "toString", [this, urlRef](CallInfo& c) { return str(urlRef(c).href()); });
        method(urlProto, "toJSON", [this, urlRef](CallInfo& c) { return str(urlRef(c).href()); });
        g.defineProperty("webkitURL", urlCtor, script::PropertyFlags::Hidden);

        // URLSearchParams
        auto params = [this](CallInfo& c) -> ParamsRef& {
            auto* r = static_cast<ParamsRef*>(c.thisValue().nativeHandle(&kParamsKey));
            if (!r)
                throwType("Illegal invocation");
            return *r;
        };
        makeClass("URLSearchParams", paramsProto, Value(), [this](CallInfo& c) -> Value {
            if (!c.isConstructorCall())
                throwType("URLSearchParams: use new");
            auto* r = new ParamsRef();
            const Value init = c.arg(0);
            if (init.isString() || init.isNumber()) {
                r->own = ParamsRef::parse(init.toString());
            } else if (init.isArray()) {
                const std::uint32_t n = init.length();
                for (std::uint32_t i = 0; i < n; ++i) {
                    Value pair = init.get(i);
                    if (pair.length() != 2) {
                        delete r;
                        throwType("URLSearchParams: each pair must have two items");
                    }
                    r->own.emplace_back(pair.get(0u).toString(), pair.get(1u).toString());
                }
            } else if (init.isObject()) {
                if (auto* other = static_cast<ParamsRef*>(init.nativeHandle(&kParamsKey)))
                    r->own = other->list();
                else
                    for (const std::string& k : init.keys())
                        r->own.emplace_back(k, init.get(k).toString());
            }
            ctx.attachNative(c.thisValue(), &kParamsKey, r, finalizeParams, r);
            return Value::undefined();
        });
        method(paramsProto, "get", [this, params](CallInfo& c) {
            const std::string k = c.arg(0).toString();
            for (const auto& kv : params(c).list())
                if (kv.first == k)
                    return str(kv.second);
            return Value::null();
        }, 1);
        method(paramsProto, "getAll", [this, params](CallInfo& c) {
            const std::string k = c.arg(0).toString();
            Value a = ctx.array();
            for (const auto& kv : params(c).list())
                if (kv.first == k)
                    a.push(str(kv.second));
            return a;
        }, 1);
        method(paramsProto, "has", [params](CallInfo& c) {
            const std::string k = c.arg(0).toString();
            const bool withValue = c.size() > 1 && !c.arg(1).isUndefined();
            const std::string v = withValue ? c.arg(1).toString() : std::string();
            for (const auto& kv : params(c).list())
                if (kv.first == k && (!withValue || kv.second == v))
                    return Value(true);
            return Value(false);
        }, 1);
        method(paramsProto, "append", [params](CallInfo& c) {
            ParamsRef& r = params(c);
            Pairs p = r.list();
            p.emplace_back(c.arg(0).toString(), c.arg(1).toString());
            r.store(p);
            return Value::undefined();
        }, 2);
        method(paramsProto, "set", [params](CallInfo& c) {
            ParamsRef& r = params(c);
            Pairs p = r.list();
            const std::string k = c.arg(0).toString(), v = c.arg(1).toString();
            bool done = false;
            Pairs out;
            for (auto& kv : p) {
                if (kv.first != k) {
                    out.push_back(kv);
                } else if (!done) {
                    out.emplace_back(k, v);
                    done = true;
                }
            }
            if (!done)
                out.emplace_back(k, v);
            r.store(out);
            return Value::undefined();
        }, 2);
        method(paramsProto, "delete", [params](CallInfo& c) {
            ParamsRef& r = params(c);
            Pairs p = r.list();
            const std::string k = c.arg(0).toString();
            const bool withValue = c.size() > 1 && !c.arg(1).isUndefined();
            const std::string v = withValue ? c.arg(1).toString() : std::string();
            p.erase(std::remove_if(p.begin(), p.end(), [&](const auto& kv) { return kv.first == k && (!withValue || kv.second == v); }), p.end());
            r.store(p);
            return Value::undefined();
        }, 1);
        method(paramsProto, "sort", [params](CallInfo& c) {
            ParamsRef& r = params(c);
            Pairs p = r.list();
            std::stable_sort(p.begin(), p.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            r.store(p);
            return Value::undefined();
        });
        method(paramsProto, "toString", [this, params](CallInfo& c) { return str(ParamsRef::serialize(params(c).list())); });
        accessor(paramsProto, "size", [params](CallInfo& c) { return Value(std::uint32_t(params(c).list().size())); });
        method(paramsProto, "forEach", [this, params](CallInfo& c) {
            // The live list, by index: the callback may change it.
            for (std::size_t i = 0;; ++i) {
                const Pairs p = params(c).list();
                if (i >= p.size())
                    break;
                c.arg(0).callWithThis(c.arg(1), {str(p[i].second), str(p[i].first), c.thisValue()});
            }
            return Value::undefined();
        }, 1);
        method(paramsProto, "__entries", [this, params](CallInfo& c) {
            Value a = ctx.array();
            for (const auto& kv : params(c).list()) {
                Value pair = ctx.array();
                pair.push(str(kv.first));
                pair.push(str(kv.second));
                a.push(pair);
            }
            return a;
        });
    }

    // TextEncoder, TextDecoder
    {
        Value encProto, decProto;
        makeClass("TextEncoder", encProto, Value(), [](CallInfo&) -> Value { return Value::undefined(); });
        accessor(encProto, "encoding", [this](CallInfo&) { return str("utf-8"); });
        method(encProto, "encode", [this](CallInfo& c) {
            const std::string s = c.size() && !c.arg(0).isUndefined() ? c.arg(0).toString() : std::string();
            Value a = ctx.newUint8ArrayUncleared(s.size());
            if (!s.empty())
                std::memcpy(a.bytes().data, s.data(), s.size());
            return a;
        }, 0);
        method(encProto, "encodeInto", [this](CallInfo& c) {
            const std::string s = c.arg(0).toString();
            Value::Bytes b = c.arg(1).bytes();
            // Whole characters only.
            std::size_t n = 0, read = 0;
            while (n < s.size()) {
                std::size_t next = n;
                const std::uint32_t cp = nextCodePoint(s, next);
                if (next > b.size)
                    break;
                n = next;
                read += cp >= 0x10000 ? 2 : 1;
            }
            std::memcpy(b.data, s.data(), n);
            Value r = ctx.object();
            r.set("read", Value(std::uint32_t(read)));
            r.set("written", Value(std::uint32_t(n)));
            return r;
        }, 2);
        makeClass("TextDecoder", decProto, Value(), [this](CallInfo& c) -> Value {
            Value self = c.thisValue();
            const std::string label = c.size() && !c.arg(0).isUndefined() ? asciiLower(trimSpace(c.arg(0).toString())) : "utf-8";
            if (label != "utf-8" && label != "utf8" && label != "unicode-1-1-utf-8" && label != "utf-16le" &&
                label != "utf-16" && label != "utf-16be" && label != "latin1" && label != "iso-8859-1" &&
                label != "windows-1252" && label != "ascii" && label != "us-ascii")
                throwType("TextDecoder: the encoding '" + label + "' is not supported");
            self.defineProperty("encoding", str(label == "utf8" || label == "unicode-1-1-utf-8" ? "utf-8" : label),
                                script::PropertyFlags::Enumerable);
            self.defineProperty("fatal", Value(c.arg(1).isObject() && c.arg(1).get("fatal").toBool()), script::PropertyFlags::Enumerable);
            self.defineProperty("ignoreBOM", Value(c.arg(1).isObject() && c.arg(1).get("ignoreBOM").toBool()),
                                script::PropertyFlags::Enumerable);
            return Value::undefined();
        });
        method(decProto, "decode", [this](CallInfo& c) {
            if (c.size() == 0 || c.arg(0).isNullish())
                return str("");
            Value::Bytes b = c.arg(0).bytes();
            std::string_view bytes(reinterpret_cast<const char*>(b.data), b.size);
            std::string label = c.thisValue().get("encoding").toString();
            if (label == "utf-8" && c.thisValue().get("ignoreBOM").toBool() == false && bytes.size() >= 3 &&
                bytes.substr(0, 3) == "\xEF\xBB\xBF")
                bytes.remove_prefix(3);
            return str(decodeText(bytes, label == "utf-8" ? "" : label, false));
        }, 0);
    }

    // The load primitive under fetch and XMLHttpRequest (in the prelude):
    // __load(method, url, [name, value, ...], body, credentials, callback, mode) → id;
    // callback(status, statusText, [name, value, ...], bytes, url, redirected, error).
    // mode: "cors" (the default), "no-cors" or "same-origin". The checks of CORS are here, where the script of a page
    // cannot change them: the headers that script cannot set, the preflight, and the check of the response before its
    // body goes to script. A no-cors response of another origin arrives empty, with the status 0 and no error.
    {
        method(g, "__load", [this](CallInfo& c) {
            ResourceRequest rq;
            rq.method = asciiUpper(c.arg(0).toString());
            rq.url = host.document().completeUrl(c.arg(1).toString());
            rq.blocked = host.checkRequest(rq.url, "empty");
            rq.firstParty = host.firstParty();
            Value headers = c.arg(2);
            const std::uint32_t n = headers.isObject() ? headers.length() : 0;
            std::vector<std::string> unsafeHeaders;  // (the names that need a preflight)
            for (std::uint32_t i = 0; i + 1 < n; i += 2) {
                std::string name = headers.get(i).toString(), value = headers.get(i + 1).toString();
                if (cors::isForbiddenRequestHeader(name))
                    continue;
#if WEBKIT_WITH_EVENT_STREAMS
                // (The header of an EventSource, argument 8, needs no preflight.)
                if (!cors::isSimpleRequestHeader(name, value) &&
                    !(c.size() > 8 && c.arg(8).toBool() && (equalsIgnoringCase(name, "last-event-id") || equalsIgnoringCase(name, "cache-control"))))
#else
                if (!cors::isSimpleRequestHeader(name, value))
#endif
                    unsafeHeaders.push_back(asciiLower(name));
                rq.headers.emplace_back(std::move(name), std::move(value));
            }
            const Value body = c.arg(3);
            if (body.isTypedArray() || body.isArrayBuffer() || body.isDataView()) {
                Value::Bytes b = body.bytes();
                rq.body.assign(reinterpret_cast<const char*>(b.data), b.size);
            } else if (!body.isNullish()) {
                rq.body = body.toString();
            }
            const bool credentials = c.arg(4).toBool();
            rq.credentials = credentials;
            rq.referrer = host.document().url.withoutFragment();
            rq.referrerPolicy = host.document().referrerPolicy;
            const std::string mode = c.size() > 6 && c.arg(6).isString() ? c.arg(6).toString() : std::string("cors");
            const std::string origin = host.document().url.origin();
            const bool crossOrigin = rq.url.isHttp() && rq.url.origin() != origin;
            const bool simple = cors::isSimpleMethod(rq.method) && unsafeHeaders.empty();
            bool preflight = false;
            if (crossOrigin && rq.blocked.empty()) {
                if (mode == "same-origin") {
                    rq.blocked = "the request mode is same-origin";
                } else if (mode == "no-cors") {
                    if (!simple)
                        rq.blocked = "a no-cors request cannot have this method or these headers";
                } else {
                    rq.headers.emplace_back("Origin", origin);
                    preflight = !simple;
                }
            }
            rq.sameOriginRedirects = !simple;  // (the other origin did not get a preflight)
            if (rq.url.isHttp()) {
                rq.headers.emplace_back("Sec-Fetch-Dest", "empty");
                rq.headers.emplace_back("Sec-Fetch-Mode", mode == "no-cors" || mode == "same-origin" ? mode : std::string("cors"));
                rq.headers.emplace_back("Sec-Fetch-Site", crossOrigin ? "cross-site" : "same-origin");
            }
            Value callback = c.arg(5);
            if (!rq.url.valid) {
                Value err = str("Invalid URL");
                Value cb = callback;
                Value fn = ctx.function("fail", [cb, err](CallInfo&) -> Value {
                    return cb.call({Value(0), Value::null(), Value::null(), Value::null(), Value::null(), Value(false), err});
                });
                ctx.enqueueMicrotask(fn);
                return Value(0);
            }
            auto aliveFlag = alive;
            // A response that script must not read becomes an error, with a message for the console.
            auto refuse = [this](const Url& url, const std::string& error) {
                host.consoleMessage(ConsoleLevel::Error, "CORS: blocked " + url.href() + ": " + error);
                ResourceResponse failed;
                failed.error = "blocked by CORS: " + error;
                return failed;
            };
            const bool noCors = mode == "no-cors";
#if WEBKIT_WITH_SERVICE_WORKERS
            // A service worker asks for a document: the browser follows a redirect to another origin itself.
            const bool navigate = mode == "navigate" && host.serviceWorker();
            if (navigate)
                rq.sameOriginRedirects = true;
#endif
#if WEBKIT_WITH_EVENT_STREAMS
            // Argument 7: onPiece(bytes, end, error), after the callback had the head with `streamed`. It can take a long
            // time, so the request has no time limit.
            auto refused = std::make_shared<bool>(false);
            if (c.size() > 7 && c.arg(7).isFunction() && rq.url.isHttp()) {
                rq.timeoutMs = 0;
                rq.onBody = [this, aliveFlag, refused, onPiece = c.arg(7)](std::string&& piece, bool end, const std::string& error) {
                    if (!*aliveFlag || *refused)
                        return;
                    Value bytes = ctx.newUint8ArrayUncleared(piece.size());
                    if (!piece.empty())
                        std::memcpy(bytes.bytes().data, piece.data(), piece.size());
                    enter();
                    guarded([&] { onPiece.call({bytes, Value(end), error.empty() ? Value::null() : str(error)}); });
                    leave();
                    microtaskCheckpoint();
                };
            }
#endif
#if WEBKIT_WITH_EVENT_STREAMS
            std::function<void(ResourceResponse&&)> deliver = [=, this](ResourceResponse&& r) {
#else
            std::function<void(ResourceResponse&&)> deliver = [=, this](ResourceResponse&& r) {
#endif
                if (!*aliveFlag)
                    return;
#if WEBKIT_WITH_EVENT_STREAMS
                const bool streamed = r.streamed;
#endif
                bool opaque = false;
#if WEBKIT_WITH_SERVICE_WORKERS
                Value hiddenResponse = Value::undefined();  // (for the caches, and for the answer of a service worker)
                const auto hide = [&] {
                    if (r.status != 0 && host.serviceWorkers())
                        hiddenResponse = opaqueResponse(std::make_shared<ResourceResponse>(std::move(r)));
                };
                if (navigate && r.status == 0 && r.error == "a redirect to another origin") {
                    r = ResourceResponse();
                    opaque = true;
                    hiddenResponse = str("redirect");
                } else if (r.fromWorker == ResourceResponse::FromWorker::Readable) {
                    // (The page can read it.)
                } else if (r.fromWorker == ResourceResponse::FromWorker::Opaque) {
                    if (noCors) {
                        hide();
                        r = ResourceResponse();
                        opaque = true;
                    } else {
                        r = refuse(r.url, "the service worker gave a response that the page cannot read");
                    }
                } else
#endif
                if (r.status != 0 && r.url.isHttp() && r.url.origin() != origin) {  // (the URL after the redirects)
                    if (noCors) {
#if WEBKIT_WITH_SERVICE_WORKERS
                        hide();
#endif
                        r = ResourceResponse();
                        opaque = true;
                    } else if (const std::string error = cors::checkResponse(r, origin, credentials); !error.empty()) {
                        r = refuse(r.url, error);
                    } else {
                        cors::filterResponseHeaders(r, credentials);
                    }
                }
#if WEBKIT_WITH_EVENT_STREAMS
                *refused = streamed && !r.streamed;  // (script gets no piece of it)
#endif
                Value headersOut = ctx.array();
                for (const auto& h : r.headers) {
                    if (equalsIgnoringCase(h.first, "set-cookie") || equalsIgnoringCase(h.first, "set-cookie2"))
                        continue;
                    headersOut.push(str(asciiLower(h.first)));
                    headersOut.push(str(h.second));
                }
                Value bytes = ctx.newUint8ArrayUncleared(r.body.size());
                if (!r.body.empty())
                    std::memcpy(bytes.bytes().data, r.body.data(), r.body.size());
                enter();
                guarded([&] {
                    std::vector<Value> args{Value(r.status), str(r.statusText), headersOut, bytes, str(opaque ? std::string() : r.url.href()),
                                            Value(r.redirected), r.status == 0 && !opaque ? str(r.error.empty() ? "Network error" : r.error) : Value::null()};
#if WEBKIT_WITH_EVENT_STREAMS
                    args.push_back(Value(r.streamed));
#else
                    args.push_back(Value(false));
#endif
#if WEBKIT_WITH_SERVICE_WORKERS
                    args.push_back(hiddenResponse);
#endif
                    callback.call(args);
                });
                leave();
                microtaskCheckpoint();
            };
            if (!preflight)
                return Value(double(host.loader().load(std::move(rq), deliver)));
            // The preflight: ask the server if it allows the method and the headers. The request goes out after its answer.
            ResourceRequest ask;
            ask.url = rq.url;
            ask.method = "OPTIONS";
            ask.credentials = false;
            ask.firstParty = rq.firstParty;
            ask.referrer = rq.referrer;
            ask.referrerPolicy = rq.referrerPolicy;
            ask.sameOriginRedirects = true;
            ask.headers.emplace_back("Origin", origin);
            ask.headers.emplace_back("Access-Control-Request-Method", rq.method);
            std::sort(unsafeHeaders.begin(), unsafeHeaders.end());
            unsafeHeaders.erase(std::unique(unsafeHeaders.begin(), unsafeHeaders.end()), unsafeHeaders.end());
            if (!unsafeHeaders.empty()) {
                std::string names;
                for (const std::string& name : unsafeHeaders)
                    names += (names.empty() ? "" : ",") + name;
                ask.headers.emplace_back("Access-Control-Request-Headers", names);
            }
            ask.headers.emplace_back("Sec-Fetch-Dest", "empty");
            ask.headers.emplace_back("Sec-Fetch-Mode", "cors");
            ask.headers.emplace_back("Sec-Fetch-Site", "cross-site");
            auto actual = std::make_shared<ResourceRequest>(std::move(rq));
            const auto askServer = [=, this](ResourceRequest question) {
                auto preflightId = std::make_shared<std::uint64_t>(0);
                *preflightId = host.loader().load(std::move(question), [=, this](ResourceResponse&& answer) {
                    if (!*aliveFlag)
                        return;
                    const std::string error = cors::checkPreflight(answer, origin, credentials, actual->method, unsafeHeaders);
                    if (!error.empty()) {
                        deliver(refuse(actual->url, error));
                        return;
                    }
                    const std::uint64_t id = host.loader().load(std::move(*actual), deliver);
#if WEBKIT_WITH_EVENT_STREAMS || WEBKIT_WITH_SERVICE_WORKERS
                    followingLoads[*preflightId] = id;
#else
                    (void)id;
#endif
                });
                return *preflightId;
            };
#if WEBKIT_WITH_SERVICE_WORKERS
            // A service worker sees the request before its preflight.
            if (host.serviceWorkers() && !host.serviceWorker() && actual->url.isHttp()) {
                auto offerId = std::make_shared<std::uint64_t>(0);
                ResourceRequest offer = *actual;
                actual->skipServiceWorker = ask.skipServiceWorker = true;
                offer.declined = [=, this] {
                    if (*aliveFlag)
                        followingLoads[*offerId] = askServer(ask);
                };
                *offerId = host.loader().load(std::move(offer), deliver);
                return Value(double(*offerId));
            }
#endif
            return Value(double(askServer(std::move(ask))));
        }, 7);
        // WebSockets (the prelude's WebSocket): __wsOpen(url, [protocol, ...], events) → id, __wsSend(id, data),
        // __wsClose(id, code, reason). events(type, ...): ('open', protocol, extensions), ('message', a string or an
        // ArrayBuffer), ('close', code, reason, clean).
        method(g, "__wsOpen", [this](CallInfo& c) {
            Url url = Url::parse(c.arg(0).toString());
            if (const std::string blocked = host.checkRequest(url, "websocket"); !blocked.empty())
                throwDom("SecurityError", "Failed to construct 'WebSocket': " + blocked);
            if (host.loader().webSocketCount() >= 30)  // (a limit against hostile pages)
                throwDom("QuotaExceededError", "Failed to construct 'WebSocket': a page can have 30 open WebSockets.");
            std::vector<std::string> protocols;
            const Value list = c.arg(1);
            for (std::uint32_t i = 0, n = list.isObject() ? list.length() : 0; i < n; ++i)
                protocols.push_back(list.get(i).toString());
            const Value events = c.arg(2);
            const auto aliveFlag = alive;
            // An event: a task of the page's, with its microtasks after it.
            auto run = [this, aliveFlag, events](const std::vector<Value>& args) {
                enter();
                guarded([&] { events.call(args); });
                leave();
                microtaskCheckpoint();
            };
            Loader::WebSocketEvents e;
            e.open = [this, aliveFlag, run](const std::string& protocol, const std::string& extensions) {
                if (*aliveFlag)
                    run({str("open"), str(protocol), str(extensions)});
            };
            e.message = [this, aliveFlag, run](std::string data, bool binary) {
                if (!*aliveFlag)
                    return;
                if (!binary) {
                    run({str("message"), str(data)});
                    return;
                }
                const Here here(*this);
                Value buffer = ctx.newArrayBuffer(data.size());
                if (!data.empty())
                    std::memcpy(buffer.bytes().data, data.data(), data.size());
                run({str("message"), buffer});
            };
            e.close = [this, aliveFlag, run](int code, const std::string& reason, bool clean) {
                if (*aliveFlag)
                    run({str("close"), Value(code), str(reason), Value(clean)});
            };
            return Value(double(host.loader().openWebSocket(url, protocols, host.document().url.origin(), host.firstParty(), std::move(e))));
        }, 3);
        method(g, "__wsSend", [this](CallInfo& c) {
            const Value data = c.arg(1);
            const bool binary = data.isTypedArray() || data.isArrayBuffer() || data.isDataView();
            std::string bytes;
            if (binary) {
                const Value::Bytes b = data.bytes();
                bytes.assign(reinterpret_cast<const char*>(b.data), b.size);
            } else {
                bytes = data.toString();
            }
            host.loader().sendWebSocket(std::uint64_t(c.arg(0).toDouble()), std::move(bytes), binary);
            return Value::undefined();
        }, 2);
        method(g, "__wsClose", [this](CallInfo& c) {
            host.loader().closeWebSocket(std::uint64_t(c.arg(0).toDouble()), c.arg(1).toInt(), c.arg(2).toString());
            return Value::undefined();
        }, 3);
        // The bytes of a Blob under its URL (URL.createObjectURL): __blobAdd(url, type, bytes), __blobRemove(url).
        method(g, "__blobAdd", [this](CallInfo& c) {
            const Value::Bytes b = c.arg(2).bytes();
            host.loader().addBlob(c.arg(0).toString(), c.arg(1).toString(), std::string(reinterpret_cast<const char*>(b.data), b.size));
            return Value::undefined();
        }, 3);
        method(g, "__blobRemove", [this](CallInfo& c) {
            const std::string url = c.arg(0).toString();
            host.loader().removeBlob(url);
            host.blobRevoked(url);
            return Value::undefined();
        }, 1);
#if WEBKIT_WITH_CLIPBOARD
        method(g, "__clipboardWrite", [this](CallInfo& c) { return Value(host.writeClipboard(c.arg(0).toString())); }, 1);
#endif
        // The functions of the prelude that make a FileList and a DataTransfer from native files.
        method(g, "__fileMakers", [this](CallInfo& c) {
            makeFileList = c.arg(0);
            makeDataTransfer = c.arg(1);
            return Value::undefined();
        }, 2);
        method(g, "__abort", [this](CallInfo& c) {
            std::uint64_t id = std::uint64_t(c.arg(0).toDouble());
            host.loader().cancel(id);
#if WEBKIT_WITH_EVENT_STREAMS || WEBKIT_WITH_SERVICE_WORKERS
            for (auto it = followingLoads.find(id); it != followingLoads.end(); it = followingLoads.find(id))
                host.loader().cancel(id = it->second);
#endif
            return Value::undefined();
        }, 1);
        method(g, "__decode", [this](CallInfo& c) {
            Value::Bytes b = c.arg(0).bytes();
            return str(decodeText(std::string_view(reinterpret_cast<const char*>(b.data), b.size),
                                  c.arg(1).isString() ? c.arg(1).toString() : std::string(), false));
        }, 2);
        method(g, "__console", [this](CallInfo& c) {
            const std::string level = c.arg(0).toString();
            ConsoleLevel l = level == "error" ? ConsoleLevel::Error
                             : level == "warn" ? ConsoleLevel::Warning
                             : level == "info" ? ConsoleLevel::Info
                             : level == "debug" ? ConsoleLevel::Debug
                                                : ConsoleLevel::Log;
            host.consoleMessage(l, c.arg(1).toString());
            return Value::undefined();
        }, 2);
    }

    // slotchange: each slot to check that shows other nodes than at its last check.
    checkSlots = ctx.function("checkSlots", [this](CallInfo&) -> Value {
        slotCheckQueued = false;
        std::vector<Ref<Element>> list;
        list.swap(slotsToCheck);
        for (Ref<Element>& slot : list) {
            std::vector<const Node*> now;
            if (Element* host = slotHost(*slot))
                for (Node* n = host->firstChild(); n; n = n->nextSibling())
                    if ((n->isElement() || n->isText()) && slotNameOf(*n) == slot->attribute(names::name))
                        now.push_back(n);
            std::vector<const Node*>& last = slot->rare().slotted;
            if (now == last)
                continue;
            last.swap(now);
            fire(*slot, "slotchange", true);
        }
        return Value::undefined();
    });

    // MutationObserver
    {
        Value proto;
        deliverObservers = ctx.function("deliverMutations", [this](CallInfo&) -> Value {
            deliveryQueued = false;
            std::vector<MutationObserverState*> list = observers;
            for (MutationObserverState* o : list) {
                if (o->records.empty() || std::find(observers.begin(), observers.end(), o) == observers.end())
                    continue;
                Value records = ctx.array(o->records.size());
                for (Value& r : o->records)
                    records.push(r);
                o->records.clear();
                Value w = Value::fromIdentity(script::Type::Object, o->wrapper);
                Value cb = w.get("__callback");
                guarded([&] { cb.callWithThis(w, {records, w}); });
            }
            return Value::undefined();
        });
        auto state = [this](CallInfo& c) -> MutationObserverState& {
            auto* o = static_cast<MutationObserverState*>(c.thisValue().nativeHandle(&kObserverKey));
            if (!o)
                throwType("Illegal invocation");
            return *o;
        };
        makeClass("MutationObserver", proto, Value(), [this](CallInfo& c) -> Value {
            if (!c.isConstructorCall() || !c.arg(0).isFunction())
                throwType("MutationObserver: the callback is not a function");
            auto* o = new MutationObserverState();
            o->impl = this;
            Value self = c.thisValue();
            ctx.attachNative(self, &kObserverKey, o, finalizeObserver, o);
            o->wrapper = self.identity();
            self.defineProperty("__callback", c.arg(0), script::PropertyFlags::None);
            observers.push_back(o);
            return Value::undefined();
        });
        g.defineProperty("WebKitMutationObserver", g.get("MutationObserver"), script::PropertyFlags::Hidden);
        method(proto, "observe", [this, state](CallInfo& c) {
            MutationObserverState& o = state(c);
            Node* target = nodeOf(c.arg(0));
            if (!target)
                throwType("MutationObserver.observe: the target is not a Node");
            const Value opt = c.arg(1);
            MutationObserverState::Registration r;
            r.target = target;
            if (opt.isObject()) {
                r.childList = opt.get("childList").toBool();
                r.subtree = opt.get("subtree").toBool();
                r.attributeOldValue = opt.get("attributeOldValue").toBool();
                r.characterDataOldValue = opt.get("characterDataOldValue").toBool();
                Value filter = opt.get("attributeFilter");
                r.attributes = opt.get("attributes").toBool() || r.attributeOldValue || filter.isObject();
                r.characterData = opt.get("characterData").toBool() || r.characterDataOldValue;
                if (filter.isObject())
                    for (std::uint32_t i = 0; i < filter.length(); ++i)
                        r.attributeFilter.push_back(host.document().atoms().intern(filter.get(i).toString()));
            }
            if (!r.childList && !r.attributes && !r.characterData)
                throwType("MutationObserver.observe: childList, attributes or characterData must be true");
            // The target keeps the observer while the tree can be reached.
            Value self = c.thisValue();
            for (auto& existing : o.registrations) {
                if (existing.target.get() == target) {
                    const std::uint32_t place = existing.place;
                    existing = r;
                    existing.place = place;
                    return Value::undefined();
                }
            }
            r.place = ctx.holdAt(wrap(target), self);
            o.registrations.push_back(std::move(r));
            if (std::find(observers.begin(), observers.end(), &o) == observers.end())
                observers.push_back(&o);
            return Value::undefined();
        }, 2);
        method(proto, "disconnect", [this, state](CallInfo& c) {
            MutationObserverState& o = state(c);
            for (auto& r : o.registrations)
                if (r.target->wrapper)
                    ctx.unholdAt(Value::fromIdentity(script::Type::Object, r.target->wrapper), r.place);
            o.registrations.clear();
            o.records.clear();
            return Value::undefined();
        });
        method(proto, "takeRecords", [this, state](CallInfo& c) {
            MutationObserverState& o = state(c);
            Value records = ctx.array(o.records.size());
            for (Value& r : o.records)
                records.push(r);
            o.records.clear();
            return records;
        });
    }

    // window.webkit.messageHandlers.<name>.postMessage(body)
    {
        Value webkit = ctx.object();
        Value handlers = ctx.object();
        for (const std::string& name : messageHandlers) {
            Value h = ctx.object();
            method(h, "postMessage", [this, name](CallInfo& c) {
                std::string json = c.arg(0).isUndefined() ? std::string("null") : c.arg(0).toJson();
                if (json.empty())
                    json = "null";
                host.scriptMessage(name, json);
                return Value::undefined();
            }, 1);
            handlers.set(name, h);
        }
        webkit.set("messageHandlers", handlers);
        g.defineProperty("webkit", webkit, script::PropertyFlags::Hidden);
    }

#if WEBKIT_WITH_SERVICE_WORKERS
    nativesOfServiceWorkers();
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    nativesOfSharedWorkers();
#endif
    // The prelude: what is plainer in JavaScript.
    static EmbeddedScript prelude;
    runEmbedded(prelude, std::string_view(kScriptPrelude, kScriptPreludeSize), "webkit:prelude");
#if WEBKIT_WITH_SELECTION
    if (!host.isWorker())
        installSelection();
#endif
#if WEBKIT_WITH_MEDIA_SOURCE && defined(_WIN32)  // (the platform of macOS has no source for the player yet)
    if (!host.isWorker())
        installMediaSource();
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE && defined(_WIN32)  // (the platform of macOS has no devices for it yet)
    if (!host.isWorker())
        installMediaStream();
#endif
#if WEBKIT_WITH_WEBRTC && defined(_WIN32)  // (the platform of macOS has no codecs for it yet)
    if (!host.isWorker())
        installWebRtc();
#endif
#if WEBKIT_WITH_WEB_AUDIO && defined(_WIN32)  // (the platform of macOS has no output for it yet)
    if (!host.isWorker())
        installWebAudio();
#endif
#if WEBKIT_WITH_GEOLOCATION && defined(_WIN32)  // (the platform of macOS has no places for it yet)
    if (!host.isWorker())
        installGeolocation();
#endif
#if WEBKIT_WITH_NOTIFICATIONS
    installNotifications();
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    if (!host.isWorker())  // (a worker runs it when its global is that of a worker)
        installSharedWorkers();
#endif
#if WEBKIT_WITH_SERVICE_WORKERS
    installServiceWorkers();
#endif
#if WEBKIT_WITH_EVENT_STREAMS
    static EmbeddedScript eventSource;
    runEmbedded(eventSource, std::string_view(kEventSourceScript, kEventSourceScriptSize), "webkit:event-source");
#endif
    // Object.prototype.toString of a DOM object names its interface ([object HTMLDivElement]).
    guarded([&] {
        ctx.eval("for (const n of '" + classNames + "'.split(',')) { const c = globalThis[n];"
                 " if (c && c.prototype && !Object.prototype.hasOwnProperty.call(c.prototype, Symbol.toStringTag))"
                 " Object.defineProperty(c.prototype, Symbol.toStringTag, { value: n, configurable: true }); }",
                 "webkit:tags", script::Language::JavaScript);
    });
    std::string().swap(classNames);
    guarded([&] {
        // (Not the interfaces that the prelude makes at their first use: those are read from the global object then.)
        eventCtors = ctx.eval("(() => { const o = Object.create(null); for (const n of Object.getOwnPropertyNames(globalThis)) {"
                              " const d = /Event$/.test(n) && Object.getOwnPropertyDescriptor(globalThis, n);"
                              " if (d && typeof d.value === 'function') o[n] = d.value; } return o; })()",
                              "webkit:events", script::Language::JavaScript);
    });
}

}  // namespace webkit
