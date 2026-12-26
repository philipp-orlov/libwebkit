// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The script bindings: the DOM, events, the window and the web platform's objects as JavaScript sees them, on a
// libscript context. Everything is native; a small prelude (prelude.js) adds what is plainer in JavaScript.
//
// Wrappers. A node's wrapper holds a reference to the node. The wrapper of a tree's root holds the wrappers of the
// other nodes in the tree, so script properties and listeners on a node stay while the tree can be reached. The
// holds move when subtrees move (`nodeInserted`, `nodeRemoved`). Finalizers never call back into the engine.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <script/script.hpp>

#include "base/url.hpp"
#include "dom/event.hpp"
#if WEBKIT_WITH_MEDIA_CAPTURE
#include <optional>

#include "media/stream.hpp"
#include "webkit/webkit.hpp"
#endif

namespace webkit {

class Document;
class Element;
class Loader;
class CookieJar;
struct LayoutBox;
struct Rect;
struct ResourceRequest;
struct ResourceResponse;
namespace css {
struct MediaEnvironment;
}
namespace platform {
class MediaSource;
class Platform;
}

enum class ConsoleLevel : std::uint8_t
{
    Log,
    Info,
    Warning,
    Error,
    Debug,
};

class Bindings;
struct Message;
struct WebFile;
#if WEBKIT_WITH_SERVICE_WORKERS
class ServiceWorkers;
class ServiceWorkerHost;
#endif

/// The state of a <video> or an <audio> element, as HTMLMediaElement shows it.
struct MediaInfo
{
    bool paused = true, ended = false, seeking = false, muted = false;
    int readyState = 0;    ///< HAVE_NOTHING 0, HAVE_METADATA 1, HAVE_CURRENT_DATA 2, HAVE_FUTURE_DATA 3, HAVE_ENOUGH_DATA 4
    int networkState = 0;  ///< NETWORK_EMPTY 0, NETWORK_IDLE 1, NETWORK_LOADING 2, NETWORK_NO_SOURCE 3
    int error = 0;         ///< the code of its MediaError; 0: none
    int width = 0, height = 0;
    double time = 0, duration = 0, volume = 1, rate = 1, buffered = 0;  ///< duration: NaN while it is not known
    std::string src;       ///< currentSrc
#if WEBKIT_WITH_MEDIA_SOURCE
    std::vector<std::pair<double, double>> ranges;  ///< of an element that plays a MediaSource: what is loaded
#endif
};

#if WEBKIT_WITH_SELECTION
/// A boundary point: a UTF-16 offset in the text of a node, or an index among the children of a node. No node: none.
struct SelectionPoint
{
    Ref<Node> node;
    std::uint32_t offset = 0;
    bool operator==(const SelectionPoint& o) const { return node.get() == o.node.get() && offset == o.offset; }
};
enum class CaretUnit : std::uint8_t { Character, Word, LineEdge, Line, All };
#endif

/// What the bindings need from the page that shows the document.
class ScriptHost
{
public:
    virtual ~ScriptHost() = default;

    virtual Document& document() = 0;
    virtual platform::Platform& platform() = 0;
    virtual Loader& loader() = 0;
    /// URL.revokeObjectURL ran: what the host keeps for this blob: URL can go.
    virtual void blobRevoked(const std::string&) {}
    virtual CookieJar& cookies() = 0;
    /// The host of the page in the address field: cookies and the loader know a third party by it. Empty: none.
    virtual std::string firstParty() { return std::string(); }
    /// WebViewConfiguration::strictFingerprintProtection: canvas pixels get the pattern of the site, time is coarse.
    virtual bool strictFingerprintProtection() { return false; }
    /// The JIT of the script engine, and the WebAssembly object (a new context and a new global ask).
    virtual bool jitAllowed() { return true; }
    virtual bool webAssemblyAllowed() { return true; }

