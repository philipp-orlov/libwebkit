// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The core of the bindings: wrappers and their holds, events and listeners, scripts and modules, timers and frames.

#include "js/bindings.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <unordered_set>

#include <json/json.hpp>

#include "base/string.hpp"
#include "dom/flat_tree.hpp"
#include "dom/rare.hpp"
#include "js/bindings_internal.hpp"
#include "net/loader.hpp"
#include "webkit/platform.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

const char kNodeKey = 0;
const char kEventKey = 0;
const char kTargetKey = 0;

namespace {

script::Context::Options contextOptions(bool runtimeCode, bool jit)
{
    script::Context::Options o;
    if (!jit)
        o.jit.mode = script::JitOptions::Mode::Off;  // (also the JIT of regular expressions)
    o.runtimeCode = runtimeCode;  // eval and new Function: pages use them, unless their Content-Security-Policy says no
    o.language = script::Language::JavaScript;
    o.stackLimit = 2000;
    return o;
}

// A node wrapper is collected: the node loses its wrapper, its listeners (their holder is gone) and the holds it
// made as a root. No call into the engine here.
void finalizeNode(void* owner)
{
    Node* node = static_cast<Node*>(owner);
    node->wrapper = nullptr;
    node->heldBy = nullptr;
    node->hasLiveLists = false;
    if (node->hasListeners())
        node->listeners().clear();
    if (!node->parent()) {
        for (Node* n = node->firstChild() ? node->traverseNext(node) : nullptr; n; n = n->traverseNext(node))
            if (n->heldBy == node)
                n->heldBy = nullptr;
    }
    node->deref();
}

void finalizeTarget(void* owner)
{
    ScriptTarget* t = static_cast<ScriptTarget*>(owner);
    t->wrapper = nullptr;
    if (t->hasListeners())
        t->listeners().clear();
    t->deref();
}

void finalizeEvent(void* owner)
{
    Event* e = static_cast<Event*>(owner);
    e->wrapper = nullptr;
    e->payload = nullptr;
    e->hasPayload = false;
    e->deref();
}

Atom atomOf(Document& doc, std::string_view s) { return doc.atoms().intern(s); }

}  // namespace

// ------------------------------------------------------------------------------------------------------ wrappers ---

ScriptGroup::ScriptGroup(bool runtimeCode, bool jit) : ctx(contextOptions(runtimeCode, jit)) {}

namespace {

/// The context of a new document: that of `peer` with a new realm in it, or a new one (also when the context of
/// `peer` has no room for one more realm).
std::shared_ptr<ScriptGroup> groupFor(Bindings::Impl* peer, script::Context::Realm& realm, ScriptHost& host)
{
    if (peer && (realm = peer->ctx.createRealm()) != 0)
        return peer->group;
    return std::make_shared<ScriptGroup>(host.runtimeCodeAllowed(), host.jitAllowed());
}

}  // namespace

Bindings::Impl::Impl(Bindings& b, ScriptHost& h, Impl* peer)
    : self(b), host(h), group(groupFor(peer, realm, h)), ctx(group->ctx), scriptDepth(group->scriptDepth), deadline(group->deadline)
{
    Here here(*this);
    global = ctx.global();
}

Value Bindings::Impl::wrap(Node* node)
{
    if (!node)
        return Value::null();
    if (node->wrapper)
        return Value::fromIdentity(script::Type::Object, node->wrapper);
    node->ref();
    Value w = ctx.native(&kNodeKey, node, finalizeNode, node);
    switch (node->nodeType()) {
    case NodeType::Element: w.setPrototype(protoForElement(*static_cast<Element*>(node))); break;
    case NodeType::Text: w.setPrototype(textProto); break;
    case NodeType::Comment: w.setPrototype(commentProto); break;
    case NodeType::Document: w.setPrototype(documentProto); break;
    case NodeType::DocumentType: w.setPrototype(docTypeProto); break;
    case NodeType::DocumentFragment: w.setPrototype(node->isShadowRoot() ? shadowRootProto : fragmentProto); break;
    }
    node->wrapper = w.identity();
    holdInTree(node);
    if (node->isShadowRoot())
        ctx.holdAt(wrap(static_cast<DocumentFragment*>(node)->host()), w);  // (the host keeps it, with its expandos)
    return w;
}

Value Bindings::Impl::wrap(EventTarget* target)
{
    if (!target)
        return Value::null();
    if (Node* n = target->asNode())
        return wrap(n);
    if (target == windowTarget)
        return global;
    if (target->wrapper)
        return Value::fromIdentity(script::Type::Object, target->wrapper);
    return Value::null();
}

Value Bindings::Impl::wrap(Event* event)
{
    if (!event)
        return Value::null();
    if (event->wrapper)
        return Value::fromIdentity(script::Type::Object, event->wrapper);
    event->ref();
    Value w = ctx.native(&kEventKey, event, finalizeEvent, event);
    w.setPrototype(eventProtos[std::size_t(event->iface)]);
    event->wrapper = w.identity();
    return w;
}

void Bindings::hold(Element& element)
{
    Impl::Here here(*impl_);
    auto& entry = impl_->held[&element];
    if (++entry.second == 1)
        entry.first = impl_->wrap(&element);
}

void Bindings::release(Element& element)
{
    const auto it = impl_->held.find(&element);
    if (it != impl_->held.end() && --it->second.second == 0)
        impl_->held.erase(it);
}

// A new wrapper of a node that is not a root: the root's wrapper holds it.
Value Bindings::Impl::liveList(Node& node, bool elements)
{
    auto fill = [&](Value& list) {
        list.set("length", Value(0));
        for (Node* n = node.firstChild(); n; n = n->nextSibling())
            if (!elements || n->isElement())
                list.push(wrap(n));
    };
    const Value own = wrap(&node);
    LiveLists* entry = nullptr;
    if (node.hasLiveLists) {
        entry = &liveLists.find(&node)->second;
        if (const void* id = elements ? entry->elements : entry->nodes) {
            Value list = Value::fromIdentity(script::Type::Object, id);
            if (!node.document().client)
                fill(list);
            return list;
        }
    } else {
        if (liveLists.size() >= 2 * std::max<std::size_t>(liveListsKept, 64)) {
            for (auto it = liveLists.begin(); it != liveLists.end();)
                it = it->second.node->hasLiveLists ? std::next(it) : liveLists.erase(it);
            liveListsKept = liveLists.size();
        }
        entry = &liveLists.insert_or_assign(&node, LiveLists{Ref<Node>(&node)}).first->second;
        node.hasLiveLists = true;
    }
    Value list = ctx.array();
    list.setPrototype(elements ? collectionProto : nodeListProto);
    fill(list);
    ctx.holdAt(own, list);
    (elements ? entry->elements : entry->nodes) = list.identity();
    return list;
}

void Bindings::Impl::liveListsChanged(Node& parent, Node* added, Node* removed)
{
    if (!parent.hasLiveLists)
        return;
    const LiveLists& entry = liveLists.find(&parent)->second;
    Node* child = added ? added : removed;
    for (const void* id : {entry.nodes, child->isElement() ? entry.elements : nullptr}) {
        if (!id)
            continue;
        const bool elements = id == entry.elements;
        Value list = Value::fromIdentity(script::Type::Object, id);
        std::uint32_t at = 0;
        if (added) {
            for (Node* n = parent.firstChild(); n != added; n = n->nextSibling())
                at += !elements || n->isElement();
            spliceFn.callWithThis(list, {Value(double(at)), Value(0), wrap(added)});
            continue;
        }
        // The node was in the list, so it has a wrapper.
        const std::uint32_t count = list.length();
        while (at < count && list.get(at).identity() != removed->wrapper)
            ++at;
        if (at < count)
            spliceFn.callWithThis(list, {Value(double(at)), Value(1)});
    }
}

void Bindings::Impl::holdInTree(Node* node)
{
    Node* root = node->root();
    if (root == node)
        return;
    Value rootWrapper = wrap(root);
    const Value own = Value::fromIdentity(script::Type::Object, node->wrapper);
    node->heldPlace = ctx.holdAt(rootWrapper, own);
    node->rootPlace = ctx.holdAt(own, rootWrapper);
    node->heldBy = root;
}

// A subtree moved: each wrapper in it goes to the wrapper of its new root.
void Bindings::Impl::rehome(Node& subtree)
{
    Node* root = subtree.root();
    Value rootWrapper;
    for (Node* n = &subtree; n; n = n->traverseNext(&subtree)) {
        if (!n->wrapper || n->heldBy == root)
            continue;
        const Value own = Value::fromIdentity(script::Type::Object, n->wrapper);
        if (n->heldBy) {
            if (n->heldBy->wrapper)
                ctx.unholdAt(Value::fromIdentity(script::Type::Object, n->heldBy->wrapper), n->heldPlace);
            ctx.unholdAt(own, n->rootPlace);
            n->heldBy = nullptr;
        }
        if (n == root)
            continue;
        if (rootWrapper.isNull())
            rootWrapper = wrap(root);
        n->heldPlace = ctx.holdAt(rootWrapper, own);
        n->rootPlace = ctx.holdAt(own, rootWrapper);
        n->heldBy = root;
    }
}

EventTarget* Bindings::Impl::targetOf(const Value& v)
{
    if (void* p = v.nativeHandle(&kNodeKey))
        return static_cast<Node*>(p);
    if (void* p = v.nativeHandle(&kTargetKey))
        return static_cast<ScriptTarget*>(p);
    return nullptr;
}

Node* Bindings::Impl::nodeOf(const Value& v) const { return static_cast<Node*>(v.nativeHandle(&kNodeKey)); }

Element* Bindings::Impl::elementOf(const Value& v) const { return toElement(nodeOf(v)); }

Event* Bindings::Impl::eventOf(const Value& v) { return static_cast<Event*>(v.nativeHandle(&kEventKey)); }

// The object that holds the listeners of a target: its wrapper (the window: a host object of its own).
Value Bindings::Impl::holderOf(EventTarget& target)
{
    if (&target == windowTarget)
        return windowHolder;
    if (Node* n = target.asNode())
        return wrap(n);
    return Value::fromIdentity(script::Type::Object, target.wrapper);
}

// ------------------------------------------------------------------------------------------------- definitions ---

