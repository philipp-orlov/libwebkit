// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The page of a web view: one document at a time, with its script bindings, its loads (the document, scripts,
// style sheets, images, fonts), navigation and history, the frame loop (animation frames, style, layout, paint) and
// the input (input.cpp).
#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "css/parser.hpp"
#include "dom/document.hpp"
#include "dom/rare.hpp"
#include "html/parser.hpp"
#include "js/bindings.hpp"
#include "layout/layout.hpp"
#include "mem/arena.hpp"
#include "net/loader.hpp"
#include "page/animations.hpp"
#include "page/csp.hpp"
#include "page/image_resource.hpp"
#include "paint/painter.hpp"
#include "style/resolver.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

/// The form-associated controls of a form, in tree order.
std::vector<Element*> formControls(Element& form);
std::vector<Element*> selectOptions(Element& select);
/// The index of the selected option of a single select (-1: none).
int selectedIndexOf(Element& select);
// Form controls (input.cpp).
bool isTextField(const Element& e);
std::string fieldValue(const Element& e);
bool isDisabled(const Element& e);
bool isFocusable(const Element& e);

#if WEBKIT_WITH_SERVICE_WORKERS
struct ServiceWorkerClient;
struct ServiceWorkerRegistration;
#endif

class Page final : public ScriptHost, public DocumentClient
{
public:
    /// `parent` and `owner`: the page of an <iframe>, `owner`, in the document of `parent`.
    Page(WebView& view, const WebViewConfiguration& configuration, Page* parent = nullptr, Element* owner = nullptr);
    ~Page() override;
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    // Navigation (webview.cpp calls these).
    Navigation load(const URLRequest& request, NavigationType type, int historyIndex = -1);
    Navigation loadHtml(const std::string& html, const Url& baseUrl);
    void stop();
    Navigation goTo(int offset);
    BackForwardList history;
    Navigation navigation;  ///< the latest one
    bool loading = false;
    double progress = 0;
    bool openedByScript = false;

    // Frames.
    bool isMainFrame() const { return parent_ == nullptr; }
    /// The page of an <iframe> of this document, or null.
    Page* frameOf(const Element& iframe) const;

    // Script.
    void evaluate(const std::string& source, std::function<void(const std::string&, const Error*)> completion);

    // Size and drawing.
    void setViewport(float width, float height);
    void setZoom(float zoom);
    void setDeviceScale(float scale);
    /// The user prefers a dark color scheme (prefers-color-scheme, and the pages that take a dark scheme).
    void setDark(bool dark);
    void pictureChanged(Node& source, Node& picture);
    float viewWidth = 800, viewHeight = 600;  ///< in view points
    float zoom = 1, deviceScale = 1;
    float pageScrollX = 0, pageScrollY = 0;
    LayoutResult layoutResult;
    std::uint64_t fullStylePasses = 0;  ///< the passes that computed every style of the document
    std::uint64_t layoutPasses = 0;     ///< the layouts: each makes all boxes again
    std::uint64_t paintOnlyUpdates = 0; ///< the style changes that kept the boxes (only what the painter reads changed)
    /// For tests: after each update that kept the boxes, make the layout too and compare the two display lists.
    static bool verifyPaintOnly;
    static std::uint64_t paintOnlyMismatches;
    /// For tests: after each style pass for a part of the tree, compute all styles too and compare the two display lists.
    static bool verifyRestyle;
    static std::uint64_t restyleMismatches;
    const DisplayList& paint();
    /// (The main frame) how the picture changed since the last call.
    Damage takeDamage();
    Document* currentDocument() { return doc_.get(); }

    // Input (input.cpp).
    void mouseMove(float x, float y, int modifiers);
    void mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers);
    void mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers);
    void mouseExit();
    void wheel(float x, float y, float dx, float dy, int modifiers);
    bool keyDown(const KeyEventInfo& key);
    void keyUp(const KeyEventInfo& key);
    void insertText(const std::string& text);
    bool dragMove(float x, float y, int modifiers, const std::vector<std::string>& types);
    void dragExit();
    void dropFiles(float x, float y, int modifiers, std::vector<WebFile> files);
    void setViewFocused(bool focused);
    bool editableFocus() const;
    void copy();
    void cut();
    void paste();
    void selectAll();
    std::string selectedText() const;
#if WEBKIT_WITH_CLIPBOARD
    bool writeClipboard(const std::string& text) override;
    bool copyCommand(bool cut) override;