    /// Bring style and layout up to date; the root box after it (null without a body to show).
    virtual LayoutBox* updateLayout() = 0;
    virtual void updateStyle() = 0;
    /// Compute the style of an element inside a subtree that is not shown (display: none): the cascade skips those.
    virtual void resolveHiddenStyle(Element&) {}
    virtual const css::MediaEnvironment& media() = 0;
    virtual float viewportWidth() = 0;
    virtual float viewportHeight() = 0;
    /// The size the page scrolls over, at least the viewport's: after updateLayout.
    /// The viewport without the room of its scroll bars.
    virtual float portWidth() { return viewportWidth(); }
    virtual float portHeight() { return viewportHeight(); }
    virtual float documentWidth() { return viewportWidth(); }
    virtual float documentHeight() { return viewportHeight(); }
    virtual float scrollX() = 0;
    virtual float scrollY() = 0;
    virtual void scrollTo(float x, float y) = 0;
    /// An element scrolled (scrollTop changed): paint again.
    virtual void elementScrolled(Element& element) = 0;
    /// null: blur. `preventScroll`: the element does not scroll into view (focus({preventScroll: true})).
    virtual void focusElement(Element* element, bool preventScroll = false) = 0;
    virtual Element* focusedElement() = 0;
    /// The element that gets the pointer and mouse events until the button is released (setPointerCapture); null
    /// releases it.
    virtual void setPointerCapture(Element*) {}
    virtual Element* pointerCapture() { return nullptr; }
    /// The @font-face rules of the page, each as "family|weight|first source", with an i after the weight of an italic face.
    virtual std::vector<std::string> fontFaceKeys() { return {}; }
    /// The number of font faces whose file has not come yet.
    virtual int fontsPending() { return 0; }

    /// A frame is wanted (requestAnimationFrame): call `Bindings::animationFrame` before the next paint.
    virtual void scheduleAnimationFrame() = 0;
    /// A canvas drew: call `Bindings::updateCanvases` before the next paint.
    virtual void canvasChanged() {}

    // Video and audio. Without a player of the platform, an element has no source that plays.
    virtual MediaInfo mediaInfo(Element&) { return {}; }
    /// Choose the source again (the src attribute, else the first <source> child of a type that plays) and load it.
    virtual void mediaLoad(Element&) {}
    /// False: the element has no source that plays.
    virtual bool mediaPlay(Element&) { return false; }
    virtual void mediaPause(Element&) {}
    virtual void mediaSeek(Element&, double seconds) { (void)seconds; }
    virtual void mediaSet(Element&, double volume, bool muted, double rate)
    {
        (void)volume;
        (void)muted;
        (void)rate;
    }
    /// "", "maybe" or "probably" for a MIME type.
    virtual std::string mediaCanPlay(std::string_view type)
    {
        (void)type;
        return {};
    }

#if WEBKIT_WITH_MEDIA_SOURCE
    // Media Source Extensions: the blob: URLs that name a MediaSource, and the source of the element that has one open.
    virtual void addMediaSource(const std::string& url) { (void)url; }
    virtual void removeMediaSource(const std::string& url) { (void)url; }
    virtual bool hasMediaSource(const std::string& url)
    {
        (void)url;
        return false;
    }
    virtual platform::MediaSource* mediaSource(const std::string& url)
    {
        (void)url;
        return nullptr;
    }
#endif
#if WEBKIT_WITH_SERVICE_WORKERS
    /// The Cache API: the records of an origin, and a change of one (null: it is gone).
    virtual std::vector<std::pair<std::string, std::string>>& caches(const std::string& /*origin*/)
    {
        static std::vector<std::pair<std::string, std::string>> none;
        return none;
    }
    virtual void cacheChanged(const std::string& /*origin*/, const std::string& /*name*/, const std::string* /*value*/) {}
    /// The service workers of the tab, for a page and for a service worker; `serviceWorker`: the host is one itself.
    virtual ServiceWorkers* serviceWorkers() { return nullptr; }
    virtual ServiceWorkerHost* serviceWorker() { return nullptr; }
#endif
#if WEBKIT_WITH_GEOLOCATION
    /// Null: this document may not use it.
    virtual std::shared_ptr<Geolocation> geolocation() { return nullptr; }
#endif
#if WEBKIT_WITH_NOTIFICATIONS
    virtual std::shared_ptr<Notifications> notifications() { return nullptr; }
    /// The user clicked or typed in the last seconds.
    virtual bool userGesture() { return false; }
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    /// Those of the top page: the shared workers of the view are there.
    virtual Bindings* topBindings() { return nullptr; }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    /// The cameras and the microphones; null: this document may not use these two.
    virtual std::shared_ptr<MediaCapture> mediaCapture(bool /*camera*/, bool /*microphone*/) { return nullptr; }
    /// The tracks that a media element plays (srcObject); none: it plays its src.
    virtual void mediaSetStream(Element&, std::optional<media::Tracks>) {}
#endif
#if WEBKIT_WITH_WEBRTC
    /// The network of peer connections; null: the document has none.
    virtual std::shared_ptr<DatagramNetwork> datagramNetwork() { return nullptr; }
#endif
#if WEBKIT_WITH_WEB_AUDIO
    /// The user has clicked or typed in the page: it may play sound.
    virtual bool userActive() { return true; }
    /// The script plays sound with Web Audio, or does not any more.
    virtual void scriptSound(bool on) { (void)on; }
#endif