void Bindings::Impl::method(Value& object, std::string_view name, script::NativeFunction fn, int arity)
{
    // (An operation of an interface is enumerable, as an attribute is: code that wraps a class lists them with for-in.
    // A name with two underscores is the engine's own.)
    const bool own = name.size() > 2 && name[0] == '_' && name[1] == '_';
    object.defineProperty(name, ctx.function(name, std::move(fn), arity),
                          own ? script::PropertyFlags::Hidden : script::PropertyFlags::Hidden | script::PropertyFlags::Enumerable);
}

void Bindings::Impl::accessor(Value& object, std::string_view name, script::NativeFunction get, script::NativeFunction set)
{
    Value getter = ctx.function(name, std::move(get));
    Value setter = set ? ctx.function(name, std::move(set), 1) : Value::undefined();
    object.defineAccessor(name, getter, setter, script::PropertyFlags::Configurable | script::PropertyFlags::Enumerable);
}

Value Bindings::Impl::makeClass(std::string_view name, Value& proto, const Value& parentProto, script::NativeFunction ctor)
{
    if (proto.isNull())
        proto = ctx.object();
    if (!parentProto.isNull())
        proto.setPrototype(parentProto);
    std::string n(name);
    if (!ctor)
        ctor = [this, n](CallInfo&) -> Value { throwType("Illegal constructor: " + n); };
    Value c = ctx.function(name, std::move(ctor), 0);
    c.defineProperty("prototype", proto, script::PropertyFlags::None);
    proto.defineProperty("constructor", c, script::PropertyFlags::Hidden);
    global.defineProperty(name, c, script::PropertyFlags::Hidden);
    if (!classNames.empty())
        classNames += ',';
    classNames += n;
    return c;
}

void Bindings::Impl::throwDom(std::string_view name, std::string_view message)
{
    Value ctor = global.get("DOMException");
    Value e = ctor.isFunction() ? ctor.construct({str(message), str(name)}) : ctx.makeException(script::ErrorCode::Exception, message);
    throw script::Exception(script::ErrorCode::Exception, std::string(name) + ": " + std::string(message), e, "");
}

void Bindings::Impl::throwType(std::string_view message) { ctx.fail(script::ErrorCode::TypeError, message); }

// ------------------------------------------------------------------------------------------------------- errors ---

void Bindings::Impl::report(const script::Exception& e)
{
    std::string text = "Uncaught ";
    const Value& v = e.value();
    if (v.isObject() && v.isError()) {
        const std::string stack = v.get("stack").isString() ? v.get("stack").toString() : std::string();
        text += v.toString();
        if (!stack.empty() && stack.find(v.toString()) == std::string::npos)
            text += "\n" + stack;
        else if (!stack.empty())
            text = "Uncaught " + stack;
    } else {
        text += v.isNull() ? std::string(e.what()) : v.inspect();
    }
    if (!e.stack().empty() && text.find(e.stack()) == std::string::npos && !(v.isObject() && v.isError()))
        text += "\n" + e.stack();
    host.consoleMessage(ConsoleLevel::Error, text);
    if (reporting || !windowTarget)
        return;
    // window.onerror and the error event.
    reporting = true;
    Ref<Event> ev(new Event(atomOf(host.document(), "error"), EventInterface::ErrorEvent));
    ev->cancelable = true;
    ev->message = DomString(v.isObject() && v.isError() ? "Uncaught " + v.toString() : text);
    Value w = wrap(ev.get());  // (keeps the payload's holder while the event runs)
    setPayload(*ev, v);
    dispatchEvent(*windowTarget, *ev, &self);
    reporting = false;
    if (!ev->defaultPrevented)
        host.uncaughtError(std::string(ev->message.view()));
}

void Bindings::Impl::reportError(std::string_view message) { host.consoleMessage(ConsoleLevel::Error, message); }

void Bindings::Impl::microtaskCheckpoint()
{
    // Only with no script on the stack (a checkpoint counts as script): a microtask that dispatches an event, or a
    // script that makes the page fire one (a click(), an image's load), comes back here; the checkpoint that runs
    // when the outer script ends runs the rest.
    if (scriptDepth > 0)
        return;
    enter();
    for (int round = 0; round < 1000 && ctx.hasPendingJobs(); ++round)
        guarded([&] { ctx.runJobs(); });
    leave();
}

// ------------------------------------------------------------------------------------------------------- events ---

void Bindings::Impl::setPayload(Event& event, const Value& payload)
{
    Value w = wrap(&event);
    if (event.hasPayload && event.payload)
        ctx.unholdAt(w, event.payloadPlace);
    event.payloadType = std::uint8_t(payload.type());
    event.payload = payload.identity();
    event.hasPayload = true;
    if (payload.isReference())
        event.payloadPlace = ctx.holdAt(w, payload);
    else {
        // A primitive has no cell: keep it as a property of the wrapper.
        w.defineProperty("__payload", payload, script::PropertyFlags::Writable | script::PropertyFlags::Configurable);
        event.payload = nullptr;
    }
}

Value Bindings::Impl::payloadOf(Event& event)
{
    if (!event.hasPayload)
        return Value::null();
    if (event.payload)
        return Value::fromIdentity(script::Type(event.payloadType), event.payload);
    if (event.wrapper)
        return Value::fromIdentity(script::Type::Object, event.wrapper).get("__payload");
    return Value::null();
}

bool Bindings::Impl::fire(EventTarget& target, std::string_view type, bool bubbles, bool cancelable)
{
    Ref<Event> ev(new Event(atomOf(host.document(), type)));
    ev->bubbles = bubbles;
    ev->cancelable = cancelable;
    ev->isTrusted = true;
    return dispatchEvent(target, *ev, &self);
}

void Bindings::Impl::addListener(EventTarget& target, Atom type, const Value& callback, bool capture, bool once,
                                 bool passive, bool attribute)
{
    if (!attribute) {
        if (!callback.isObject())
            return;
        for (const Listener& l : target.listeners())
            if (!l.removed && !l.attribute && l.type == type && l.capture == capture && l.callback == callback.identity())
                return;
    }
    Listener l;
    l.type = type;
    l.capture = capture;
    l.once = once;
    l.passive = passive;
    l.attribute = attribute;
    if (callback.isObject()) {
        l.callback = callback.identity();
        l.valueType = std::uint8_t(callback.type());
        l.place = ctx.holdAt(holderOf(target), callback);
    }
    target.listeners().push(l);
}

Value Bindings::Impl::attributeHandler(EventTarget& target, Atom type)
{
    if (!target.hasListeners())
        return Value::null();
    for (Listener& l : target.listeners()) {
        if (l.removed || !l.attribute || l.type != type)
            continue;
        if (!l.callback) {
            Element* e = toElement(target.asNode());
            if (!e && &target == windowTarget)
                e = host.document().body();
            if (e) {
                const std::string name = "on" + std::string(type.view());
                return compileHandler(e, target, e->document().atoms().intern(name), e->attribute(e->document().atoms().intern(name)));
            }
            return Value::null();
        }
        return Value::fromIdentity(script::Type(l.valueType), l.callback);
    }
    return Value::null();
}

void Bindings::Impl::setAttributeHandler(EventTarget& target, Atom type, const Value& handler)
{
    if (target.hasListeners()) {
        for (Listener& l : target.listeners()) {
            if (l.removed || !l.attribute || l.type != type)
                continue;
            if (l.callback)
                ctx.unholdAt(holderOf(target), l.place);
            l.callback = nullptr;
            if (!handler.isObject()) {
                l.removed = true;
                if (!dispatching())
                    compactListeners(target);
                return;
            }
            l.callback = handler.identity();
            l.valueType = std::uint8_t(handler.type());
            l.place = ctx.holdAt(holderOf(target), handler);
            return;
        }
    }
    if (handler.isObject())
        addListener(target, type, handler, false, false, false, true);
}

// An "on*" attribute's code as a function. The function is kept as the listener's callback.
Value Bindings::Impl::compileHandler(Element* element, EventTarget& target, Atom attribute, std::string_view body)
{
    const Atom type = handlerEventType(element->document(), attribute.view());
    const bool isError = &target == windowTarget && type.view() == "error";
    std::string source = "(function(" + std::string(isError ? "event, source, lineno, colno, error" : "event") +
                         ") {\n" + std::string(body) + "\n})";
    Value fn;
    if (!host.inlineHandlerAllowed())
        return Value::null();
    if (!guarded([&] { fn = ctx.eval(source, "on" + std::string(type.view()), script::Language::JavaScript); }))
        return Value::null();
    for (Listener& l : target.listeners()) {
        if (l.removed || !l.attribute || l.type != type)
            continue;
        if (l.callback)
            ctx.unholdAt(holderOf(target), l.place);
        l.callback = fn.identity();
        l.valueType = std::uint8_t(fn.type());
        l.place = ctx.holdAt(holderOf(target), fn);
    }
    return fn;
}

void Bindings::invoke(EventTarget& currentTarget, Event& event, Listener& listener)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Value callback;
    if (listener.callback) {
        callback = Value::fromIdentity(script::Type(listener.valueType), listener.callback);
    } else if (listener.attribute) {
        callback = d.attributeHandler(currentTarget, listener.type);
    }
    if (!callback.isObject())
        return;
    Value thisValue = d.wrap(&currentTarget);
    Value ev = d.wrap(&event);
    Value outerEvent = d.currentEvent;
    Node* targetNode = currentTarget.asNode();
    d.currentEvent = targetNode && targetNode->root()->isShadowRoot() ? Value::undefined() : ev;
    d.enter();
    d.guarded([&] {
        Value result;
        if (callback.isFunction()) {
            if (listener.attribute && event.iface == EventInterface::ErrorEvent && &currentTarget == d.windowTarget) {
                Value error = d.payloadOf(event);
                result = callback.callWithThis(thisValue, {d.str(event.message.view()), d.str(event.filename.view()),
                                                           Value(event.lineno), Value(event.colno), error});
                if (result.isBool() && result.toBool())
                    event.defaultPrevented = true;
            } else {
                result = callback.callWithThis(thisValue, {ev});
            }
        } else {
            Value handle = callback.get("handleEvent");
            if (handle.isFunction())
                handle.callWithThis(callback, {ev});
        }
        // An attribute handler that returns false cancels the event (beforeunload aside).
        if (listener.attribute && result.isBool() && !result.toBool() && event.cancelable)
            event.defaultPrevented = true;
    });
    d.currentEvent = outerEvent;
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
}

void Bindings::releaseListener(EventTarget& target, Listener& listener)
{
    if (listener.callback)
        impl_->ctx.unholdAt(impl_->holderOf(target), listener.place);
    listener.callback = nullptr;
}

