// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the binding files share: the state of a context's bindings, and helpers to define methods and accessors.
#pragma once

#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "dom/document.hpp"
#include "dom/event.hpp"
#include "js/bindings.hpp"
#if WEBKIT_WITH_SERVICE_WORKERS
#include "js/service_worker_views.hpp"
#endif

namespace webkit {

namespace platform {
class Image;
}
struct Canvas2D;
#if WEBKIT_WITH_WEB_AUDIO
struct SoundContext;
namespace audio {
struct GraphEvent;
}
#endif
#if WEBKIT_WITH_WEBGL
struct WebGLContext;
#endif

using script::CallInfo;
using script::Value;

// Type keys of the native objects: their addresses tell the kinds apart.
extern const char kNodeKey;
extern const char kEventKey;
extern const char kTargetKey;  ///< ScriptTarget: EventTarget made by script, XMLHttpRequest, AbortSignal, ...

/// An event target that is no node: `new EventTarget()`, the window, objects of the prelude built on it.
class ScriptTarget final : public EventTarget
{
public:
    void ref() override { ++refs_; }
    void deref() override
    {
        if (--refs_ == 0)
            delete this;
    }

private:
    std::uint32_t refs_ = 0;
};

/// A registered custom element.
struct CustomElementDefinition
{
    std::string name;
    Value constructor;
    Value prototype;
    std::vector<Atom> observedAttributes;
    Value connected, disconnected, attributeChanged;  ///< the callbacks, as they were at define(); null: none
};

/// A MutationObserver: what it watches, and the records it has not delivered.
struct MutationObserverState
{
    struct Registration
    {
        Ref<Node> target;
        bool childList = false, attributes = false, characterData = false, subtree = false;
        bool attributeOldValue = false, characterDataOldValue = false;
        std::vector<Atom> attributeFilter;
        std::uint32_t place = 0;  ///< the hold of the observer on the target's wrapper
    };
    Bindings::Impl* impl = nullptr;
    const void* wrapper = nullptr;
    std::vector<Registration> registrations;
    std::vector<Value> records;
};

/// The bytes of a buffer on the way to the other context, which takes them.
struct Bytes
{
    void* data = nullptr;
    std::size_t size = 0;
    script::Context::ReleaseBytes release = nullptr;
    void* owner = nullptr;

    Bytes() = default;
    Bytes(Bytes&& o) noexcept : data(o.data), size(o.size), release(o.release), owner(o.owner) { o.release = nullptr; }
    Bytes& operator=(Bytes&&) = delete;
    ~Bytes()
    {
        if (release)
            release(data, owner);
    }
};

struct Message
{
    std::string json;
    std::vector<Bytes> buffers;
};

/// The message of a postMessage: (json, buffers, moved) of the prelude's encoder at `first`. A moved buffer is
/// detached here.
std::shared_ptr<Message> takeMessage(script::CallInfo& c, int first);
/// The buffers of a message in the context that receives it.
script::Value buffersIn(script::Context& ctx, Message& m);
#if WEBKIT_WITH_SERVICE_WORKERS
class ServiceWorkerHost;
/// importScripts in a service worker: the script that the registration keeps; empty when there is none.
std::optional<std::string> importForServiceWorker(ServiceWorkerHost& worker, const std::string& url);
#endif

/// The script context of a document and of the frames of its origin under it. Each document has a realm in it: a
/// global object and built-in objects of its own.
struct ScriptGroup
{
    ScriptGroup(bool runtimeCode, bool jit);

    script::Context ctx;
    Bindings::Impl* first = nullptr;  ///< the bindings that made the context: what the context reports goes to them
    int scriptDepth = 0;
    double deadline = 0;  ///< when the running task must stop (monotonic milliseconds); 0 outside scripts
};

struct Bindings::Impl
{
    /// `peer`: the bindings whose context this document shares (ScriptHost::scriptPeer), or null.
    Impl(Bindings& self, ScriptHost& host, Impl* peer);