#endif
#if WEBKIT_WITH_SELECTION
    // The selection (selection.cpp).
    void getSelection(SelectionPoint& anchor, SelectionPoint& focus) override;
    void setSelection(const SelectionPoint& anchor, const SelectionPoint& focus) override;
    void extendSelection(const SelectionPoint& anchor, const SelectionPoint& focus, bool keepGoal) override;
    SelectionPoint caretFromPoint(float x, float y) override;
    bool caretRect(const SelectionPoint& point, Rect& out) override;
    SelectionPoint moveCaret(const SelectionPoint& from, CaretUnit unit, bool forward) override;
    std::string selectionText() override;
    void revealCaret() override;
    /// The element that makes the node editable; null: none (always null without WEBKIT_WITH_EDITING).
    Element* editingHostOf(const Node* node) override;
#endif
    bool find(const std::string& text, bool backwards, bool caseSensitive);
    int countMatches(const std::string& text, bool caseSensitive);
    // Accessibility (accessibility.cpp).
    AccessibilityNode accessibilityTree();
    bool accessibilityPress(std::uint64_t id);
    bool accessibilityFocus(std::uint64_t id);

    // ScriptHost
    Document& document() override { return *doc_; }
    platform::Platform& platform() override { return platform_; }
    Loader& loader() override { return loader_; }
    void blobRevoked(const std::string& url) override;
    CookieJar& cookies() override;
    LayoutBox* updateLayout() override;
    void updateStyle() override { updateLayout(); }
    void resolveHiddenStyle(Element& element) override;
    const css::MediaEnvironment& media() override;
    float viewportWidth() override { return viewWidth / zoom; }
    float viewportHeight() override { return viewHeight / zoom; }
    /// The viewport without the room of its scroll bars: what the page is laid out in.
    float portWidth() override { return viewportWidth() - barWidth_; }
    float portHeight() override { return viewportHeight() - barHeight_; }
    float documentWidth() override { return std::max(portWidth(), layoutResult.documentWidth); }
    float documentHeight() override { return std::max(portHeight(), layoutResult.documentHeight); }
    float scrollX() override { return pageScrollX; }
    float scrollY() override { return pageScrollY; }
    void scrollTo(float x, float y) override;
    void elementScrolled(Element& element) override;
    void focusElement(Element* element, bool preventScroll = false) override;
    void setPointerCapture(Element* element) override { capture_ = element; }
    Element* pointerCapture() override { return capture_.get(); }
    std::vector<std::string> fontFaceKeys() override
    {
        std::vector<std::string> keys;
        for (const auto& [key, weightAndRange] : fontsRequested_)
            keys.push_back(key + "\n" + weightAndRange);
        return keys;
    }
    int fontsPending() override { return fontsPending_; }
    Element* focusedElement() override { return focused_.get(); }
    void scheduleAnimationFrame() override { scheduleFrame(); }
    void canvasChanged() override { invalidate(); }
    MediaInfo mediaInfo(Element& element) override;
    /// An element plays, not muted, with a volume above 0.
    bool playingAudio() const;
    void mediaLoad(Element& element) override;
    bool mediaPlay(Element& element) override;
    void mediaPause(Element& element) override;
    void mediaSeek(Element& element, double seconds) override;
    void mediaSet(Element& element, double volume, bool muted, double rate) override;
    std::string mediaCanPlay(std::string_view type) override { return platform_.canPlayMedia(type); }
#if WEBKIT_WITH_MEDIA_SOURCE
    void addMediaSource(const std::string& url) override { mediaSources_.insert(url); }
    void removeMediaSource(const std::string& url) override { mediaSources_.erase(url); }
    bool hasMediaSource(const std::string& url) override { return mediaSources_.count(url) > 0; }
    platform::MediaSource* mediaSource(const std::string& url) override;
#endif
#if WEBKIT_WITH_GEOLOCATION
    std::shared_ptr<Geolocation> geolocation() override;
#endif
#if WEBKIT_WITH_NOTIFICATIONS
    std::shared_ptr<Notifications> notifications() override;
    bool userGesture() override { return monotonicMilliseconds() - gestureTime_ < 5000; }
#endif
#if WEBKIT_WITH_SHARED_WORKERS
    Bindings* topBindings() override { return topPage().bindings_.get(); }
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
    std::shared_ptr<MediaCapture> mediaCapture(bool camera, bool microphone) override;
    void mediaSetStream(Element& element, std::optional<media::Tracks> tracks) override;
#endif
#if WEBKIT_WITH_PERMISSIONS
    /// The feature of the `allow` attribute of the frames ("camera"): the top page has it, and a frame of another origin only with it.
    bool featureAllowed(std::string_view name) const;
#endif
#if WEBKIT_WITH_WEBRTC
    std::shared_ptr<DatagramNetwork> datagramNetwork() override;
#endif
#if WEBKIT_WITH_WEB_AUDIO
    bool userActive() override { return userActive_; }
    void scriptSound(bool on) override;