bool Bindings::dispatch(EventTarget& target, Event& event) { return dispatchEvent(target, event, this); }

Value Bindings::Impl::rawFiles(const std::vector<WebFile>& files)
{
    Value list = ctx.array();
    for (const WebFile& f : files) {
        Value bytes = ctx.newArrayBuffer(f.data ? f.data->size() : 0);
        if (f.data && !f.data->empty())
            std::memcpy(bytes.bytes().data, f.data->data(), f.data->size());
        Value entry = ctx.array();
        entry.push(str(f.name));
        entry.push(str(f.type));
        entry.push(Value(f.lastModified));
        entry.push(bytes);
        list.push(entry);
    }
    return list;
}

bool Bindings::dispatchDrag(EventTarget& target, Event& event, const std::vector<std::string>& types, const std::vector<WebFile>* files)
{
    Impl& d = *impl_;
    Value transfer, holder;  // (they stay while the event runs)
    d.guarded([&] {
        Value list;
        if (files) {
            list = d.rawFiles(*files);
        } else {
            list = d.ctx.array();
            for (const std::string& type : types)
                list.push(d.str(type));
        }
        transfer = d.makeDataTransfer.call({list, Value(files != nullptr)});
        holder = d.wrap(&event);
        d.setPayload(event, transfer);
    });
    bool taken = !dispatch(target, event);
    if (taken && !files)
        d.guarded([&] { taken = transfer.isObject() && transfer.get("dropEffect").toString() != "none"; });
    return taken;
}

bool Bindings::dispatchPaste(EventTarget& target, Event& event, const std::string& text, const std::vector<WebFile>& files)
{
    Impl& d = *impl_;
    Value transfer, holder;  // (they stay while the event runs)
    d.guarded([&] {
        transfer = d.makeDataTransfer.call({d.rawFiles(files), Value(true)});
        if (!text.empty())
            transfer.invoke("setData", {d.str("text/plain"), d.str(text)});
        holder = d.wrap(&event);
        d.setPayload(event, transfer);
    });
    return dispatch(target, event);
}

void Bindings::filesChanged(Element& input)
{
    impl_->guarded([&] { impl_->wrap(&input).defineProperty("__fileList", Value::undefined(), script::PropertyFlags::Hidden); });
}

void Bindings::keepElement(Element* element) { impl_->keptElement = element ? impl_->wrap(element) : Value(); }
void Bindings::collectGarbage() { impl_->ctx.collectGarbage(); }

void Bindings::setPayloadJson(Event& event, std::string_view json)
{
    Impl& d = *impl_;
    Value v;
    if (!json.empty() && d.guarded([&] { v = d.ctx.parseJson(json); }))
        d.setPayload(event, v);
}

EventTarget& Bindings::window() { return *impl_->windowTarget; }

Atom handlerEventType(Document& doc, std::string_view name)
{
    static const char* const kHandlers[] = {
        "abort", "animationend", "animationiteration", "animationstart", "auxclick", "beforeinput", "beforeunload",
        "blur", "cancel", "change", "click", "close", "contextmenu", "copy", "cut", "dblclick", "drag", "dragend",
        "dragenter", "dragleave", "dragover", "dragstart", "drop", "error", "focus", "focusin", "focusout",
        "hashchange", "input", "invalid", "keydown", "keypress", "keyup", "load", "loadend", "loadstart", "message",
        "mousedown", "mouseenter", "mouseleave", "mousemove", "mouseout", "mouseover", "mouseup", "offline", "online",
        "pagehide", "pageshow", "paste", "pointercancel", "pointerdown", "pointerenter", "pointerleave", "pointermove",
        "pointerout", "pointerover", "pointerup", "popstate", "progress", "reset", "resize", "scroll", "scrollend",
        "select", "selectionchange", "storage", "submit", "toggle",
        "transitionend", "unhandledrejection", "unload", "wheel", "visibilitychange", "readystatechange",
        "DOMContentLoaded", "timeout",
        "canplay", "canplaythrough", "durationchange", "emptied", "ended", "loadeddata", "loadedmetadata",
        "pause", "play", "playing", "ratechange", "seeked", "seeking", "stalled", "suspend", "timeupdate", "volumechange",
        "waiting",
    };
    if (name.size() < 3 || !startsWithIgnoringCase(name, "on"))
        return Atom();
    const std::string_view rest = name.substr(2);
    for (const char* h : kHandlers)
        if (equalsIgnoringCase(rest, h))
            return doc.atoms().intern(h);
    return Atom();
}

// The "on*" attributes of the body that are the window's handlers.
static bool isWindowHandler(std::string_view type)
{
    static const char* const kWindow[] = {"load", "unload", "beforeunload", "resize", "scroll", "popstate",
                                          "hashchange", "message", "storage", "online", "offline", "pagehide",
                                          "pageshow", "error", "focus", "blur"};
    for (const char* w : kWindow)
        if (type == w)
            return true;
    return false;
}

void Bindings::attributeChanged(Element& element, Atom name, const std::string* oldValue)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    if (CustomElementDefinition* def = d.definitionFor(element); def && !def->attributeChanged.isNull() && element.wrapper && element.customState() == CustomState::Custom &&
        std::find(def->observedAttributes.begin(), def->observedAttributes.end(), name) != def->observedAttributes.end()) {
        Value w = d.wrap(&element);
        Value old = oldValue ? d.str(*oldValue) : Value::null();
        Value now = element.hasAttribute(name) ? d.str(element.attribute(name)) : Value::null();
        d.enter();
        d.guarded([&] { def->attributeChanged.callWithThis(w, {d.atomValue(name), old, now}); });
        d.leave();
    }
    d.attributeMutated(element, name, oldValue);
    if (name == names::slot && element.parent())
        d.slotsMayChange(*element.parent(), nullptr);
    else if (name == names::name && element.hasTag(names::slot) && element.parent())
        d.slotsMayChange(*element.parent(), &element);
    const Atom type = handlerEventType(element.document(), name.view());
    if (type.empty())
        return;
    EventTarget* target = &element;
    if (element.hasTag(names::body) && isWindowHandler(type.view()))
        target = d.windowTarget;
    // The handler compiles again on use (or goes, with its attribute).
    if (!element.hasAttribute(name)) {
        d.setAttributeHandler(*target, type, Value::null());
        return;
    }
    bool found = false;
    if (target->hasListeners()) {
        for (Listener& l : target->listeners()) {
            if (l.removed || !l.attribute || l.type != type)
                continue;
            found = true;
            if (l.callback)
                d.ctx.unholdAt(d.holderOf(*target), l.place);
            l.callback = nullptr;
        }
    }
    if (!found)
        d.addListener(*target, type, Value::null(), false, false, false, true);
}

void Bindings::nodeInserted(Node& node)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    d.rehome(node);
    if (node.parent())
        d.liveListsChanged(*node.parent(), &node, nullptr);
    for (Node* n = &node; n; n = n->traverseNext(&node)) {
        Element* e = toElement(n);
        if (!e)
            continue;
        for (const Attribute& a : e->attributes()) {
            if (a.name.view().size() > 2 && a.name.view()[0] == 'o' && a.name.view()[1] == 'n') {
                // Only once per handler: an existing attribute listener stays.
                const Atom type = handlerEventType(e->document(), a.name.view());
                if (type.empty())
                    continue;
                EventTarget* target = e->hasTag(names::body) && isWindowHandler(type.view()) ? static_cast<EventTarget*>(d.windowTarget) : e;
                bool found = false;
                if (target->hasListeners())
                    for (const Listener& l : target->listeners())
                        found |= !l.removed && l.attribute && l.type == type;
                if (!found)
                    d.addListener(*target, type, Value::null(), false, false, false, true);
            }
        }
    }
    if (node.isConnected())
        d.connected(node, true);
    if (node.parent()) {
        d.childListChanged(*node.parent(), &node, nullptr);
        d.slotsMayChange(*node.parent(), &node);
    }
}

void Bindings::nodeRemoved(Node& node, Node& oldParent)
{
    Impl::Here here(*impl_);
    impl_->rehome(node);
    impl_->liveListsChanged(oldParent, nullptr, &node);
    if (oldParent.isConnected())
        impl_->connected(node, false);
    impl_->childListChanged(oldParent, nullptr, &node);
    impl_->slotsMayChange(oldParent, &node);
}

void Bindings::Impl::noteSlots(Node& shadowRoot)
{
    for (Node* n = shadowRoot.firstChild(); n; n = n->traverseNext(&shadowRoot)) {
        Element* e = toElement(n);
        if (!e || !e->hasTag(names::slot))
            continue;
        if (std::none_of(slotsToCheck.begin(), slotsToCheck.end(), [&](const Ref<Element>& s) { return s.get() == e; }))
            slotsToCheck.emplace_back(e);
    }
    if (slotsToCheck.empty() || slotCheckQueued)
        return;
    slotCheckQueued = true;
    ctx.enqueueMicrotask(checkSlots);
}

void Bindings::Impl::slotsMayChange(Node& parent, Node* changed)
{
    // The children of a host: the slots of its shadow tree show other nodes.
    if (Element* host = toElement(&parent); host && host->shadowRoot())
        noteSlots(*host->shadowRoot());
    // A slot that came into a shadow tree or left it: the first slot of a name can be another one.
    if (!changed)
        return;
    Node* root = &parent;
    while (root->parent())
        root = root->parent();
    if (!root->isShadowRoot())
        return;
    for (Node* n = changed; n; n = n->traverseNext(changed))
        if (Element* e = toElement(n); e && e->hasTag(names::slot)) {
            noteSlots(*root);
            return;
        }
}

void Bindings::characterDataChanged(CharacterData& node, const std::string& oldValue)
{
    Impl::Here here(*impl_);
    impl_->characterDataChanged(node, oldValue);
}

void Bindings::layoutDone()
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Value fn = d.global.get("__layoutDone");
    if (fn.isFunction()) {
        d.enter();
        d.guarded([&] { fn.call({}); });
        d.leave();
        d.microtaskCheckpoint();
    }
}

// --------------------------------------------------------------------------------------------- custom elements ---

CustomElementDefinition* Bindings::Impl::definitionFor(const Element& element)
{
    if (definitions.empty() || element.localName().view().find('-') == std::string_view::npos)
        return nullptr;
    const auto it = definitionNames.find(element.localName().view());
    return it != definitionNames.end() ? it->second : nullptr;
}