    // The Fullscreen API. requestFullscreen: false when it is not allowed (no click of the user, a frame without
    // allowfullscreen, an element of another document).
    virtual bool requestFullscreen(Element&) { return false; }
    virtual void exitFullscreen() {}
    virtual Element* fullscreenElement() { return nullptr; }
    virtual bool fullscreenEnabled() { return false; }

#if WEBKIT_WITH_CLIPBOARD
    /// Write to the clipboard of the system: only soon after a click or a key of the user.
    virtual bool writeClipboard(const std::string&) { return false; }
    /// execCommand("copy") and ("cut"), with the same condition.
    virtual bool copyCommand(bool cut)
    {
        (void)cut;
        return false;
    }
#endif
#if WEBKIT_WITH_SELECTION
    // The selection (page/selection.cpp). The points of the client area are in CSS px.
    virtual void getSelection(SelectionPoint&, SelectionPoint&) {}
    virtual void setSelection(const SelectionPoint&, const SelectionPoint&) {}
    /// The same after a move of the caret; `keepGoal`: the next move to another line goes to the x of the last one.
    virtual void extendSelection(const SelectionPoint&, const SelectionPoint&, bool keepGoal) { (void)keepGoal; }
    virtual SelectionPoint caretFromPoint(float, float) { return {}; }
    virtual bool caretRect(const SelectionPoint&, Rect&) { return false; }  ///< on the page
    virtual SelectionPoint moveCaret(const SelectionPoint& from, CaretUnit, bool forward)
    {
        (void)forward;
        return from;
    }
    virtual std::string selectionText() { return {}; }
    virtual void revealCaret() {}
    virtual Element* editingHostOf(const Node*) { return nullptr; }
#endif

    virtual void navigate(const Url& url, bool replace) = 0;
    virtual void reload() = 0;
    virtual void historyGo(int delta) = 0;
    virtual int historyLength() = 0;
    /// pushState and replaceState: the URL changes without a load. `state` is JSON.
    virtual void historyPush(const Url& url, const std::string& state, bool replace) = 0;
    virtual std::string historyState() = 0;

    /// The storage of an origin: `session` for sessionStorage. The map lives as long as the data store.
    virtual std::vector<std::pair<std::string, std::string>>& storage(const std::string& origin, bool session) = 0;
    /// The IndexedDB databases of an origin: name and text. The map lives as long as the data store.
    virtual std::vector<std::pair<std::string, std::string>>& databases(const std::string& origin) = 0;
    /// A script changed an item of the localStorage (`databases` false) or of the IndexedDB data of an origin: `value`
    /// null removes the item, `name` null removes all items. The data store tells its backend.
    virtual void storageChanged(const std::string& /*origin*/, bool /*databases*/, const std::string* /*name*/, const std::string* /*value*/) {}
    /// document.cookie of the document at `url` (the default: the cookie jar).
    virtual std::string scriptCookies(const Url& url);
    virtual void setScriptCookie(const Url& url, std::string_view line);