    Bindings& self;
    ScriptHost& host;
    script::Context::Realm realm = 0;  ///< of this document in the context
    std::shared_ptr<ScriptGroup> group;
    script::Context& ctx;
    Value global;
    /// The realm of this document is the one that runs while this lives: for the code that the page calls (a script
    /// calls a function in the function's realm by itself).
    struct Here
    {
        explicit Here(Impl& d) : scope(d.ctx, d.realm) {}
        script::Context::RealmScope scope;
    };

    // Prototypes by interface.
    Value eventTargetProto, nodeProto, characterDataProto, textProto, commentProto, documentProto, docTypeProto,
        fragmentProto, shadowRootProto, elementProto, htmlElementProto, svgElementProto, styleProto, tokenListProto, rectProto,
        nodeListProto, collectionProto, eventProto, scriptTargetProto, styleSheetListProto, fileListProto;
    Value contextProto, gradientProto, patternProto, path2dProto, textMetricsProto;  ///< of the canvas (bindings_canvas.cpp)
    std::unordered_map<const void*, Value> elementProtos;  ///< by the local name's atom data
    std::unordered_map<const void*, Value> svgElementProtos;  ///< the same for SVG elements
    Value domImplementation;  ///< document.implementation
    std::vector<Value> eventProtos;                        ///< by EventInterface
    Value makeFileList, makeDataTransfer;  ///< functions of the prelude: from native files
    Value rawFiles(const std::vector<WebFile>& files);  ///< what they take: [name, type, lastModified, bytes] for each
    Value keptElement;                                  ///< see keepElement
    Value eventCtors;  ///< the constructors of the event interfaces by name, for document.createEvent

    ScriptTarget* windowTarget = nullptr;
    Value windowHolder;  ///< a host object: holds the window's listeners

    // Timers and frames.
    struct Timer
    {
        Value callback;
        std::vector<Value> args;
        double interval = -1;  ///< milliseconds; -1 for a timeout
        std::uint64_t platformId = 0;
        int nesting = 0;
    };
    std::unordered_map<int, Timer> timers;
    int nextTimer = 0;
    int timerNesting = 0;
    std::vector<std::pair<int, Value>> frameCallbacks;
    int nextFrame = 0;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    // Custom elements.
    std::deque<CustomElementDefinition> definitions;  ///< (a definition keeps its place)
    std::unordered_map<std::string_view, CustomElementDefinition*> definitionNames;
    std::unordered_map<std::string, std::vector<Value>> whenDefined;  ///< promises
    Element* upgrading = nullptr;  ///< the element that waits for its HTMLElement()
    CustomElementDefinition* upgradingAs = nullptr;

    Element* currentScript = nullptr;
    bool reopened = false;  ///< document.open() of the loaded document: the next write replaces its content
    int& scriptDepth;  ///< (of the group: a script of one frame can call into another)
    double& deadline;
    bool reporting = false;
    void enter()
    {
        if (scriptDepth++ == 0)
            deadline = monotonicMilliseconds() + 30000;
    }
    void leave()
    {
        if (--scriptDepth == 0)
            deadline = 0;
    }

    // Modules, by URL.
    struct Module
    {
        Url url;
        std::string source;
        script::ModuleInfo info;
        Value function;
        Value ns;  ///< the namespace object
        std::vector<struct Module*> requests;
        bool json = false;
        bool fetched = false;  ///< its load started
        bool ready = false;    ///< loaded and compiled (or failed), with its requests known
        bool failed = false;
        bool evaluated = false;
        std::vector<std::function<void()>> waiters;  ///< other graphs that wait until it is ready
        script::Context::Realm shadowRealm = 0;  ///< a module of a ShadowRealm: that realm (it has its own module map)
    };
    std::unordered_map<std::string, std::unique_ptr<Module>> modules;
    /// The URL that gives this window its origin: an about:blank document has the origin of the frame around it.
    const Url& originUrl()
    {
        const Url& url = host.document().url;
        Bindings* peer = url.href() == "about:blank" ? host.scriptPeer() : nullptr;
        return peer ? peer->impl().originUrl() : url;
    }
    Module* module(const Url& url, script::Context::Realm shadowRealm = 0);
    void loadGraph(Module* root, std::function<void(bool ok)> done);
    bool compileModule(Module& m);
    bool evaluateModule(Module& m);
    Value importModule(const std::string& specifier, const Url& base, script::Context::Realm shadowRealm = 0);