void Bindings::Impl::upgrade(Element& element)
{
    CustomElementDefinition* def = definitionFor(element);
    if (!def || (element.wrapper && element.customState() != CustomState::None))
        return;
    Value w = wrap(&element);
    // The constructor runs on the element's wrapper: HTMLElement() hands it back (see installNodes).
    Element* savedElement = std::exchange(upgrading, &element);
    CustomElementDefinition* savedDefinition = std::exchange(upgradingAs, def);
    w.setPrototype(def->prototype);
    const bool made = guarded([&] { def->constructor.construct({}); });
    upgrading = savedElement;
    upgradingAs = savedDefinition;
    // (The state counts, not the prototype: a constructor can give the element another one, as the adapter of
    // Polymer for ES5 classes does.)
    element.setCustomState(made ? CustomState::Custom : CustomState::Failed);
    if (made && !def->attributeChanged.isNull()) {
        for (Atom a : def->observedAttributes) {
            if (!element.hasAttribute(a))
                continue;
            guarded([&] { def->attributeChanged.callWithThis(w, {atomValue(a), Value::null(), str(element.attribute(a))}); });
        }
    }
}

void Bindings::Impl::upgradeTree(Node& root)
{
    if (definitions.empty())
        return;
    std::vector<Ref<Element>> list;  // (a constructor can change the tree)
    for (Node* n = &root; n; n = n->traverseNextShadowIncluding(&root))
        if (Element* e = toElement(n); e && definitionFor(*e))
            list.emplace_back(e);
    for (const Ref<Element>& e : list)
        upgrade(*e);
}

void Bindings::Impl::connected(Node& subtree, bool isConnected)
{
    if (definitions.empty())
        return;
    std::vector<Ref<Element>> list;  // (a callback can remove the others)
    for (Node* n = &subtree; n; n = n->traverseNextShadowIncluding(&subtree)) {
        Element* e = toElement(n);
        if (!e || !definitionFor(*e))
            continue;
        const bool custom = e->customState() == CustomState::Custom && (e->wrapper || !isConnected);
        if (custom)
            reactions[e].push_back(isConnected);
        if (custom || isConnected)
            list.emplace_back(e);
    }
    for (const Ref<Element>& e : list)
        react(*e);
}

void Bindings::Impl::react(Element& element)
{
    if (!element.wrapper || element.customState() == CustomState::None) {
        const bool isConnected = element.isConnected();
        upgrade(element);
        if (isConnected)
            connectedCallback(element, true);
    }
    for (auto it = reactions.find(&element); it != reactions.end(); it = reactions.find(&element)) {
        const bool isConnected = it->second.front();
        it->second.erase(it->second.begin());
        if (it->second.empty())
            reactions.erase(it);
        connectedCallback(element, isConnected);
    }
}

void Bindings::Impl::connectedCallback(Element& element, bool isConnected)
{
    const CustomElementDefinition* def = definitionFor(element);
    if (!def || element.customState() != CustomState::Custom)
        return;
    if (const Value& cb = isConnected ? def->connected : def->disconnected; !cb.isNull())
        guarded([&] { cb.callWithThis(wrap(&element), {}); });
}

// --------------------------------------------------------------------------------------------- scripts, modules ---

Bindings::Bindings(ScriptHost& host, const std::vector<std::string>& messageHandlers)
    : impl_(std::make_unique<Impl>(*this, host, host.scriptPeer() ? host.scriptPeer()->impl_.get() : nullptr))
{
    Impl& d = *impl_;
    Impl::Here here(d);
    if (!d.group->first)
        d.setUpContext();
    d.installEvents();
    d.installNodes();
    d.installCanvas();
    d.installTimers();
    d.installWorkers();
    d.installCrypto();
    d.installWindow(messageHandlers);
}

// What the context reports goes to the bindings that made it (the top document of the frames that share it), while
// they live.
void Bindings::Impl::setUpContext()
{
    ScriptGroup* g = group.get();
    g->first = this;
    ctx.setPrintHandler([g](std::string_view text, bool isError) {
        std::string_view t = text;
        if (!t.empty() && t.back() == '\n')
            t.remove_suffix(1);
        if (g->first)
            g->first->host.consoleMessage(isError ? ConsoleLevel::Error : ConsoleLevel::Log, t);
    });
    ctx.setUnhandledRejectionHandler([g](const Value& reason) {
        if (!g->first)
            return;
        Impl& d = *g->first;
        // The unhandledrejection event first: a page that cancels it has handled the rejection.
        if (d.windowTarget) {
            Ref<Event> ev(new Event(atomOf(d.host.document(), "unhandledrejection"), EventInterface::PromiseRejectionEvent));
            ev->cancelable = true;
            Value w = d.wrap(ev.get());  // (keeps the payload's holder while the event runs)
            d.setPayload(*ev, reason);
            dispatchEvent(*d.windowTarget, *ev, &d.self);
            if (ev->defaultPrevented)
                return;
        }
        std::string text = reason.isObject() && reason.isError() ? reason.toString() : reason.inspect();
        if (reason.isObject() && reason.isError() && reason.get("stack").isString()) {
            const std::string stack = reason.get("stack").toString();
            text = stack.find(text) == std::string::npos ? text + "\n" + stack : stack;
        }
        d.host.consoleMessage(ConsoleLevel::Error, "Unhandled promise rejection: " + text);
    });
    ctx.setJobErrorHandler([g](const Value& error) {
        if (g->first)
            g->first->host.consoleMessage(ConsoleLevel::Error,
                                          "Uncaught " + (error.isObject() && error.isError() ? error.toString() : error.inspect()));
    });
    // A ShadowRealm gets the modules of the page's origin: importValue loads them into a module map of that realm.
    // (The realm has no other object of the host. Module URLs are relative to the first document of the context.)
    ctx.setShadowRealmHandler([g](script::Context::Realm realm) {
        if (!g->first)
            return;
        Impl* d = g->first;
        Value moduleObject = d->ctx.object();
        moduleObject.set("import", d->ctx.function("import", [g, realm](CallInfo& c) -> Value {
            if (!g->first)
                return Value::undefined();
            return g->first->importModule(c.arg(0).toString(), g->first->host.document().url, realm);
        }, 1));
        d->ctx.global().defineProperty("%module", moduleObject, script::PropertyFlags::Hidden);
    });
    // A script that runs too long stops: a page must not hang the browser.
    ctx.setInterruptHandler([g]() { return g->deadline > 0 && monotonicMilliseconds() > g->deadline; });
}

Bindings::~Bindings()
{
    Impl& d = *impl_;
    *d.alive = false;
#if WEBKIT_WITH_WEB_AUDIO
    d.stopSounds();
    d.decodes.clear();
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    d.streamCalls.clear();
#endif
#if WEBKIT_WITH_GEOLOCATION
    d.stopWatches();
#endif
#if WEBKIT_WITH_GEOLOCATION || WEBKIT_WITH_NOTIFICATIONS
    d.serviceCalls.clear();
#endif
#if WEBKIT_WITH_SERVICE_WORKERS
    d.workerReplies.clear();
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    d.leaveSharedWorkers();
#endif
#if WEBKIT_WITH_WEBRTC
    d.closePeers();
#endif
    // The workers hold values of this context.
    d.workers.clear();
    ScriptTarget* window = d.windowTarget;
    for (auto& t : d.timers)
        d.host.platform().runLoop().cancelTimer(t.second.platformId);
    d.timers.clear();
    d.frameCallbacks.clear();
    d.definitionNames.clear();
    d.definitions.clear();
    d.whenDefined.clear();
    d.modules.clear();
    for (MutationObserverState* o : d.observers)
        o->impl = nullptr;
    d.observers.clear();
    d.releaseCanvases();
    // The window's listeners belong to the context that goes now.
    if (d.windowTarget->hasListeners())
        d.windowTarget->listeners().clear();
    if (Document* doc = &d.host.document(); doc->window == d.windowTarget)
        doc->window = nullptr;
    d.global = Value();
    d.windowHolder = Value();
    // The context goes with the last document that has a realm in it: the finalizers let go of nodes, events and
    // targets. Before that the realm retires: a script of another frame that kept a function of this document can still
    // call one of the language or of a script; one of the browser throws a TypeError (its native code is of these
    // bindings).
    const std::shared_ptr<ScriptGroup> group = d.group;
    const script::Context::Realm realm = d.realm;
    if (group->first == &d)
        group->first = nullptr;
    impl_.reset();
    if (realm)
        group->ctx.retireRealm(realm);
    window->deref();
}

script::Context& Bindings::context() { return impl_->ctx; }

bool Bindings::inUseByOthers() const { return impl_->group.use_count() > 1 && impl_->scriptDepth > 0; }

void Bindings::runScript(std::string_view source, std::string_view url, Element* currentScript, script::ParsedScript parsed)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Element* saved = d.currentScript;
    d.currentScript = currentScript;
    d.enter();
    d.guarded([&] { d.ctx.eval(source, url.empty() ? std::string_view("<script>") : url, std::move(parsed)); });
    d.leave();
    // The microtasks run before currentScript goes back (HTML: "clean up after running script" comes first).
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
    d.currentScript = saved;
}

bool Bindings::evaluate(std::string_view source, std::string& json, std::string& error)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    bool ok = false;
    d.enter();
    try {
        Value v = d.ctx.eval(source, "<evaluate>", script::Language::JavaScript);
        json = v.isUndefined() ? std::string() : v.toJson();
        ok = true;
    } catch (const script::Exception& e) {
        error = e.value().isObject() ? e.value().toString() : e.what();
    } catch (const script::Error& e) {
        error = e.what();
    }
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
    return ok;
}

void Bindings::runMicrotasks() { impl_->microtaskCheckpoint(); }