    virtual void consoleMessage(ConsoleLevel level, std::string_view text) = 0;
    /// The policies of the page for a request that script starts (mixed content). They can change the URL (http to https).
    /// `destination`: as Sec-Fetch-Dest names it. The error that blocks the request; empty when it can start.
    virtual std::string checkRequest(Url& url, const char* destination) { return std::string(); }
    /// Content-Security-Policy: can script compile a string (eval, new Function, a timer with a string)? The context of
    /// a new page gets the answer when it is made.
    virtual bool runtimeCodeAllowed() { return true; }
    /// Content-Security-Policy: can the code of an event handler attribute (onclick="...") run?
    virtual bool inlineHandlerAllowed() { return true; }
    virtual void alert(const std::string& message) = 0;
    virtual bool confirm(const std::string& message) = 0;
    virtual bool prompt(const std::string& message, const std::string& defaultText, std::string& result) = 0;
    /// window.webkit.messageHandlers.<name>.postMessage(body); `body` is JSON.
    virtual void scriptMessage(const std::string& name, const std::string& body) = 0;
    /// window.open: a new window for `url`, or false.
    virtual bool openWindow(const Url& url, const std::string& target) = 0;
    virtual void closeWindow() = 0;
    virtual std::string userAgent() = 0;
    virtual void titleChanged() = 0;
    /// form.submit() and requestSubmit(): `submitter` is the button, if any.
    virtual void submitForm(Element& form, Element* submitter) = 0;
    /// element.click(): the click and what it does (follow a link, check a box). False when the host does not do it
    /// (the bindings then only dispatch the event).
    virtual bool click(Element& element)
    {
        (void)element;
        return false;
    }
    /// Open the panel of a file field (showPicker).
    virtual void chooseFiles(Element& input) { (void)input; }
    /// The global is a worker's: its document is the worker's own, which nothing shows.
    virtual bool isWorker() const { return false; }
    /// An uncaught error that no error listener canceled (a worker reports it to its owner).
    virtual void uncaughtError(const std::string& message) { (void)message; }

    // Frames. Each page has an id (0: none): the scripts of a frame reach the windows of the others by it (frameHost).
    virtual std::uint64_t frameId() { return 0; }
    virtual std::uint64_t parentFrameId() { return 0; }
    /// The id of the page of an <iframe> of this document, or 0.
    virtual std::uint64_t frameIdOf(Element& iframe)
    {
        (void)iframe;
        return 0;
    }
    virtual std::vector<std::uint64_t> childFrameIds() { return {}; }
    /// The URL of the document, empty before the first one.
    virtual std::string frameUrl() { return {}; }
    /// (A frame) it shows the empty document that it has until its own comes.
    virtual bool frameInitialBlank() { return false; }
    /// The bindings of the document: a message from another frame goes to them.
    virtual Bindings* scriptBindings() { return nullptr; }
    /// The bindings of the parent frame when its document has the origin of this one: the two documents then share a
    /// script context (each has a realm in it), and their scripts reach each other's objects.
    virtual Bindings* scriptPeer() { return nullptr; }
    /// The <iframe> that shows this page, or null.
    virtual Element* frameOwner() { return nullptr; }
};

/// The page of a frame id, or null when it went.
ScriptHost* frameHost(std::uint64_t id);

class Bindings final : public ListenerInvoker
{
public:
    Bindings(ScriptHost& host, const std::vector<std::string>& messageHandlers);
    ~Bindings() override;
    Bindings(const Bindings&) = delete;
    Bindings& operator=(const Bindings&) = delete;

    script::Context& context();
    /// The context is also that of other frames, and a script runs in it now: code of this document can be on the
    /// stack (a frame of the same origin called it), so the bindings must not go before the script ends.
    bool inUseByOthers() const;