    // The import map (<script type="importmap">): specifier keys to URLs. A key that ends in "/" maps a prefix.
    using SpecifierMap = std::vector<std::pair<std::string, std::string>>;  ///< longest key first
    SpecifierMap imports;
    std::vector<std::pair<std::string, SpecifierMap>> scopes;  ///< by the URL prefix of the importing module
    /// A module specifier as a URL, through the import map; invalid when it cannot be resolved.
    Url resolveSpecifier(const std::string& specifier, const Url& base) const;

    // Wrappers.
    Value wrap(Node* node);
    Value wrap(EventTarget* target);
    Value wrap(Event* event);
    Value wrapOrNull(Node* node) { return node ? wrap(node) : Value::null(); }
    Value protoForElement(const Element& element);
    void holdInTree(Node* node);
    void rehome(Node& subtree);
    static EventTarget* targetOf(const Value& v);
    Node* nodeOf(const Value& v) const;
    Element* elementOf(const Value& v) const;
    static Event* eventOf(const Value& v);
    Value holderOf(EventTarget& target);

    // Values.
    Value str(std::string_view s) { return ctx.text(s); }
    Value atomValue(Atom a) { return ctx.str(a.view()); }
    std::string string(const Value& v) { return v.isString() ? v.toString() : v.isNullish() ? std::string() : v.toString(); }
    /// For DOMString arguments: null becomes "null", as the web does.
    std::string domString(const Value& v) { return v.toString(); }
    Value array(const std::vector<Element*>& elements, bool live = false);
    Value nodeList(const std::vector<Node*>& nodes);
    // `childNodes` and `children`: one list each for a node, made when a script first reads it and held by the node's
    // wrapper. A change of the children changes it (a node of a document with no client: a read fills it again).
    struct LiveLists
    {
        Ref<Node> node;  ///< the key stays valid until the entry goes (with `Node::hasLiveLists` false)
        const void* nodes = nullptr;
        const void* elements = nullptr;
    };
    std::unordered_map<const Node*, LiveLists> liveLists;
    std::size_t liveListsKept = 0;  ///< entries after the last sweep
    Value spliceFn;                 ///< Array.prototype.splice as it was at the start
    Value liveList(Node& node, bool elements);
    void liveListsChanged(Node& parent, Node* added, Node* removed);
    Value rect(float x, float y, float w, float h);

    // Definitions.
    void method(Value& object, std::string_view name, script::NativeFunction fn, int arity = 0);
    void accessor(Value& object, std::string_view name, script::NativeFunction get, script::NativeFunction set = nullptr);
    Value makeClass(std::string_view name, Value& proto, const Value& parentProto, script::NativeFunction ctor = nullptr);
    std::string windowName;  ///< window.name
    Value currentEvent = Value::undefined();  ///< window.event: the event whose listener runs (undefined in a shadow tree)
    std::string classNames;  ///< of makeClass, comma-separated: their prototypes get a Symbol.toStringTag after the prelude
    [[noreturn]] void throwDom(std::string_view name, std::string_view message);
    [[noreturn]] void throwType(std::string_view message);

    // Errors and jobs.
    void report(const script::Exception& e);
    void reportError(std::string_view message);
    template <class F>
    bool guarded(F&& f)
    {
        Here here(*this);
        try {
            f();
            return true;
        } catch (const script::Exception& e) {
            report(e);
        } catch (const script::Error& e) {
            reportError(e.what());
        }
        return false;
    }
    void microtaskCheckpoint();

    // Events.
    bool fire(EventTarget& target, std::string_view type, bool bubbles = false, bool cancelable = false);
    void setPayload(Event& event, const Value& payload);
    Value payloadOf(Event& event);
    Value compileHandler(Element* element, EventTarget& target, Atom attribute, std::string_view body);
    void addListener(EventTarget& target, Atom type, const Value& callback, bool capture, bool once, bool passive,
                     bool attribute = false);
    Value attributeHandler(EventTarget& target, Atom type);
    void setAttributeHandler(EventTarget& target, Atom type, const Value& handler);