#endif
    bool requestFullscreen(Element& element) override;
    void exitFullscreen() override;
    Element* fullscreenElement() override { return fullscreen_.get(); }
    bool fullscreenEnabled() override;
    void navigate(const Url& url, bool replace) override;
    void reload() override;
    void historyGo(int delta) override;
    int historyLength() override { return int(history.entries_.size()); }
    void historyPush(const Url& url, const std::string& state, bool replace) override;
    std::string historyState() override;
    std::vector<std::pair<std::string, std::string>>& storage(const std::string& origin, bool session) override;
    std::vector<std::pair<std::string, std::string>>& databases(const std::string& origin) override;
    void storageChanged(const std::string& origin, bool databases, const std::string* name, const std::string* value) override;
    std::string scriptCookies(const Url& url) override;
    void setScriptCookie(const Url& url, std::string_view line) override;
    void consoleMessage(ConsoleLevel level, std::string_view text) override;
    std::string checkRequest(Url& url, const char* destination) override { return checkRequest(url, destination, nullptr); }
    /// `from`: the element that asks (its nonce can allow the request).
    std::string checkRequest(Url& url, const char* destination, const Element* from);
    bool runtimeCodeAllowed() override { return csp_.allowsEval(); }
#if WEBKIT_WITH_SERVICE_WORKERS
    std::vector<std::pair<std::string, std::string>>& caches(const std::string& origin) override;
    void cacheChanged(const std::string& origin, const std::string& name, const std::string* value) override;
    ServiceWorkers* serviceWorkers() override;
    /// This document as the workers see it, and the registration that controls it (null: none).
    ServiceWorkerClient serviceWorkerClient() const;
    const std::shared_ptr<ServiceWorkerRegistration>& serviceWorkerController() const { return controller_; }
#endif
    bool inlineHandlerAllowed() override
    {
        return scripts_.javaScript && inlineAllowed("script-src", nullptr, std::string_view(), "an event handler attribute");
    }
    std::string firstParty() override;
    bool strictFingerprintProtection() override { return config_.strictFingerprintProtection; }
    bool jitAllowed() override { return scripts_.jit; }
    bool webAssemblyAllowed() override { return scripts_.webAssembly; }
    /// The connection of the document (https): the TLS version and the issuer of the server's certificate.
    const std::string& tlsVersion() const { return tls_.first; }
    const std::string& tlsIssuer() const { return tls_.second; }
    /// The key of the storage of `origin` in this page: the site of the top page, "^", the origin.
    std::string storageKey(const std::string& origin) const;
    /// True after the document, or a frame of it, got content with http while it has https itself.
    bool showedInsecureContent() const { return insecureContent_; }
    /// Tracker blocking: the hosts that the page and its frames did not get, with the count of requests.
    const std::vector<std::pair<std::string, int>>& blockedTrackers() const { return blockedTrackers_; }
    void alert(const std::string& message) override;
    bool confirm(const std::string& message) override;
    bool prompt(const std::string& message, const std::string& defaultText, std::string& result) override;
    void scriptMessage(const std::string& name, const std::string& body) override;
    bool openWindow(const Url& url, const std::string& target) override;
    void closeWindow() override;
    std::string userAgent() override;
    void titleChanged() override;
    void submitForm(Element& form, Element* submitter) override;
    bool click(Element& element) override;
    std::uint64_t frameId() override { return frameId_; }
    std::uint64_t parentFrameId() override { return parent_ ? parent_->frameId_ : 0; }
    std::uint64_t frameIdOf(Element& iframe) override;
    std::vector<std::uint64_t> childFrameIds() override;
    std::string frameUrl() override { return doc_ ? doc_->url.href() : std::string(); }
    bool frameInitialBlank() override { return replaceBlank_ || initialBlank_; }
    Bindings* scriptBindings() override { return bindings_.get(); }
    Bindings* scriptPeer() override;
    Element* frameOwner() override { return owner_; }

    // DocumentClient
    void nodeInserted(Node& node) override;
    void nodeRemoved(Node& node, Node& oldParent) override;
    void attributeChanged(Element& element, Atom name, const std::string* oldValue) override;
    void characterDataChanged(CharacterData& node, const std::string& oldValue) override;
    void stateChanged(Element& element) override;
    void pointerStateChanged(Element& element, bool read, bool readInHas) override;
    void styleSheetsChanged(Node& scope) override;

    /// A change that needs a new frame (style, layout and paint).
    void invalidate();
    void scheduleFrame();