    /// Run a classic script. Errors go to the console (and to window.onerror). Microtasks run after it. `parsed`: the
    /// same source and URL, when script::parseScript had them before.
    void runScript(std::string_view source, std::string_view url, Element* currentScript = nullptr, script::ParsedScript parsed = {});
    /// Run a module script: its imports load through the loader first. `done` runs after the module ran (or failed).
    void runModule(std::string source, const Url& url, std::function<void()> done);
    /// Add the text of a <script type="importmap"> (resolved against `base`). Entries of earlier maps stay. False
    /// when the text is not an import map.
    bool addImportMap(std::string_view json, const Url& base);
    /// For WebView::evaluateJavaScript: the result as JSON, or an error message.
    bool evaluate(std::string_view source, std::string& json, std::string& error);

    /// The script value of an event (PopStateEvent.state) from JSON.
    void setPayloadJson(Event& event, std::string_view json);
    /// Dispatch an event through the listeners. False when a listener canceled it.
    bool dispatch(EventTarget& target, Event& event);
    /// Dispatch a DragEvent with its DataTransfer: `files` for a drop; before it (null) the page gets only the MIME types.
    /// True: a listener took it (preventDefault, and a dropEffect that is not "none").
    bool dispatchDrag(EventTarget& target, Event& event, const std::vector<std::string>& types, const std::vector<WebFile>* files);
    /// Dispatch a ClipboardEvent "paste" with the text and the files of the clipboard. False: a listener canceled it.
    bool dispatchPaste(EventTarget& target, Event& event, const std::string& text, const std::vector<WebFile>& files);
    /// The files of a file field changed: the next `input.files` is a new list.
    void filesChanged(Element& input);
    /// Keeps the wrapper of `element` (its listeners) while the panel of a file field is open: a script can click a field
    /// that is in no document. Null: no more.
    void keepElement(Element* element);
    /// Free the unreachable cycles of the context now (with them the removed elements that only scripts in a cycle hold).
    void collectGarbage();
    /// The window as an event target (load, resize, popstate, ...).
    EventTarget& window();

#if WEBKIT_WITH_MEDIA_SOURCE
    /// The state of the MediaSource at the URL, or of one of its buffers, changed.
    void mediaSourceChanged(const std::string& url);
#endif
#if WEBKIT_WITH_SELECTION
    /// The copy or cut event at `target`. True: a listener canceled it; `out` is the text
    /// that it wants in the clipboard.
    bool clipboardEvent(const char* type, Node& target, std::string& out);
    /// What a key or a command does in the editing host of the selection (editing.js). False: nothing.
    bool edit(const char* command, const std::string& argument = std::string());
#endif

    /// Run the requestAnimationFrame callbacks.
    void animationFrame(double timestamp);
    /// Give each canvas that drew its new picture (the image of its element), for the paint.
    void updateCanvases();
    /// An element with a load or a play under way keeps its object of the page, with its listeners, also when no script
    /// and no document has it: one release for each hold.
    void hold(Element& element);
    void release(Element& element);
    void runMicrotasks();

    // The tree changed: wrappers follow their nodes; mutation observers hear of it.
    void nodeInserted(Node& node);
    void nodeRemoved(Node& node, Node& oldParent);
    void characterDataChanged(CharacterData& node, const std::string& oldValue);
    /// After each layout: intersection and resize observers.
    void layoutDone();
    /// A message from the frame `source` of `origin` (frame.postMessage): the message event at the window.
    void frameMessage(Message& message, const std::string& origin, std::uint64_t source);
    /// The page has `count` frames now: the window gets or loses the properties of their indexes.
    void framesChanged(std::size_t count);
    /// The last font file of the page came (or failed): document.fonts.ready resolves.
    void fontsSettled();
    /// An attribute changed: the "on*" attribute handlers are compiled again on use; custom elements hear of it.
    void attributeChanged(Element& element, Atom name, const std::string* oldValue);

    // ListenerInvoker
    void invoke(EventTarget& currentTarget, Event& event, Listener& listener) override;
    void releaseListener(EventTarget& target, Listener& listener) override;

    struct Impl;
    Impl& impl() { return *impl_; }  ///< (for the binding files)

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace webkit