    // Custom elements.
    CustomElementDefinition* definitionFor(const Element& element);
    void upgrade(Element& element);
    /// Upgrades the custom elements of a tree that a wrapper holds.
    void upgradeTree(Node& root);
    void connected(Node& subtree, bool isConnected);
    /// Upgrades an element that waits for it, and runs its callbacks that wait. Each element has a queue: a child that the
    /// connectedCallback of its parent removes gets its own connectedCallback before its disconnectedCallback.
    void react(Element& element);
    void connectedCallback(Element& element, bool isConnected);
    std::unordered_map<Element*, std::vector<bool>> reactions;  ///< the callbacks that wait: true: connected

    // Mutation observers.
    std::vector<MutationObserverState*> observers;
    Value deliverObservers;  ///< the microtask that delivers the records
    bool deliveryQueued = false;
    void childListChanged(Node& parent, Node* added, Node* removed);
    void attributeMutated(Element& element, Atom name, const std::string* oldValue);
    void characterDataChanged(CharacterData& node, const std::string& oldValue);
    void queueRecord(MutationObserverState& o, const Value& record);

    // Slots: a change of the nodes that one shows fires slotchange at it, in a microtask after the changes.
    std::vector<Ref<Element>> slotsToCheck;
    Value checkSlots;  ///< the microtask
    bool slotCheckQueued = false;
    void slotsMayChange(Node& parent, Node* changed);
    void noteSlots(Node& shadowRoot);

    // Installation, by file.
    /// A script of the engine, with the image of its code for the next contexts.
    struct EmbeddedScript
    {
        std::mutex lock;
        std::vector<std::uint8_t> image;
        bool made = false;
    };
    void runEmbedded(EmbeddedScript& script, std::string_view source, const char* name);
#if WEBKIT_WITH_SELECTION
    void installSelection();
    Value clipboardHook;  ///< of selection.js: the event of a clipboard command
    Value editHook;       ///< of editing.js: what a key or a command does to the content
#endif
#if WEBKIT_WITH_EVENT_STREAMS || WEBKIT_WITH_SERVICE_WORKERS
    std::unordered_map<std::uint64_t, std::uint64_t> followingLoads;  ///< the load of a preflight → the load after it
#endif
#if WEBKIT_WITH_SERVICE_WORKERS
    std::unordered_map<std::uint64_t, Value> workerReplies;  ///< the functions that wait for register() and update()
    std::uint64_t lastWorkerReply = 0;
    void nativesOfServiceWorkers();  ///< before the prelude, which gives them its tools
    void installServiceWorkers();
    Value serviceWorkerHook;  ///< of service_worker.js: the events
    Value serviceWorkerView(const ServiceWorkerView* view);
    Value serviceWorkerView(const ServiceWorkerView::Worker& worker);
    Value serviceWorkerClient(const ServiceWorkerClient& client);
    Value opaqueResponse(std::shared_ptr<ResourceResponse> response);
#endif
#if WEBKIT_WITH_WEB_AUDIO
    void installWebAudio();
    std::vector<float> callScript(SoundContext& context, int node, double time, const std::vector<float>& input);
    void soundEvent(SoundContext& context, audio::GraphEvent& event);
    void soundChanged();
    void stopSounds();
    std::vector<std::weak_ptr<SoundContext>> sounds;
    std::unordered_map<std::uint64_t, Value> decodes;  ///< the functions that wait for decodeAudioData
    std::uint64_t lastDecode = 0;
    int lastSound = 0;
    Value audioHook;  ///< of web_audio.js
#endif
#if WEBKIT_WITH_GEOLOCATION || WEBKIT_WITH_NOTIFICATIONS
    std::unordered_map<std::uint64_t, Value> serviceCalls;  ///< the functions that hear of a place or a notification
    std::uint64_t newServiceCall(const Value& function);
    /// Calls the function with the values, in a later task, from any thread; the last time with `end`.
    std::function<void(std::function<std::vector<Value>()> values, bool end)> serviceCaller(std::uint64_t id);
#endif
#if WEBKIT_WITH_GEOLOCATION
    void installGeolocation();
    void stopWatches();
    std::unordered_map<std::uint64_t, std::shared_ptr<Geolocation>> watches;
#endif
#if WEBKIT_WITH_NOTIFICATIONS
    void installNotifications();
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    void nativesOfSharedWorkers();  ///< before the prelude, which gives them its tools
    void installSharedWorkers();
    void leaveSharedWorkers();
    Value sharedWorkerHook;  ///< of shared_worker.js, in a worker
    Impl* sharedOwner = nullptr;  ///< that of the top page, which has the shared workers of this page
    std::shared_ptr<bool> sharedOwnerAlive;
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    void installMediaStream();
    Value streamTools;  ///< of media_stream.js, for the other scripts
    std::unordered_map<std::uint64_t, Value> streamCalls;  ///< the functions that wait for a device
    std::uint64_t lastStreamCall = 0;
#endif
#if WEBKIT_WITH_WEBRTC
    void installWebRtc();
    void closePeers();
    struct ScriptPeer;
    std::unordered_map<std::uint64_t, std::shared_ptr<ScriptPeer>> peers;
    std::uint64_t lastPeer = 0;
#endif
#if WEBKIT_WITH_MEDIA_SOURCE
    void installMediaSource();
    Value mediaSourceHook;  ///< of media_source.js
#endif
    void setUpContext();
    void installEvents();
    void installNodes();
    void installWindow(const std::vector<std::string>& messageHandlers);
    void installTimers();
    void installCanvas();
    /// Strict fingerprint protection: the site whose pattern canvas pixels get (the site of the top page).
    std::string canvasNoiseSite();
    void installWorkers();
    void installCrypto();
    /// The prelude's function for the messages from other frames (json, buffers, origin, source frame).
    Value frameListener;