private:
    struct PendingScript
    {
        Ref<Element> element;
        Url url;
        std::string source;
        script::ParsedScript parsed;  ///< of a large source: made on another thread
        bool module = false;
        bool ready = false;
        bool failed = false;
    };
    /// See Bindings::hold.
    void holdElement(Element& element, bool on);
    struct ImageWaiter
    {
        Ref<Element> element;
        std::shared_ptr<ImageResource> resource;
    };

    // Navigation and the document.
    /// `referrerPolicy`: of the link that starts the navigation, when it is not the policy of the document.
    /// `fromPage`: the page started it (a link, a form, a script), not the application.
    void startNavigation(URLRequest request, NavigationType type, bool replace, int historyIndex, bool fromScript,
                         std::optional<ReferrerPolicy> referrerPolicy = std::nullopt, bool fromPage = false);
    void beginLoad(const Url& url, const URLRequest& request, NavigationType type, bool replace, int historyIndex);
    void receive(ResourceResponse&& response, NavigationType type, bool replace, int historyIndex);
    void commit(const Url& url, const std::string& html, const std::string& mimeType, bool replace, int historyIndex,
                NavigationType type, const URLRequest& request);
    void tearDown();
    void fail(const Error& error, bool provisional);
    void changed();
    bool sameDocumentNavigation(const Url& url, NavigationType type, bool replace, int historyIndex);
    void scrollToFragment(const std::string& fragment);

    // Parsing and scripts.
    void continueParsing();
    void finishParsing();
    void runDeferred();
    void prepareScript(Element& script, bool parserInserted);
    void runScript(PendingScript& script);
    void fireSimpleEvent(EventTarget& target, const char* type, bool bubbles = false, bool cancelable = false);
    void checkLoadComplete();
    void elementClosed(Element& element);
    void runUserScripts(UserScriptInjectionTime time);
    /// refusedByNosniff, with a message for the console.
    bool typeRefused(const ResourceResponse& response, bool script);
    /// Content-Security-Policy for inline content, with a message for the console when the policy refuses it. `element`:
    /// the <script> or <style> that has the content; null for an attribute. `what`: the thing, for the message.
    bool inlineAllowed(const char* directive, const Element* element, std::string_view content, const char* what);
    /// Tell the document what its policy says (after the policy changed).
    void applyPolicy();
    void metaChanged(Element& meta);  ///< a <meta> element is in the document: what it says to the page

    // Subresources.
    /// `destination`: what the resource is for, as Sec-Fetch-Dest names it ("script", "style", "image", "font").
    /// `from`: the element that asks, for its referrer policy.
    /// `headers`: more request headers (a Range).
    std::uint64_t loadResource(const Url& url, std::function<void(ResourceResponse&&)> done, bool counts = true,
                               const char* destination = "empty", const Element* from = nullptr, HeaderList headers = {});
    /// The referrer policy of a request that `element` makes (rel="noreferrer", referrerpolicy), else of the document.
    ReferrerPolicy referrerPolicyOf(const Element* element) const;
    void loadStyleSheet(Element& link);  ///< also the fetch of a <link rel=preload>, which fires load or error
    void loadImports(const std::shared_ptr<css::StyleSheet>& sheet, std::function<void()> done);
    void loadFonts(const std::shared_ptr<css::StyleSheet>& sheet);
    void loadImage(Element& img);
    std::shared_ptr<ImageResource> image(const std::string& url, bool counts, const Element* from = nullptr);
    void imageArrived(const std::shared_ptr<ImageResource>& resource);
    void scheduleImageSweep();
    /// Releases the images of revoked blob: URLs that nothing uses.
    void sweepImages();
    std::size_t releaseRevokedImages();  ///< returns the bytes of the revoked images that are still in use
    void collectSheets(std::vector<std::shared_ptr<css::StyleSheet>>& out);
    void watchSubtree(Node& node);

    // The frame loop.
    void frame();
    /// The CSS animations and transitions: their step for this frame, and their events.
    Animations animations_;
    void runAnimations();
    void clampScroll();
    /// Puts the boxes with position: sticky where the scroll offsets say (after a layout, after a scroll).
    void placeStickyBoxes();

    // The pages of the <iframe>s.
    struct Frame
    {
        Ref<Element> element;
        std::unique_ptr<Page> page;
        bool loading = false;  ///< its document loads, and the load event of this page waits for it
    };
    void startFrame(Element& iframe);
    bool initialBlank_ = false;  ///< (a frame) the empty document it has until its own comes loads now: no load event
    bool replaceBlank_ = false;  ///< (a frame) it shows that empty document: the next document takes its history entry
    /// Drop the frames whose element left the document (all: every frame). A page goes in a later task, as its own
    /// code may be on the stack.
    void dropFrames(bool all);
    /// Give each frame the size of its element's content box.
    void sizeFrames();
    /// (A frame) its document loaded or failed: the load event of its element. The event of a frame with an empty
    /// document (no src, about:blank) comes at once, as in Safari; that of another document in a later task.
    void frameDone();
    /// The load event of the element of a frame; the load event of this page waits for it no more.
    void frameLoaded(Element& owner);
    /// Start the lazy frames (loading=lazy) that came near the viewport.
    void startLazyFrames();
    bool nearViewport(const Element& element);
    std::vector<Ref<Element>> lazyFrames_;
    NavigationDelegate* navigationDelegate() const { return parent_ ? nullptr : view_.navigationDelegate; }
    Page* parent_ = nullptr;
    Element* owner_ = nullptr;
    std::uint64_t frameId_ = 0;
    std::vector<Frame> frames_;
    std::vector<std::unique_ptr<Page>> droppedFrames_;
    /// The frame of an <iframe> under (cx, cy) in this page's viewport, with the point in that frame's viewport.
    Page* frameAt(Element* element, float cx, float cy, float& fx, float& fy);
    /// The point (cx, cy) of this page's viewport in the viewport of `frame`.
    bool framePoint(const Page& frame, float cx, float cy, float& fx, float& fy);
    /// The frame whose <iframe> has the focus: it gets the keys.
    Page* focusedFrame() const { return focused_ ? frameOf(*focused_) : nullptr; }
    Page* mouseFrame_ = nullptr;  ///< the frame that has the pressed mouse button
    Page* hoverFrame_ = nullptr;  ///< the frame under the mouse
    Page* dragFrame_ = nullptr;   ///< the frame under dragged files

    // Input helpers (input.cpp).
    friend struct InputHandler;
    Element* elementAt(float x, float y, HitResult* hit = nullptr);
    void setHover(Element* element);
    void setFocus(Element* element, bool fromUser, bool preventScroll = false);
    bool dispatchMouse(Element* target, const char* type, float x, float y, int button, int buttons, int detail,
                       int modifiers, Element* related = nullptr, bool trusted = true);
    Ref<Event> mouseEvent(Element& target, const char* type, float x, float y, int button, int buttons, int detail, int modifiers,
                          Element* related, bool trusted);
    /// An event of a drag from outside the page (Bindings::dispatchDrag).
    bool dispatchDrag(Element& target, const char* type, float x, float y, int modifiers, const std::vector<std::string>& types,
                      const std::vector<WebFile>* files, Element* related);
    /// A click on `target`, and its activation unless a listener cancels it.
    void click(Element& target, float x, float y, int detail, int modifiers, bool trusted = true);
    void activate(Element& element, int modifiers);
    void downloadLink(const Url& url, const std::string& name, Element* link);  ///< a link with the download attribute
    bool editKey(Element& field, const KeyEventInfo& key);
    void insertIntoField(Element& field, const std::string& text, const char* inputType);
    /// The "paste" event with the text and the files of the clipboard. False: do not insert the text.
    bool pasteEvent(Element& to, const std::string& text);
    void fireInput(Element& field, const char* inputType, const std::string& data);
    void fireChange(Element& field);
    /// Gives a range input the value (on a step, in its limits) and sends `input` when it changed.
    void setRange(Element& input, double value);
    /// Gives a range input the value at the client x of the pointer.
    void dragRange(Element& input, float cx, float cy);
    void caretTick();
    /// Scroll the page so that the element shows: at the top, or (ifNeeded) only as far as it must.
    void scrollIntoView(Element& element, bool ifNeeded = false);
    bool scrollBy(Element* from, float dx, float dy);
    void focusNext(bool backwards);
    void chooseOption(Element& select);
    /// A list box: the option `index` becomes the selected one. In a list for many options: with `toggle` only its
    /// own state changes, with `extend` all from the option chosen last to it are selected. Sends input and change.
    void selectInList(Element& select, int index, bool toggle, bool extend);
    /// A file field: the panel of the application, then the files with input and change.
    void chooseFiles(Element& input) override;
    void setFiles(Element& input, std::vector<WebFile> files);
    void resetForm(Element& form);
    void setActive(Element* element, bool on);
    Element* editableField() const;
