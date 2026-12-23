// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native side of js/media_source.js (WEBKIT_WITH_MEDIA_SOURCE): the object __mediaSource. The script names a source by
// its blob: URL and a buffer by its number.

#include "js/bindings_internal.hpp"
#include "webkit/platform.hpp"

namespace webkit {

extern const char kMediaSourceScript[];
extern const std::size_t kMediaSourceScriptSize;

void Bindings::Impl::installMediaSource()
{
    Value native = ctx.object();
    const auto source = [this](CallInfo& c) { return host.mediaSource(c.arg(0).toString()); };
    const auto pushRanges = [](Value& out, const std::vector<std::pair<double, double>>& ranges) {
        for (const auto& [start, end] : ranges) {
            out.push(Value(start));
            out.push(Value(end));
        }
    };
    method(native, "register", [this](CallInfo& c) {
        host.addMediaSource(c.arg(0).toString());
        return Value::undefined();
    }, 1);
    method(native, "revoke", [this](CallInfo& c) {
        host.removeMediaSource(c.arg(0).toString());
        return Value::undefined();
    }, 1);
    method(native, "known", [this](CallInfo& c) { return Value(host.hasMediaSource(c.arg(0).toString())); }, 1);
    method(native, "supports", [this](CallInfo& c) { return Value(host.platform().canPlayMediaSource(c.arg(0).toString())); }, 1);
    // [the ready state, the duration]; null: no element has the source.
    method(native, "state", [this, source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        if (!s)
            return Value::null();
        Value out = ctx.array();
        out.push(Value(double(s->readyState())));
        out.push(Value(s->duration()));
        return out;
    }, 1);
    method(native, "setDuration", [source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        return Value(s && s->setDuration(c.arg(1).toDouble()));
    }, 2);
    method(native, "end", [source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        return Value(s && s->endOfStream(c.arg(1).toInt()));
    }, 2);
    method(native, "add", [source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        return Value(double(s ? s->addBuffer(c.arg(1).toString()) : -1));
    }, 2);
    method(native, "drop", [source](CallInfo& c) {
        if (platform::MediaSource* s = source(c))
            s->removeBuffer(c.arg(1).toInt());
        return Value::undefined();
    }, 2);
    method(native, "append", [source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        const Value::Bytes b = c.arg(2).bytes();
        return Value(s && s->append(c.arg(1).toInt(), std::string(reinterpret_cast<const char*>(b.data), b.size)));
    }, 3);
    method(native, "abort", [source](CallInfo& c) {
        if (platform::MediaSource* s = source(c))
            s->abort(c.arg(1).toInt());
        return Value::undefined();
    }, 2);
    method(native, "remove", [source](CallInfo& c) {
        platform::MediaSource* s = source(c);
        return Value(s && s->remove(c.arg(1).toInt(), c.arg(2).toDouble(), c.arg(3).toDouble()));
    }, 4);
    method(native, "place", [source](CallInfo& c) {
        if (platform::MediaSource* s = source(c))
            s->place(c.arg(1).toInt(), c.arg(2).toDouble(), c.arg(3).toDouble(), c.arg(4).toDouble(), c.arg(5).toBool());
        return Value::undefined();
    }, 6);
    // [updating, failed, start, end, start, end...]
    method(native, "buffer", [this, source, pushRanges](CallInfo& c) {
        platform::MediaSource* s = source(c);
        const platform::MediaSource::Buffer b = s ? s->buffer(c.arg(1).toInt()) : platform::MediaSource::Buffer();
        Value out = ctx.array();
        out.push(Value(b.updating));
        out.push(Value(b.failed));
        pushRanges(out, b.ranges);
        return out;
    }, 2);
    method(native, "ranges", [this, pushRanges](CallInfo& c) {
        Value out = ctx.array();
        if (Node* n = nodeOf(c.arg(0)); n && n->isElement())
            pushRanges(out, host.mediaInfo(*static_cast<Element*>(n)).ranges);
        return out;
    }, 1);
    method(native, "setChanged", [this](CallInfo& c) {
        mediaSourceHook = c.arg(0);
        return Value::undefined();
    }, 1);
    global.defineProperty("__mediaSource", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kMediaSourceScript, kMediaSourceScriptSize), "webkit:media-source");
}

void Bindings::mediaSourceChanged(const std::string& url)
{
    Impl& d = *impl_;
    if (!d.mediaSourceHook.isFunction())
        return;
    d.enter();
    d.guarded([&] { d.mediaSourceHook.call({d.str(url)}); });
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
}

}  // namespace webkit
