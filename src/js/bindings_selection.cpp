// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native side of js/selection.js and js/editing.js (WEBKIT_WITH_SELECTION): the object __selection, which the script
// takes from the global, and the calls of the page into the two scripts.

#include "base/string.hpp"
#include "js/bindings_internal.hpp"
#include "layout/layout.hpp"

namespace webkit {

extern const char kSelectionScript[];
extern const std::size_t kSelectionScriptSize;
#if WEBKIT_WITH_EDITING
extern const char kEditingScript[];
extern const std::size_t kEditingScriptSize;
#endif

void Bindings::Impl::installSelection()
{
    Value native = ctx.object();
    const auto point = [this](CallInfo& c, int at) {
        SelectionPoint p;
        if (Node* n = nodeOf(c.arg(at)))
            p = SelectionPoint{n, std::uint32_t(std::max(0, c.arg(at + 1).toInt()))};
        return p;
    };
    const auto pair = [this](const SelectionPoint& p) {
        if (!p.node)
            return Value::null();
        Value a = ctx.array();
        a.push(wrap(p.node.get()));
        a.push(Value(double(p.offset)));
        return a;
    };
    method(native, "get", [this](CallInfo&) {
        SelectionPoint a, f;
        host.getSelection(a, f);
        if (!a.node || !f.node)
            return Value::null();
        Value v = ctx.array();
        v.push(wrap(a.node.get()));
        v.push(Value(double(a.offset)));
        v.push(wrap(f.node.get()));
        v.push(Value(double(f.offset)));
        return v;
    });
    method(native, "set", [this, point](CallInfo& c) {
        host.setSelection(point(c, 0), point(c, 2));
        return Value::undefined();
    }, 4);
    method(native, "extend", [this, point](CallInfo& c) {
        host.extendSelection(point(c, 0), point(c, 2), c.arg(4).toBool());
        return Value::undefined();
    }, 5);
    method(native, "text", [this](CallInfo&) { return str(host.selectionText()); });
    method(native, "move", [this, point, pair](CallInfo& c) {
        return pair(host.moveCaret(point(c, 0), CaretUnit(std::clamp(c.arg(2).toInt(), 0, 4)), c.arg(3).toBool()));
    }, 4);
    method(native, "caretFromPoint", [this, pair](CallInfo& c) {
        return pair(host.caretFromPoint(float(c.arg(0).toDouble()), float(c.arg(1).toDouble())));
    }, 2);
    method(native, "caretRect", [this, point](CallInfo& c) {
        Rect r;
        if (!host.caretRect(point(c, 0), r))
            return Value::null();
        return rect(r.x - host.scrollX(), r.y - host.scrollY(), r.w, r.h);
    }, 2);
    method(native, "rects", [this](CallInfo& c) {
        // The rectangles of the UTF-16 units [from, to) of a text node.
        Value a = ctx.array();
        Node* n = nodeOf(c.arg(0));
        const Element* parent = n && n->isText() ? n->parentElement() : nullptr;
        if (!parent)
            return a;
        host.updateLayout();
        if (!parent->style)
            return a;
        const std::string_view data = static_cast<CharacterData*>(n)->data();
        const std::vector<std::uint32_t> from = textOffsets(data, *parent->style);
        const auto rendered = [&](int unit) {
            std::size_t i = 0;
            for (int u = 0; i < data.size() && u < unit;)
                u += nextCodePoint(data, i) >= 0x10000 ? 2 : 1;
            return std::size_t(std::lower_bound(from.begin(), from.end(), std::uint32_t(i)) - from.begin());
        };
        std::vector<Rect> rects;
        textRects(*n, *parent, rendered(c.arg(1).toInt()), rendered(c.arg(2).toInt()), host.platform(), rects);
        for (const Rect& r : rects)
            a.push(rect(r.x - host.scrollX(), r.y - host.scrollY(), r.w, r.h));
        return a;
    }, 3);
    method(native, "host", [this](CallInfo& c) {
        Node* n = nodeOf(c.arg(0));
        return wrapOrNull(n ? host.editingHostOf(n) : nullptr);
    }, 1);
    method(native, "reveal", [this](CallInfo&) {
        host.revealCaret();
        return Value::undefined();
    });
    method(native, "setClipboardEvent", [this](CallInfo& c) {
        clipboardHook = c.arg(0);
        return Value::undefined();
    }, 1);
    method(native, "setEdit", [this](CallInfo& c) {
        editHook = c.arg(0);
        return Value::undefined();
    }, 1);
    global.defineProperty("__selection", native, script::PropertyFlags::Configurable);
    static EmbeddedScript selection;
    runEmbedded(selection, std::string_view(kSelectionScript, kSelectionScriptSize), "webkit:selection");
#if WEBKIT_WITH_EDITING
    static EmbeddedScript editing;
    runEmbedded(editing, std::string_view(kEditingScript, kEditingScriptSize), "webkit:editing");
#endif
    global.remove("__editing");
}

bool Bindings::clipboardEvent(const char* type, Node& target, const std::string& text, std::string& out)
{
    Impl& d = *impl_;
    bool canceled = false;
    d.enter();
    d.guarded([&] {
        const Value v = d.clipboardHook.call({d.str(type), d.wrap(&target), d.str(text)});
        canceled = !v.isNullish();
        if (canceled)
            out = v.toString();
    });
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
    return canceled;
}

bool Bindings::edit(const char* command, const std::string& argument)
{
    Impl& d = *impl_;
    bool done = false;
    if (!d.editHook.isFunction())
        return false;
    d.enter();
    d.guarded([&] { done = d.editHook.call({d.str(command), d.str(argument)}).toBool(); });
    d.leave();
    if (d.scriptDepth == 0)
        d.microtaskCheckpoint();
    return done;
}

}  // namespace webkit