#if WEBKIT_WITH_SELECTION
    SelectionPoint selectionAnchor_, selectionFocus_;
    bool selectionEvent_ = false;  ///< a selectionchange event waits
    bool selecting_ = false;       ///< a drag selects
    int selectClicks_ = 1;         ///< the drag selects characters, words (2) or blocks (3)
    SelectionPoint selectStart_, selectEnd_;  ///< what the press of the drag selected
    float caretGoalX_ = -1, nextGoalX_ = -1;  ///< where moves to other lines keep the caret; -1: where it is
    void selectionChanged();
    void selectionNodeInserted(Node& node);
    void selectionNodeRemoved(Node& node, Node& oldParent, const Node* next);
    void selectionTextChanged(CharacterData& node);
    /// The selection in tree order; false when it is empty.
    bool selectionRange(SelectionPoint& start, SelectionPoint& end) const;
    SelectedText selectedNodes() const;
    bool selectionCaret(Rect& out);  ///< the caret to paint, on the page; false: none now
    void selectUnit(const SelectionPoint& at, int clicks, SelectionPoint& start, SelectionPoint& end);
    void selectionMouseDown(Element* target, float x, float y, int clicks, int modifiers);
    void selectionMouseMove(float x, float y);
    void selectAllText();
    /// The event of a copy, cut or paste, then what it does. `field`: the text field with the focus, or null.
    bool clipboardCommand(const char* type, Element* field);