    // Dedicated workers that this context made (bindings_worker.cpp), by id.
    struct Worker;
    struct WorkerDeleter
    {
        void operator()(Worker* worker) const;  ///< (where Worker is complete)
    };
    std::unordered_map<int, std::unique_ptr<Worker, WorkerDeleter>> workers;
    int nextWorker = 0;
    void load(Worker& worker, const char* destination);

    // Canvases that drew since the last paint: their pictures are taken before it (Bindings::updateCanvases).
    std::vector<Canvas2D*> dirtyCanvases;
    void canvasChanged(Canvas2D& canvas);
    /// Every 2D context, to let go of the script values they hold before the context goes.
    std::vector<Canvas2D*> canvases;
    void releaseCanvases();
    /// The picture of an image source (an image, a canvas, a video). `ok` is false for a value that is none.
    std::shared_ptr<platform::Image> canvasImage(const Value& v, bool& ok);
    bool foreignImage = false;  ///< the last result of canvasImage has pixels that the page must not read
    std::map<const Node*, std::pair<Value, int>> held;  ///< see Bindings::hold
#if WEBKIT_WITH_WEBGL
    // WebGL (bindings_webgl.cpp).
    void installWebGL();
    void makeWebGL();  ///< the interfaces, at their first use
    Value webglContext(Element& canvas, Value wrapper, const std::string& type, const Value& options);
    WebGLContext* webglOf(Element& canvas);
    std::shared_ptr<platform::Image> webglPicture(WebGLContext& context);
    void webglResized(WebGLContext& context);
    void updateWebGL();
    bool webglMade = false;
    std::vector<Value> webglProtos;
    Value webglContextProto[2], webglLocationProto, webglInfoProto, webglPrecisionProto, webglHidden, webglArrays[3];
    std::vector<WebGLContext*> webgls;
#endif

    // Timers.
    void timerFired(int id);
};

/// The event handler attributes ("onclick", ...): the event type of an "on*" name, or an empty atom.
Atom handlerEventType(Document& doc, std::string_view attributeName);

}  // namespace webkit