namespace {

/// The specifier as a URL when it is one ("https:...", "/x", "./x", "../x"); invalid for a bare specifier ("react").
Url urlLikeSpecifier(const std::string& specifier, const Url& base)
{
    if (specifier.rfind("/", 0) == 0 || specifier.rfind("./", 0) == 0 || specifier.rfind("../", 0) == 0)
        return Url::parse(specifier, &base);
    Url absolute = Url::parse(specifier);
    return absolute.valid ? absolute : Url();
}

/// The entry of `map` for `specifier`: an exact key, or the longest key that ends in "/" and starts it.
bool matchSpecifier(const Bindings::Impl::SpecifierMap& map, const std::string& specifier, Url& out)
{
    for (const auto& [key, value] : map) {
        if (key == specifier) {
            out = Url::parse(value);
            return true;
        }
        if (!key.empty() && key.back() == '/' && specifier.size() > key.size() && specifier.compare(0, key.size(), key) == 0) {
            out = Url::parse(value + specifier.substr(key.size()));
            return true;
        }
    }
    return false;
}

void addSpecifierMap(const json::Json& object, const Url& base, Bindings::Impl::SpecifierMap& map)
{
    for (const auto& [key, value] : object.asObject()) {
        if (!value.isString() || key.empty())
            continue;
        const Url keyUrl = urlLikeSpecifier(key, base);
        const std::string normalized = keyUrl.valid ? keyUrl.href() : key;
        const Url target = urlLikeSpecifier(value.asString(), base);
        if (!target.valid || (normalized.back() == '/' && target.href().back() != '/'))
            continue;
        if (std::any_of(map.begin(), map.end(), [&](const auto& e) { return e.first == normalized; }))
            continue;  // (an earlier map has it)
        map.emplace_back(normalized, target.href());
    }
    std::stable_sort(map.begin(), map.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
}

}  // namespace

Url Bindings::Impl::resolveSpecifier(const std::string& specifier, const Url& base) const
{
    const Url asUrl = urlLikeSpecifier(specifier, base);
    const std::string normalized = asUrl.valid ? asUrl.href() : specifier;
    const std::string from = base.href();
    Url out;
    for (const auto& [prefix, map] : scopes)
        if ((from == prefix || (prefix.back() == '/' && from.compare(0, prefix.size(), prefix) == 0)) &&
            matchSpecifier(map, normalized, out))
            return out;
    if (matchSpecifier(imports, normalized, out))
        return out;
    return asUrl;
}

bool Bindings::addImportMap(std::string_view text, const Url& base)
{
    json::Json map;
    std::string error;
    if (!json::Json::parse(text, map, error) || !map.isObject()) {
        impl_->reportError("The import map is not a JSON object" + (error.empty() ? std::string() : ": " + error));
        return false;
    }
    if (const json::Json* imports = map.find("imports"); imports && imports->isObject())
        addSpecifierMap(*imports, base, impl_->imports);
    if (const json::Json* scopes = map.find("scopes"); scopes && scopes->isObject()) {
        for (const auto& [prefix, entries] : scopes->asObject()) {
            const Url scope = Url::parse(prefix, &base);
            if (!scope.valid || !entries.isObject())
                continue;
            auto it = std::find_if(impl_->scopes.begin(), impl_->scopes.end(), [&](const auto& e) { return e.first == scope.href(); });
            if (it == impl_->scopes.end())
                it = impl_->scopes.insert(impl_->scopes.end(), {scope.href(), {}});
            addSpecifierMap(entries, base, it->second);
        }
        // The most specific scope first.
        std::stable_sort(impl_->scopes.begin(), impl_->scopes.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    }
    return true;
}

Bindings::Impl::Module* Bindings::Impl::module(const Url& url, script::Context::Realm shadowRealm)
{
    // The module map is keyed by the whole URL, the fragment included (an inline module of the page has one). Each
    // ShadowRealm has its own modules.
    const std::string key = (shadowRealm ? std::to_string(shadowRealm) + " " : std::string()) + url.href();
    auto it = modules.find(key);
    if (it != modules.end())
        return it->second.get();
    auto m = std::make_unique<Module>();
    m->url = url;
    m->shadowRealm = shadowRealm;
    Module* p = m.get();
    modules.emplace(key, std::move(m));
    return p;
}

bool Bindings::Impl::compileModule(Module& m)
{
    if (m.json)
        return true;
    return guarded([&] {
        std::optional<script::Context::RealmScope> scope;
        if (m.shadowRealm)
            scope.emplace(ctx, m.shadowRealm);
        script::Assembly a = ctx.compileModule(m.source, m.url.href(), m.info, {}, script::Language::JavaScript);
        m.function = ctx.run(a);
    });
}

// Fetch every module of the graph that is not here yet; then `done`. Modules start to load in parallel.
void Bindings::Impl::loadGraph(Module* root, std::function<void(bool ok)> done)
{
    struct Graph
    {
        int pending = 0;
        bool ok = true;
        std::function<void(bool)> done;
        std::unordered_set<Module*> seen;
    };
    auto graph = std::make_shared<Graph>();
    graph->done = std::move(done);
    auto alive = this->alive;
    std::shared_ptr<std::function<void(Module*)>> visit = std::make_shared<std::function<void(Module*)>>();
    auto finishOne = [graph, visit]() {
        if (--graph->pending == 0) {
            *visit = nullptr;
            auto d = std::move(graph->done);
            d(graph->ok);
        }
    };
    // After a module is compiled: its requests.
    auto expand = [this, visit](Module* m) {
        if (m->json || m->failed)
            return;
        m->requests.clear();
        for (const auto& r : m->info.requests) {
            Url u = resolveSpecifier(r.specifier, m->url);
            if (!u.valid) {
                reportError("Cannot resolve module " + r.specifier + " from " + m->url.href());
                m->failed = true;
                continue;
            }
            Module* child = module(u, m->shadowRealm);
            child->json = r.type == "json";
            m->requests.push_back(child);
            (*visit)(child);
        }
    };
    *visit = [this, graph, alive, expand, finishOne, visit](Module* m) {
        if (m->evaluated || !graph->seen.insert(m).second)
            return;
        if (m->ready) {
            // Loaded by another graph: its requests may still be on their way.
            for (Module* r : m->requests)
                (*visit)(r);
            return;
        }
        if (m->fetched) {
            // Another graph loads it: wait for it, then for its requests.
            ++graph->pending;
            m->waiters.push_back([m, visit, finishOne] {
                for (Module* r : m->requests)
                    if (*visit)
                        (*visit)(r);
                finishOne();
            });
            return;
        }
        m->fetched = true;  // (on its way)
        ++graph->pending;
        // Ready: this graph goes on with its requests, and the graphs that wait for it too.
        auto readied = [m, expand]() {
            m->ready = true;
            expand(m);
            auto waiters = std::move(m->waiters);
            for (auto& w : waiters)
                w();
        };
        if (!m->source.empty()) {
            if (!compileModule(*m)) {
                m->failed = true;
                graph->ok = false;
            }
            readied();
            finishOne();
            return;
        }
        ResourceRequest rq;
        rq.url = m->url;
        rq.blocked = host.checkRequest(rq.url, "script");
        rq.firstParty = host.firstParty();
        rq.headers.emplace_back("Accept", m->json ? "application/json" : "*/*");
#if WEBKIT_WITH_SERVICE_WORKERS
        rq.moduleScript = true;
#endif
        host.loader().load(std::move(rq), [this, alive, m, graph, readied, finishOne](ResourceResponse&& r) {
            if (!*alive)
                return;
            if (!r.ok() || (!m->json && refusedByNosniff(r, true))) {
                reportError("Failed to load module " + m->url.href() +
                            (r.error.empty() ? r.ok() ? ": its type is not a JavaScript type (X-Content-Type-Options: nosniff)" : "" : ": " + r.error));
                m->failed = true;
                graph->ok = false;
            } else {
                m->source = decodeText(r.body, r.charset, false);
                if (!compileModule(*m)) {
                    m->failed = true;
                    graph->ok = false;
                }
            }
            readied();
            finishOne();
        });
    };
    ++graph->pending;
    (*visit)(root);
    finishOne();
}

bool Bindings::Impl::evaluateModule(Module& m)
{
    if (m.evaluated)
        return !m.failed;
    m.evaluated = true;
    // (The objects of a module of a ShadowRealm are of that realm.)
    std::optional<script::Context::RealmScope> scope;
    if (m.shadowRealm)
        scope.emplace(ctx, m.shadowRealm);
    if (m.ns.isNull()) {
        m.ns = ctx.object();
        m.ns.setPrototype(Value::null());
    }
    if (m.failed)
        return false;
    if (m.json) {
        Value v;
        if (!guarded([&] { v = ctx.parseJson(m.source); }))
            return false;
        m.ns.set("default", v);
        return true;
    }
    for (Module* r : m.requests) {
        if (r->ns.isNull()) {
            r->ns = ctx.object();
            r->ns.setPrototype(Value::null());
        }
        if (!evaluateModule(*r)) {
            m.failed = true;
            return false;
        }
    }
    Value moduleObject = ctx.function("module", [](CallInfo&) -> Value { return Value::undefined(); });
    Value ns = m.ns;
    moduleObject.set("export", ctx.function("export", [ns](CallInfo& c) -> Value {
        Value list = c.arg(0);
        const std::uint32_t n = list.length();
        Value nsCopy = ns;
        for (std::uint32_t i = 0; i + 1 < n; i += 2)
            nsCopy.defineAccessor(list.get(i).toString(), list.get(i + 1), Value::undefined(), script::PropertyFlags::Enumerable);
        return Value::undefined();
    }));
    const Url base = m.url;
    const script::Context::Realm shadowRealm = m.shadowRealm;
    moduleObject.set("import", ctx.function("import", [this, base, shadowRealm](CallInfo& c) -> Value {
        return importModule(c.arg(0).toString(), base, shadowRealm);
    }, 1));
    Value meta = ctx.object();
    meta.set("url", str(m.url.href()));
    meta.set("resolve", ctx.function("resolve", [this, base](CallInfo& c) -> Value {
        return str(Url::parse(c.arg(0).toString(), &base).href());
    }, 1));
    moduleObject.set("meta", meta);
    // Re-exports: a getter that reads the other module's namespace.
    for (const auto& e : m.info.exports) {
        if (e.request == script::ModuleInfo::kLocal || e.request >= m.requests.size())
            continue;
        Value other = m.requests[e.request]->ns;
        if (e.importName == "*") {
            m.ns.defineProperty(e.name, other, script::PropertyFlags::Enumerable);
            continue;
        }
        const std::string from = e.importName;
        m.ns.defineAccessor(e.name, ctx.function(e.name, [other, from](CallInfo&) -> Value { return other.get(from); }),
                            Value::undefined(), script::PropertyFlags::Enumerable);
    }
    for (std::uint32_t r : m.info.starExports) {
        if (r >= m.requests.size())
            continue;
        Value other = m.requests[r]->ns;
        for (const std::string& k : other.keys()) {
            if (k == "default" || m.ns.hasOwn(k))
                continue;
            m.ns.defineAccessor(k, ctx.function(k, [other, k](CallInfo&) -> Value { return other.get(k); }),
                                Value::undefined(), script::PropertyFlags::Enumerable);
        }
    }
    std::vector<Value> args{moduleObject};
    for (const auto& imp : m.info.imports)
        args.push_back(imp.request < m.requests.size() ? m.requests[imp.request]->ns : Value::null());
    enter();
    const bool ok = guarded([&] { m.function.call(args); });
    leave();
    if (!ok)
        m.failed = true;
    return ok;
}

Value Bindings::Impl::importModule(const std::string& specifier, const Url& base, script::Context::Realm shadowRealm)
{
    Value promise = ctx.newPromise();
    Url u = resolveSpecifier(specifier, base);
    if (!u.valid) {
        ctx.rejectPromise(promise, ctx.makeException(script::ErrorCode::TypeError, "Cannot resolve module " + specifier));
        return promise;
    }
    Module* m = module(u, shadowRealm);
    if (m->evaluated) {
        if (m->failed)
            ctx.rejectPromise(promise, ctx.makeException(script::ErrorCode::TypeError, "Module failed: " + u.href()));
        else
            ctx.resolvePromise(promise, m->ns);
        return promise;
    }
    auto alive = this->alive;
    loadGraph(m, [this, alive, m, promise](bool) {
        if (!*alive)
            return;
        if (evaluateModule(*m))
            ctx.resolvePromise(promise, m->ns);
        else
            ctx.rejectPromise(promise, ctx.makeException(script::ErrorCode::TypeError, "Module failed: " + m->url.href()));
        microtaskCheckpoint();
    });
    return promise;
}

void Bindings::runModule(std::string source, const Url& url, std::function<void()> done)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    Impl::Module* m = d.module(url);
    if (!source.empty() && !m->evaluated) {
        m->source = std::move(source);
        m->fetched = false;
    }
    auto alive = d.alive;
    d.loadGraph(m, [&d, alive, m, done = std::move(done)](bool) {
        if (!*alive)
            return;
        d.evaluateModule(*m);
        d.microtaskCheckpoint();
        if (done)
            done();
    });
}

// ------------------------------------------------------------------------------------------------ timers, frames ---

void Bindings::Impl::timerFired(int id)
{
    auto it = timers.find(id);
    if (it == timers.end())
        return;
    Value callback = it->second.callback;
    std::vector<Value> args = it->second.args;
    const int nesting = it->second.nesting;
    if (it->second.interval < 0)
        timers.erase(it);
    timerNesting = nesting + 1;
    enter();
    guarded([&] {
        if (callback.isFunction())
            callback.callWithThis(global, args);
        else if (callback.isString() && host.runtimeCodeAllowed())
            ctx.eval(callback.toString(), "<timer>", script::Language::JavaScript);
    });
    leave();
    timerNesting = 0;
    microtaskCheckpoint();
    it = timers.find(id);
    if (it != timers.end() && it->second.interval >= 0) {
        auto aliveFlag = alive;
        it->second.nesting = std::min(nesting + 1, 10);
        it->second.platformId = host.platform().runLoop().addTimer(std::max(it->second.interval, 4.0), [this, aliveFlag, id] {
            if (*aliveFlag)
                timerFired(id);
        });
    }
}

void Bindings::Impl::installTimers()
{
    auto add = [this](CallInfo& c, bool repeat) -> Value {
        Timer t;
        t.callback = c.arg(0);
        double delay = c.size() > 1 ? c.arg(1).toDouble() : 0;
        if (!(delay >= 0))
            delay = 0;
        for (std::size_t i = 2; i < c.size(); ++i)
            t.args.push_back(c.arg(i));
        t.nesting = timerNesting;
        if (t.nesting >= 5 && delay < 4)
            delay = 4;
        if (repeat)
            t.interval = delay;
        const int id = ++nextTimer;
        auto aliveFlag = alive;
        t.platformId = host.platform().runLoop().addTimer(delay, [this, aliveFlag, id] {
            if (*aliveFlag)
                timerFired(id);
        });
        timers.emplace(id, std::move(t));
        return Value(id);
    };
    auto clear = [this](CallInfo& c) -> Value {
        auto it = timers.find(c.arg(0).toInt());
        if (it != timers.end()) {
            host.platform().runLoop().cancelTimer(it->second.platformId);
            timers.erase(it);
        }
        return Value::undefined();
    };
    method(global, "setTimeout", [add](CallInfo& c) { return add(c, false); }, 2);
    method(global, "setInterval", [add](CallInfo& c) { return add(c, true); }, 2);
    method(global, "clearTimeout", clear, 1);
    method(global, "clearInterval", clear, 1);
    method(global, "requestAnimationFrame", [this](CallInfo& c) -> Value {
        if (!c.arg(0).isFunction())
            throwType("requestAnimationFrame: the callback is not a function");
        const int id = ++nextFrame;
        frameCallbacks.emplace_back(id, c.arg(0));
        host.scheduleAnimationFrame();
        return Value(id);
    }, 1);
    method(global, "cancelAnimationFrame", [this](CallInfo& c) -> Value {
        const int id = c.arg(0).toInt();
        frameCallbacks.erase(std::remove_if(frameCallbacks.begin(), frameCallbacks.end(),
                                            [id](const auto& f) { return f.first == id; }),
                             frameCallbacks.end());
        return Value::undefined();
    }, 1);
    // requestIdleCallback: soon, with a deadline of 50 ms.
    method(global, "requestIdleCallback", [this](CallInfo& c) -> Value {
        Value fn = c.arg(0);
        Value deadline = ctx.object();
        const double start = monotonicMilliseconds();
        deadline.set("didTimeout", Value(false));
        deadline.set("timeRemaining", ctx.function("timeRemaining", [start](CallInfo&) -> Value {
            return Value(std::max(0.0, 50 - (monotonicMilliseconds() - start)));
        }));
        Value wrapper = ctx.function("idle", [fn, deadline](CallInfo&) -> Value { return fn.call({deadline}); });
        const int id = ++nextTimer;
        Timer t;
        t.callback = wrapper;
        auto aliveFlag = alive;
        t.platformId = host.platform().runLoop().addTimer(1, [this, aliveFlag, id] {
            if (*aliveFlag)
                timerFired(id);
        });
        timers.emplace(id, std::move(t));
        return Value(id);
    }, 1);
    method(global, "cancelIdleCallback", clear, 1);
    method(global, "queueMicrotask", [this](CallInfo& c) -> Value {
        if (!c.arg(0).isFunction())
            throwType("queueMicrotask: the callback is not a function");
        ctx.enqueueMicrotask(c.arg(0));
        return Value::undefined();
    }, 1);
}

void Bindings::animationFrame(double timestamp)
{
    Impl& d = *impl_;
    Impl::Here here(d);
    std::vector<std::pair<int, Value>> callbacks;
    callbacks.swap(d.frameCallbacks);
    for (auto& f : callbacks) {
        d.enter();
        d.guarded([&] { f.second.call({Value(timestamp)}); });
        d.leave();
        d.microtaskCheckpoint();
    }
}

// -------------------------------------------------------------------------------------------- the event objects ---

void Bindings::Impl::installEvents()
{
    // The window target.
    windowTarget = new ScriptTarget();
    windowTarget->ref();
    windowHolder = ctx.function("windowHolder", [](CallInfo&) -> Value { return Value::undefined(); });
    global.defineProperty("__windowHolder", windowHolder, script::PropertyFlags::None);
    host.document().window = windowTarget;

    // EventTarget.
    Value none;
    makeClass("EventTarget", eventTargetProto, none, [this](CallInfo& c) -> Value {
        if (!c.isConstructorCall() || !c.thisValue().isObject())
            throwType("EventTarget: use new");
        ScriptTarget* t = new ScriptTarget();
        t->ref();
        ctx.attachNative(c.thisValue(), &kTargetKey, t, finalizeTarget, t);
        t->wrapper = c.thisValue().identity();
        return Value::undefined();
    });
    auto targetFrom = [this](const Value& thisValue) -> EventTarget* {
        if (EventTarget* t = targetOf(thisValue))
            return t;
        if (thisValue.isNullish() || thisValue.sameReference(global))
            return windowTarget;
        throwType("Illegal invocation");
    };
    auto readOptions = [](const Value& options, bool& capture, bool& once, bool& passive) {
        if (options.isObject()) {
            capture = options.get("capture").toBool();
            once = options.get("once").toBool();
            passive = options.get("passive").toBool();
        } else {
            capture = options.toBool();
        }
    };
    method(eventTargetProto, "addEventListener", [this, targetFrom, readOptions](CallInfo& c) -> Value {
        EventTarget* t = targetFrom(c.thisValue());
        bool capture = false, once = false, passive = false;
        readOptions(c.arg(2), capture, once, passive);
        if (c.arg(2).isObject()) {
            Value signal = c.arg(2).get("signal");
            if (signal.isObject() && signal.get("aborted").toBool())
                return Value::undefined();
            if (signal.isObject()) {
                // Remove the listener when the signal aborts.
                Value self = c.thisValue().isNullish() ? global : c.thisValue();
                Value type = c.arg(0), cb = c.arg(1);
                Value remover = ctx.function("abort", [self, type, cb, capture](CallInfo&) -> Value {
                    Value opts = Value(capture);
                    self.get("removeEventListener").callWithThis(self, {type, cb, opts});
                    return Value::undefined();
                });
                Value opts = ctx.object();
                opts.set("once", Value(true));
                signal.get("addEventListener").callWithThis(signal, {str("abort"), remover, opts});
            }
        }
        addListener(*t, atomOf(host.document(), c.arg(0).toString()), c.arg(1), capture, once, passive);
        return Value::undefined();
    }, 2);
    method(eventTargetProto, "removeEventListener", [this, targetFrom, readOptions](CallInfo& c) -> Value {
        EventTarget* t = targetFrom(c.thisValue());
        if (!t->hasListeners() || !c.arg(1).isObject())
            return Value::undefined();
        bool capture = false, once = false, passive = false;
        readOptions(c.arg(2), capture, once, passive);
        const Atom type = atomOf(host.document(), c.arg(0).toString());
        for (Listener& l : t->listeners()) {
            if (l.removed || l.attribute || l.type != type || l.capture != capture || l.callback != c.arg(1).identity())
                continue;
            l.removed = true;
            self.releaseListener(*t, l);
            break;
        }
        if (!dispatching())
            compactListeners(*t);
        return Value::undefined();
    }, 2);
    method(eventTargetProto, "dispatchEvent", [this, targetFrom](CallInfo& c) -> Value {
        EventTarget* t = targetFrom(c.thisValue());
        Event* e = eventOf(c.arg(0));
        if (!e)
            throwType("dispatchEvent: the argument is not an Event");
        if (e->dispatching)
            throwDom("InvalidStateError", "The event is already being dispatched.");
        e->isTrusted = false;
        Ref<Event> keep(e);
        return Value(dispatchEvent(*t, *e, &self));
    }, 1);
    // The window is an EventTarget: its prototype chain gets EventTarget.prototype.
    Value windowProto = ctx.object();
    windowProto.setPrototype(eventTargetProto);
    Value windowCtor = makeClass("Window", windowProto, eventTargetProto);
    (void)windowCtor;
    global.setPrototype(windowProto);

    // Event and its interfaces.
    static const char* const kNames[] = {
        "Event",         "UIEvent",        "MouseEvent",          "PointerEvent",    "WheelEvent",
        "KeyboardEvent", "FocusEvent",     "InputEvent",          "CustomEvent",     "ErrorEvent",
        "MessageEvent",  "HashChangeEvent", "PopStateEvent",      "ProgressEvent",   "PageTransitionEvent",
        "SubmitEvent",   "StorageEvent",   "PromiseRejectionEvent", "TransitionEvent", "AnimationEvent",
        "ToggleEvent",   "CompositionEvent", "DragEvent",     "ClipboardEvent",
    };
    static const EventInterface kParents[] = {
        EventInterface::Event,      EventInterface::Event,      EventInterface::UIEvent,    EventInterface::MouseEvent,
        EventInterface::MouseEvent, EventInterface::UIEvent,    EventInterface::UIEvent,    EventInterface::UIEvent,
        EventInterface::Event,      EventInterface::Event,      EventInterface::Event,      EventInterface::Event,
        EventInterface::Event,      EventInterface::Event,      EventInterface::Event,      EventInterface::Event,
        EventInterface::Event,      EventInterface::Event,      EventInterface::Event,      EventInterface::Event,
        EventInterface::Event,      EventInterface::UIEvent,    EventInterface::MouseEvent, EventInterface::Event,
    };
    const std::size_t count = sizeof(kNames) / sizeof(kNames[0]);
    eventProtos.assign(count, Value());
    for (std::size_t i = 0; i < count; ++i) {
        const EventInterface iface = EventInterface(i);
        Value parent = i == 0 ? Value() : eventProtos[std::size_t(kParents[i])];
        makeClass(kNames[i], eventProtos[i], parent, [this, iface](CallInfo& c) -> Value {
            if (!c.isConstructorCall())
                throwType("Event constructors need new");
            if (c.size() < 1)
                throwType("Event: the type is missing");
            Event* e = new Event(atomOf(host.document(), c.arg(0).toString()), iface);
            e->ref();
            e->timeStamp = monotonicMilliseconds();
            const Value init = c.arg(1);
            if (init.isObject()) {
                auto b = [&](const char* k, bool& f) { if (init.has(k)) f = init.get(k).toBool(); };
                auto d = [&](const char* k, double& f) { if (init.has(k)) f = init.get(k).toDouble(); };
                auto n = [&](const char* k, int& f) { if (init.has(k)) f = init.get(k).toInt(); };
                auto s = [&](const char* k, DomString& f) { if (init.has(k) && !init.get(k).isNullish()) f = DomString(init.get(k).toString()); };
                b("bubbles", e->bubbles);
                b("cancelable", e->cancelable);
                b("composed", e->composed);
                if (iface != EventInterface::CustomEvent)
                    n("detail", e->detail);
                d("clientX", e->clientX);
                d("clientY", e->clientY);
                d("screenX", e->screenX);
                d("screenY", e->screenY);
                d("movementX", e->movementX);
                d("movementY", e->movementY);
                n("button", e->button);
                n("buttons", e->buttons);
                b("ctrlKey", e->ctrlKey);
                b("shiftKey", e->shiftKey);
                b("altKey", e->altKey);
                b("metaKey", e->metaKey);
                d("deltaX", e->deltaX);
                d("deltaY", e->deltaY);
                d("deltaZ", e->deltaZ);
                n("deltaMode", e->deltaMode);
                n("pointerId", e->pointerId);
                s("key", e->key);
                s("code", e->code);
                n("keyCode", e->keyCode);
                n("charCode", e->charCode);
                n("location", e->location);
                b("repeat", e->repeat);
                b("isComposing", e->isComposing);
                s("data", iface == EventInterface::MessageEvent ? e->message : e->data);
                s("inputType", e->inputType);
                s("message", e->message);
                s("filename", e->filename);
                n("lineno", e->lineno);
                n("colno", e->colno);
                s("oldURL", e->oldURL);
                s("newURL", e->newURL);
                s("origin", e->filename);
                s("propertyName", e->data);
                s("animationName", e->data);
                d("elapsedTime", e->loaded);
                s("newState", e->data);
                s("oldState", e->inputType);
                s("key", iface == EventInterface::StorageEvent ? e->data : e->key);
                b("persisted", e->persisted);
                b("lengthComputable", e->lengthComputable);
                d("loaded", e->loaded);
                d("total", e->total);
                if (init.has("relatedTarget"))
                    e->relatedTarget = targetOf(init.get("relatedTarget"));
                if (init.has("submitter"))
                    e->relatedTarget = targetOf(init.get("submitter"));
            }
            ctx.attachNative(c.thisValue(), &kEventKey, e, finalizeEvent, e);
            e->wrapper = c.thisValue().identity();
            if (init.isObject()) {
                const char* payloadKey = iface == EventInterface::CustomEvent           ? "detail"
                                         : iface == EventInterface::PopStateEvent        ? "state"
                                         : iface == EventInterface::MessageEvent         ? "data"
                                         : iface == EventInterface::ErrorEvent           ? "error"
                                         : iface == EventInterface::PromiseRejectionEvent ? "reason"
                                         : iface == EventInterface::DragEvent            ? "dataTransfer"
                                         : iface == EventInterface::ClipboardEvent       ? "clipboardData"
                                                                                          : nullptr;
                if (payloadKey && init.has(payloadKey))
                    setPayload(*e, init.get(payloadKey));
            }
            return Value::undefined();
        });
    }
    auto ev = [this](const CallInfo& c) -> Event& {
        Event* e = eventOf(c.thisValue());
        if (!e)
            throwType("Illegal invocation");
        return *e;
    };
    Value& p = eventProtos[0];
    accessor(p, "type", [this, ev](CallInfo& c) { return atomValue(ev(c).type); });
    accessor(p, "target", [this, ev](CallInfo& c) { return wrap(ev(c).target.get()); });
    accessor(p, "srcElement", [this, ev](CallInfo& c) { return wrap(ev(c).target.get()); });
    accessor(p, "currentTarget", [this, ev](CallInfo& c) { return wrap(ev(c).currentTarget.get()); });
    accessor(p, "eventPhase", [ev](CallInfo& c) { return Value(int(ev(c).phase)); });
    accessor(p, "bubbles", [ev](CallInfo& c) { return Value(ev(c).bubbles); });
    accessor(p, "cancelable", [ev](CallInfo& c) { return Value(ev(c).cancelable); });
    accessor(p, "composed", [ev](CallInfo& c) { return Value(ev(c).composed); });
    accessor(p, "isTrusted", [ev](CallInfo& c) { return Value(ev(c).isTrusted); });
    accessor(p, "defaultPrevented", [ev](CallInfo& c) { return Value(ev(c).defaultPrevented); });
    accessor(p, "timeStamp", [this, ev](CallInfo& c) {
        const double t = ev(c).timeStamp;
        return Value(host.strictFingerprintProtection() ? std::floor(t) : t);  // (a precision of 1 ms)
    });
    accessor(p, "cancelBubble", [ev](CallInfo& c) { return Value(ev(c).stopped); },
             [ev](CallInfo& c) {
                 if (c.arg(0).toBool())
                     ev(c).stopped = true;
                 return Value::undefined();
             });
    accessor(p, "returnValue", [ev](CallInfo& c) { return Value(!ev(c).defaultPrevented); },
             [ev](CallInfo& c) {
                 Event& e = ev(c);
                 if (!c.arg(0).toBool() && e.cancelable && !e.inPassiveListener)
                     e.defaultPrevented = true;
                 return Value::undefined();
             });
    method(p, "preventDefault", [ev](CallInfo& c) {
        Event& e = ev(c);
        if (e.cancelable && !e.inPassiveListener)
            e.defaultPrevented = true;
        return Value::undefined();
    });
    method(p, "stopPropagation", [ev](CallInfo& c) {
        ev(c).stopped = true;
        return Value::undefined();
    });
    method(p, "stopImmediatePropagation", [ev](CallInfo& c) {
        ev(c).stopped = ev(c).stoppedImmediately = true;
        return Value::undefined();
    });
    method(p, "composedPath", [this, ev](CallInfo& c) {
        Event& e = ev(c);
        Value list = ctx.array();
        if (!e.dispatching)
            return list;
        for (EventTarget* t = e.pathTarget.get(); t; t = t->eventParent(e))
            list.push(wrap(t));
        return list;
    });
    // initEvent and the init methods of the old event interfaces (which take the view, then their own fields): they do
    // nothing while the event is dispatched.
    auto init = [this, ev](CallInfo& c) -> Event* {
        Event& e = ev(c);
        if (e.dispatching)
            return nullptr;
        e.type = atomOf(host.document(), c.arg(0).toString());
        e.bubbles = c.arg(1).toBool();
        e.cancelable = c.arg(2).toBool();
        e.defaultPrevented = e.stopped = e.stoppedImmediately = false;
        return &e;
    };
    method(p, "initEvent", [init](CallInfo& c) {
        init(c);
        return Value::undefined();
    }, 3);
    for (int k = 0; k < 4; ++k)
        p.defineProperty(std::array<const char*, 4>{"NONE", "CAPTURING_PHASE", "AT_TARGET", "BUBBLING_PHASE"}[k], Value(k),
                         script::PropertyFlags::Enumerable);

    auto proto = [this](EventInterface i) -> Value& { return eventProtos[std::size_t(i)]; };
    // UIEvent
    accessor(proto(EventInterface::UIEvent), "detail", [ev](CallInfo& c) { return Value(ev(c).detail); });
    accessor(proto(EventInterface::UIEvent), "view", [this](CallInfo&) { return global; });
    method(proto(EventInterface::UIEvent), "initUIEvent", [init](CallInfo& c) {
        if (Event* e = init(c))
            e->detail = c.arg(4).toInt();
        return Value::undefined();
    }, 5);
    accessor(proto(EventInterface::UIEvent), "which", [ev](CallInfo& c) {
        Event& e = ev(c);
        return Value(e.iface == EventInterface::KeyboardEvent ? e.keyCode : e.button + 1);
    });
    // MouseEvent
    Value& mouse = proto(EventInterface::MouseEvent);
    auto num = [&](Value& pr, const char* name, double Event::*field) {
        accessor(pr, name, [ev, field](CallInfo& c) { return Value(ev(c).*field); });
    };
    num(mouse, "clientX", &Event::clientX);
    num(mouse, "clientY", &Event::clientY);
    num(mouse, "x", &Event::clientX);
    num(mouse, "y", &Event::clientY);
    num(mouse, "screenX", &Event::screenX);
    num(mouse, "screenY", &Event::screenY);
    num(mouse, "pageX", &Event::pageX);
    num(mouse, "pageY", &Event::pageY);
    num(mouse, "offsetX", &Event::offsetX);
    num(mouse, "offsetY", &Event::offsetY);
    num(mouse, "movementX", &Event::movementX);
    num(mouse, "movementY", &Event::movementY);
    accessor(mouse, "button", [ev](CallInfo& c) { return Value(ev(c).button); });
    accessor(mouse, "buttons", [ev](CallInfo& c) { return Value(ev(c).buttons); });
    accessor(mouse, "relatedTarget", [this, ev](CallInfo& c) { return wrap(ev(c).relatedTarget.get()); });
    auto modifiers = [&](Value& pr) {
        accessor(pr, "ctrlKey", [ev](CallInfo& c) { return Value(ev(c).ctrlKey); });
        accessor(pr, "shiftKey", [ev](CallInfo& c) { return Value(ev(c).shiftKey); });
        accessor(pr, "altKey", [ev](CallInfo& c) { return Value(ev(c).altKey); });
        accessor(pr, "metaKey", [ev](CallInfo& c) { return Value(ev(c).metaKey); });
        method(pr, "getModifierState", [ev](CallInfo& c) {
            Event& e = ev(c);
            const std::string k = c.arg(0).toString();
            return Value(k == "Control" ? e.ctrlKey : k == "Shift" ? e.shiftKey : k == "Alt" ? e.altKey : k == "Meta" ? e.metaKey : false);
        }, 1);
    };
    modifiers(mouse);
    method(mouse, "initMouseEvent", [init](CallInfo& c) {
        Event* e = init(c);
        if (!e)
            return Value::undefined();
        e->detail = c.arg(4).toInt();
        e->screenX = c.arg(5).toDouble(), e->screenY = c.arg(6).toDouble();
        e->clientX = e->pageX = c.arg(7).toDouble(), e->clientY = e->pageY = c.arg(8).toDouble();
        e->ctrlKey = c.arg(9).toBool(), e->altKey = c.arg(10).toBool(), e->shiftKey = c.arg(11).toBool(), e->metaKey = c.arg(12).toBool();
        e->button = c.arg(13).toInt();
        e->relatedTarget = targetOf(c.arg(14));
        return Value::undefined();
    }, 15);
    accessor(proto(EventInterface::DragEvent), "dataTransfer", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    accessor(proto(EventInterface::ClipboardEvent), "clipboardData", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    Value& pointer = proto(EventInterface::PointerEvent);
    accessor(pointer, "pointerId", [ev](CallInfo& c) { return Value(ev(c).pointerId); });
    accessor(pointer, "pointerType", [this](CallInfo&) { return str("mouse"); });
    accessor(pointer, "isPrimary", [](CallInfo&) { return Value(true); });
    accessor(pointer, "pressure", [ev](CallInfo& c) { return Value(ev(c).buttons ? 0.5 : 0.0); });
    accessor(pointer, "width", [](CallInfo&) { return Value(1); });
    accessor(pointer, "height", [](CallInfo&) { return Value(1); });
    Value& wheel = proto(EventInterface::WheelEvent);
    num(wheel, "deltaX", &Event::deltaX);
    num(wheel, "deltaY", &Event::deltaY);
    num(wheel, "deltaZ", &Event::deltaZ);
    accessor(wheel, "deltaMode", [ev](CallInfo& c) { return Value(ev(c).deltaMode); });
    // KeyboardEvent
    Value& key = proto(EventInterface::KeyboardEvent);
    accessor(key, "key", [this, ev](CallInfo& c) { return str(ev(c).key.view()); });
    accessor(key, "code", [this, ev](CallInfo& c) { return str(ev(c).code.view()); });
    accessor(key, "keyCode", [ev](CallInfo& c) { return Value(ev(c).keyCode); });
    accessor(key, "charCode", [ev](CallInfo& c) { return Value(ev(c).charCode); });
    accessor(key, "location", [ev](CallInfo& c) { return Value(ev(c).location); });
    accessor(key, "repeat", [ev](CallInfo& c) { return Value(ev(c).repeat); });
    accessor(key, "isComposing", [ev](CallInfo& c) { return Value(ev(c).isComposing); });
    modifiers(key);
    method(key, "initKeyboardEvent", [init](CallInfo& c) {
        Event* e = init(c);
        if (!e)
            return Value::undefined();
        e->key = DomString(c.arg(4).toString());
        e->location = c.arg(5).toInt();
        e->ctrlKey = c.arg(6).toBool(), e->altKey = c.arg(7).toBool(), e->shiftKey = c.arg(8).toBool(), e->metaKey = c.arg(9).toBool();
        return Value::undefined();
    }, 10);
    accessor(proto(EventInterface::FocusEvent), "relatedTarget", [this, ev](CallInfo& c) { return wrap(ev(c).relatedTarget.get()); });
    Value& input = proto(EventInterface::InputEvent);
    accessor(input, "data", [this, ev](CallInfo& c) { return ev(c).data.empty() ? Value::null() : str(ev(c).data.view()); });
    accessor(input, "inputType", [this, ev](CallInfo& c) { return str(ev(c).inputType.view()); });
    accessor(input, "isComposing", [ev](CallInfo& c) { return Value(ev(c).isComposing); });
    accessor(proto(EventInterface::CompositionEvent), "data", [this, ev](CallInfo& c) { return str(ev(c).data.view()); });
    accessor(proto(EventInterface::CustomEvent), "detail", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    method(proto(EventInterface::CustomEvent), "initCustomEvent", [this, ev](CallInfo& c) {
        Event& e = ev(c);
        e.type = atomOf(host.document(), c.arg(0).toString());
        e.bubbles = c.arg(1).toBool();
        e.cancelable = c.arg(2).toBool();
        setPayload(e, c.arg(3));
        return Value::undefined();
    }, 4);
    Value& error = proto(EventInterface::ErrorEvent);
    accessor(error, "message", [this, ev](CallInfo& c) { return str(ev(c).message.view()); });
    accessor(error, "filename", [this, ev](CallInfo& c) { return str(ev(c).filename.view()); });
    accessor(error, "lineno", [ev](CallInfo& c) { return Value(ev(c).lineno); });
    accessor(error, "colno", [ev](CallInfo& c) { return Value(ev(c).colno); });
    accessor(error, "error", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    Value& message = proto(EventInterface::MessageEvent);
    accessor(message, "data", [this, ev](CallInfo& c) {
        Event& e = ev(c);
        return e.hasPayload ? payloadOf(e) : str(e.message.view());
    });
    accessor(message, "origin", [this, ev](CallInfo& c) { return str(ev(c).filename.view()); });
    accessor(message, "lastEventId", [this](CallInfo&) { return str(""); });
    accessor(message, "source", [](CallInfo&) { return Value::null(); });
    accessor(message, "ports", [this](CallInfo&) { return ctx.array(); });
    accessor(proto(EventInterface::HashChangeEvent), "oldURL", [this, ev](CallInfo& c) { return str(ev(c).oldURL.view()); });
    accessor(proto(EventInterface::HashChangeEvent), "newURL", [this, ev](CallInfo& c) { return str(ev(c).newURL.view()); });
    accessor(proto(EventInterface::PopStateEvent), "state", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    Value& progress = proto(EventInterface::ProgressEvent);
    accessor(progress, "lengthComputable", [ev](CallInfo& c) { return Value(ev(c).lengthComputable); });
    num(progress, "loaded", &Event::loaded);
    num(progress, "total", &Event::total);
    accessor(proto(EventInterface::PageTransitionEvent), "persisted", [ev](CallInfo& c) { return Value(ev(c).persisted); });
    accessor(proto(EventInterface::SubmitEvent), "submitter", [this, ev](CallInfo& c) { return wrap(ev(c).relatedTarget.get()); });
    Value& storageEv = proto(EventInterface::StorageEvent);
    accessor(storageEv, "key", [this, ev](CallInfo& c) { return str(ev(c).data.view()); });
    accessor(storageEv, "oldValue", [this, ev](CallInfo& c) { return str(ev(c).oldURL.view()); });
    accessor(storageEv, "newValue", [this, ev](CallInfo& c) { return str(ev(c).newURL.view()); });
    accessor(storageEv, "url", [this, ev](CallInfo& c) { return str(ev(c).filename.view()); });
    accessor(proto(EventInterface::PromiseRejectionEvent), "reason", [this, ev](CallInfo& c) { return payloadOf(ev(c)); });
    Value& transition = proto(EventInterface::TransitionEvent);
    accessor(transition, "propertyName", [this, ev](CallInfo& c) { return str(ev(c).data.view()); });
    num(transition, "elapsedTime", &Event::loaded);
    Value& animation = proto(EventInterface::AnimationEvent);
    accessor(animation, "animationName", [this, ev](CallInfo& c) { return str(ev(c).data.view()); });
    num(animation, "elapsedTime", &Event::loaded);
    accessor(proto(EventInterface::ToggleEvent), "newState", [this, ev](CallInfo& c) { return str(ev(c).data.view()); });
    accessor(proto(EventInterface::ToggleEvent), "oldState", [this, ev](CallInfo& c) { return str(ev(c).inputType.view()); });
}

}  // namespace webkit