#endif
#if WEBKIT_WITH_EDITING
    bool editHostKey(const KeyEventInfo& key);  ///< a key in the editing host that has the focus (editing.cpp)
#endif
    Ref<Node> findFrom_;
    std::size_t findOffset_ = 0;

    WebView& view_;
    WebViewConfiguration config_;
    platform::Platform& platform_;
    std::shared_ptr<WebsiteDataStore> store_;
    Loader loader_;
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> sessionStorage_;

    // Video and audio (media.cpp).
    struct Media
    {
        Ref<Element> element;
#if WEBKIT_WITH_MEDIA_SOURCE
        std::shared_ptr<platform::MediaSource> source;  ///< (`src` is its URL)
        int width = 0, height = 0;                      ///< of the video: a stream can change it
        bool loadedData = false;                        ///< the loadeddata event went
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE
        std::optional<media::Tracks> tracks;  ///< srcObject
#endif
        std::unique_ptr<platform::MediaPlayer> player;
        std::string src;
        bool paused = true, ended = false, seeking = false, muted = false;
        bool shown = false;      ///< it played or it moved in time: its frames show, not its poster
        bool connected = false;  ///< the element was in the document at the last look
        int readyState = 0, networkState = 0, error = 0;
        double duration = 0, volume = 1, rate = 1;
        double seekTarget = 0, seekStart = 0;  ///< the time asked for; when (ms)
        double lastTimeUpdate = 0;             ///< when the last timeupdate event went (ms)
        bool held = false;       ///< see holdElement: it plays or loads
        double framesUntil = 0;                ///< look for a new frame until then (ms): after the load and after a seek
    };
    std::vector<std::unique_ptr<Media>> players_;
    bool mediaTimer_ = false;
#if WEBKIT_WITH_MEDIA_SOURCE
    std::set<std::string> mediaSources_;  ///< the blob: URLs that name a MediaSource
    /// The state of a player of a MediaSource goes to the element. True: look again soon.
    bool mediaSourceTick(Media& m, const platform::MediaState& s);
#endif
    Media* mediaOf(Element& element, bool create);
    void holdMedia(Media& m);
    /// Reads the players: new states, events, frames. Runs on a timer while a player loads, plays or seeks.
    void mediaTick();
    void scheduleMediaTick(double milliseconds);
    /// Sends a simple event to the element in a later task.
    void mediaEvent(Element& element, const char* type);
    bool playingAudio_ = false;  ///< the last value given to UIDelegate::playingAudioChanged
    // Full screen (fullscreen.cpp): the element of this document; in a frame, the element of the frame in each page
    // above is full screen too.
    Ref<Element> fullscreen_;
    bool fullscreenShown_ = false;  ///< (the top page) the last value given to UIDelegate::fullscreenChanged
    Page& topPage();
    /// Make `element` (null: none) the full screen element of this document, with the events.
    void setFullscreen(Element* element);
    /// End full screen in this page and its frames.
    void clearFullscreen();
    /// (The top page) tell the UI delegate when full screen began or ended.
    void updateFullscreenShown();
    /// Tells the UI delegate when playingAudio() changed.
    void updatePlayingAudio();

    Ref<Document> doc_;
    std::unique_ptr<Bindings> bindings_;
    /// Bindings of a document that went while a script of another frame of its context ran: they go in a later task.
    std::vector<std::unique_ptr<Bindings>> retiredBindings_;
    std::unique_ptr<HtmlParser> parser_;
    std::uint64_t generation_ = 0;  ///< changes with each document: late callbacks of an older one do nothing
    std::uint64_t provisional_ = 0;
    bool insecureContent_ = false;  ///< see showedInsecureContent
    std::shared_ptr<const Blocklist> trackers_;                     ///< the list of trackers to block; null: no blocking
    std::vector<std::pair<std::string, int>> blockedTrackers_;      ///< see blockedTrackers (of the top page)
    /// The site of the top page is not one of the exceptions of the configuration.
    bool trackerBlockingOn() const;
    void trackerBlocked(const std::string& host);
    WebViewConfiguration::ScriptSettings scripts_;  ///< of the document: from the configuration, or of the site of the top page
    csp::PolicyList csp_;                               ///< the Content-Security-Policy of the document
    std::vector<std::string> commitCsp_;                ///< what the next committed document gets: its policy headers
    std::unordered_set<std::string> cspApprovedScripts_;  ///< the URLs of the <script> elements that the policy allowed
    bool baseRefused_ = false;                          ///< the console has the message about a <base> that is refused
    std::optional<ReferrerPolicy> navigationReferrerPolicy_;  ///< of the navigation that started last (see startNavigation)
    std::string navigationFirstParty_;                        ///< and the host of the page that started it; empty: the application
    std::pair<std::string, std::string> commitTls_;  ///< what the next committed document gets: TLS version, issuer
    std::pair<std::string, std::string> tls_;        ///< of the document: TLS version, issuer
    std::string commitReferrer_;                              ///< what the next committed document gets: its referrer
    ReferrerPolicy commitReferrerPolicy_ = ReferrerPolicy::Default;  ///< and its Referrer-Policy header
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
#if WEBKIT_WITH_SERVICE_WORKERS
    friend class ServiceWorkers;
    friend class ServiceWorkerHost;
    std::unique_ptr<ServiceWorkers> serviceWorkers_;         ///< of the tab (the top page), made at the first use
    std::shared_ptr<ServiceWorkerRegistration> controller_;  ///< its worker answers the loads of the document
#endif

    // The document's loads.
    std::vector<std::uint64_t> loads_;
    int pending_ = 0;
    bool parsing_ = false;
    bool parserBlocked_ = false;
    bool finishedParsing_ = false;
    bool deferredDone_ = false;
    bool loadFired_ = false;
    std::vector<std::unique_ptr<PendingScript>> deferred_;
    std::size_t deferredIndex_ = 0;
    bool deferredWaiting_ = false;  ///< a deferred module runs
    int inlineModules_ = 0;
    bool restoreScroll_ = false;    ///< back or forward: the scroll position of the entry after the load
    float restoreX_ = 0, restoreY_ = 0;
    int loadsStarted_ = 0, loadsDone_ = 0;
    std::unordered_map<std::string, std::string> fontsRequested_;  ///< the faces asked for, with their weight and unicode-range as text
    int fontsPending_ = 0;  ///< font faces whose file has not come yet (document.fonts.ready waits for them)
    std::unordered_map<std::string, std::shared_ptr<ImageResource>> images_;
    std::unordered_set<std::string> revokedImages_;  ///< keys of images_ whose blob: URL is revoked
    std::size_t revokedImageBytes_ = 0;              ///< of those still in use after the last sweep
    std::uint64_t imageSweepTimer_ = 0;
    std::vector<ImageWaiter> imageWaiters_;

    // Style, layout, paint.
    mem::Arena styleArena_, layoutArena_;
    std::uint64_t laidOutVersion_ = ~std::uint64_t(0);
    std::uint64_t epoch_ = 1, laidOutEpoch_ = 0;
    /// Changes that need a new layout but keep the styles (an image arrived).
    std::uint64_t layoutEpoch_ = 1, laidOutLayoutEpoch_ = 0;
    /// The query containers' sizes in the last layout, for the @container rules; the elements are kept alive so
    /// their addresses are not reused.
    std::unordered_map<const Element*, ContainerSize> containerSizes_;
    std::vector<Ref<Element>> containerRefs_;
    bool usesContainerQueries_ = false;
    /// The resolver of the last full style pass, with its sheets. When only inline styles change after it, it
    /// computes those elements and the ones below them again; the rest keep their styles.
    std::vector<std::shared_ptr<css::StyleSheet>> resolverSheets_;
    std::unique_ptr<StyleResolver> resolver_;
    std::unordered_set<const Element*> hiddenStyled_;  ///< resolveHiddenStyle gave them a style since the last style pass
    std::size_t fullStyleBytes_ = 0;  ///< the style arena after the last full pass
    /// The elements to compute again with the elements below them, after changes since the last style pass; and the count
    /// of those changes.
    std::vector<Ref<Element>> styleChanged_;
    std::uint64_t styleChanges_ = 0;
    /// Note a change below `root` (null: compute the document again).
    /// `styleOnly`: the change can change boxes only through the styles (a class, a style attribute, :hover).
    /// `more`: one more root of a change that is counted already.
    void restyleBelow(Element* root, bool styleOnly = false, bool more = false);
    /// ... and what a :has() above that change can change (StyleResolver::hasRootOfTree and others), if one can.
    void restyleHas(const std::optional<Element*>& root, bool styleOnly = false);
    /// Note a change that changes no style (the text of a node): the boxes are made again.
    void relayoutOnly();
    /// Note that `parent` got its first child or lost its last one (:empty).
    void emptyChanged(Element& parent);
    bool styleOverflow_ = false;       ///< styleChanged_ is full: compute the document again
    bool verifyStylePending_ = false;  ///< verifyRestyle: the next paint compares
    /// All changes since the last style pass were `styleOnly`.
    bool styleOnly_ = true;
    /// The styles that restyleChanged replaced, for keepBoxes.
    struct OldStyle
    {
        Ref<Element> element;
        const ComputedStyle* style;
        const ComputedStyle* before;
        const ComputedStyle* after;
    };
    std::vector<OldStyle> oldStyles_;
    /// After restyleChanged: when no new style needs a new layout, the boxes stay and get the new styles. False: no
    /// box changed, and the layout must run.
    bool keepBoxes();
    bool verifyPending_ = false;
    /// A node with its subtree went into `parent` or out of it.
    void treeChanged(Node& node, Node& parent);
    /// The changes since the last style pass to nodes out of the document: they change no style and no box.
    std::uint64_t outsideChanges_ = 0;
    bool restyleChanged();
    bool measureContainers();
    css::MediaEnvironment media_;
    DisplayList displayList_;
    /// (The main frame) the list of the paint before, its scroll offsets, and the damage that the view has not taken.
    DisplayList paintedList_;
    float paintedScrollX_ = 0, paintedScrollY_ = 0;
    Damage damage_;
    bool frameScheduled_ = false;
    bool needsPaint_ = true;
    /// Render-blocking: the stylesheets that started to load before the document first painted and still load. While
    /// there are any (and for at most kRenderBlockMs after the commit), the document paints nothing, so that it does
    /// not show without its style.
    int blockingSheets_ = 0;
    bool firstPainted_ = false;
    double committedAt_ = 0;
    static constexpr double kRenderBlockMs = 3000;
    bool renderBlocked() const;
    bool laidOut_ = false;  ///< a layout ran since the observers last heard of one
    bool scrollEventPending_ = false;
    bool resizeEventPending_ = false;
    double lastFrame_ = 0;

    // Accessibility: the elements of the last tree by their ids (an element keeps its id: ElementRare).
    struct AccessibilityBuilder;
    friend struct AccessibilityBuilder;
    std::unordered_map<std::uint64_t, Ref<Element>> accessibilityElements_;
    std::uint64_t nextAccessibilityId_ = 1;
    Element* accessibilityElement(std::uint64_t id);

    // Input state.
    Ref<Element> focused_;
    Ref<Element> hover_;
    Ref<Element> pressed_;
    Ref<Element> capture_;  ///< the element with the pointer capture
    Ref<Element> dragOver_;  ///< the element under dragged files
    bool viewFocused_ = true;
    bool caretOn_ = true;
    std::uint64_t caretTimer_ = 0;
    bool userGesture_ = false;
    void noteGesture();
    bool userActive_ = false;    ///< there was a click or a key, here or in a frame of this page
    bool scriptSound_ = false;   ///< Web Audio plays
    double gestureTime_ = -1e9;  ///< the last click or key (monotonicMilliseconds); long ago: used
    float lastX_ = -1, lastY_ = -1;
    std::string hoverLink_;
    std::string toolTip_;
    int cursor_ = -1;
    std::string focusedValueAtFocus_;
    double rangeAtPress_ = 0;  ///< the value of the pressed range input when the press began

    // Scroll bars. They show for a moment after a scroll of their port, or always when the system says so.
    /// The thumbs of the viewport's bars, in the viewport.
    ScrollThumbs viewportThumbs();
    /// Shows the bars of a scroll container (null: of the viewport) for a moment.
    void showScrollbars(Element* owner);
    /// A press at (cx, cy) on a thumb that shows takes it: the moves after it scroll its port.
    /// The viewport or the color scheme changed: each image with a srcset or in a picture chooses its source again.
    void chooseImagesAgain();
    bool pressThumb(float cx, float cy, Element* under);
    void dragThumb(float cx, float cy);
    Ref<Element> barOwner_;      ///< the scroll container whose bars show
    bool barViewport_ = false;   ///< the viewport's bars show
    /// The room of the viewport's scroll bars that take room (the bars a page styles with ::-webkit-scrollbar on its
    /// root or its body, the bars of a system that always shows them): the vertical bar's width, the horizontal
    /// bar's height; 0: no such bar. The layout finds them (findViewportBars).
    float barWidth_ = 0, barHeight_ = 0;
    const Element* viewportBarOwner() const;  ///< the element whose ::-webkit-scrollbar styles the viewport's bars, or null
    bool findViewportBars(bool onlyAdd);      ///< after a layout; true: the room changed, lay out again
    bool scrollbarsAlways() const;            ///< the scroll bar mode of the configuration, else of the platform
    std::uint64_t barTimer_ = 0;
    bool thumbPressed_ = false;  ///< a thumb of barOwner_ (or of the viewport) follows the pointer
    bool thumbVertical_ = false;
    float thumbGrab_ = 0;        ///< from the start of the thumb to the pointer
};

}  // namespace webkit
