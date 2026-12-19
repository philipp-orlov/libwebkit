// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A browser window: the toolbar (back and forward, the address field, share, new tab), the tab bar, the favorites
// bar, and the page of the selected tab with the find bar above it and the status bar below it.

#import <QuartzCore/QuartzCore.h>

#include <memory>

#import "AddressField.h"
#import "Browser.h"
#import "TabBar.h"

using namespace webkit;

@class BrowserTab;

@interface BrowserWindowController () <NSWindowDelegate, NSToolbarDelegate, NSMenuDelegate, NSTextFieldDelegate, AddressFieldDelegate,
                                       TabBarDelegate, NSSharingServicePickerToolbarItemDelegate>
- (void)tabChanged:(BrowserTab*)tab;
- (void)tabCommitted:(BrowserTab*)tab;
- (void)tabFinished:(BrowserTab*)tab;
- (void)tab:(BrowserTab*)tab failed:(const Error&)error;
- (void)tab:(BrowserTab*)tab hovers:(NSString*)url;
- (void)pageMessage:(const ScriptMessage&)message;
- (WebView*)tab:(BrowserTab*)tab opensWithConfiguration:(const WebViewConfiguration&)configuration;
- (void)closeTab:(BrowserTab*)tab;
- (NSView*)webContentView;
@end

/// The hosts that the user allowed with http ("Continue to HTTP Site"), for this run of the application.
static NSMutableSet<NSString*>* httpHosts()
{
    static NSMutableSet<NSString*>* hosts = [NSMutableSet set];
    return hosts;
}

/// Run an alert as a sheet of the window and wait for its answer (the page's script waits for it).
static NSModalResponse runAlert(NSAlert* alert, NSWindow* window)
{
    if (!window.visible || window.attachedSheet)
        return [alert runModal];
    [alert beginSheetModalForWindow:window
                  completionHandler:^(NSModalResponse response) {
                      [NSApp stopModalWithCode:response];
                  }];
    return [NSApp runModalForWindow:alert.window];
}

// ------------------------------------------------------------------------------------------- the tab ---

namespace {

/// The C++ side of a tab: the web view and its delegates.
struct TabHost final : NavigationDelegate, UIDelegate, WebViewHost
{
    explicit TabHost(const WebViewConfiguration& configuration) : view(configuration) {}

    WebView view;
    __weak BrowserTab* tab = nil;
    bool httpsAttempt = false;  ///< the load that starts now is the https attempt for an http address: the fallback stays

    // NavigationDelegate.
    void decidePolicyForNavigationAction(WebView&, const NavigationAction& action,
                                         std::function<void(NavigationActionPolicy)> decision) override;
    void didStartProvisionalNavigation(WebView&, const Navigation&) override;
    void didCommitNavigation(WebView&, const Navigation&) override;
    void didFinishNavigation(WebView&, const Navigation&) override;
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error) override;
    void didFailNavigation(WebView&, const Navigation&, const Error& error) override;
    void didReceiveDownload(WebView&, const URLResponse& response, const std::string& body) override;

    // UIDelegate.
    WebView* createWebView(WebView&, const WebViewConfiguration& configuration, const NavigationAction&, const WindowFeatures&) override;
    void webViewDidClose(WebView&) override;
    void runJavaScriptAlertPanel(WebView&, const std::string& message, std::function<void()> completion) override;
    void runJavaScriptConfirmPanel(WebView&, const std::string& message, std::function<void(bool)> completion) override;
    void runJavaScriptTextInputPanel(WebView&, const std::string& prompt, const std::string& defaultText,
                                     std::function<void(bool, const std::string&)> completion) override;
    void runSelectMenu(WebView&, const std::vector<std::string>& options, int selected, float x, float y,
                       std::function<void(int)> completion) override;

    // WebViewHost (the native view does the drawing, the cursor and the clipboard).
    void hoverLink(WebView&, const std::string& url) override;
    void consoleMessage(WebView&, int level, const std::string& text) override
    {
        static const bool show = std::getenv("MOTOR_CONSOLE") != nullptr;
        if (show)
            NSLog(@"[console %d] %s", level, text.c_str());
    }
};

}  // namespace

@interface BrowserTab : NSObject
@property(nonatomic, weak) BrowserWindowController* controller;
@property(nonatomic, strong) NSImage* icon;
@property(nonatomic, copy) NSString* hoverURL;    ///< the link under the pointer
@property(nonatomic, copy) NSString* pendingURL;  ///< the address asked for, shown until the page commits
@property(nonatomic, copy) NSString* httpFallback;  ///< the http address to ask about when the load with https fails
@property(nonatomic, copy) NSString* httpWarningURL;    ///< the http address of the warning page of this tab
@property(nonatomic, copy) NSString* httpWarningToken;  ///< what the buttons of that warning page send
@property(nonatomic) BOOL madePage;               ///< the load in progress is a page of the browser, with its content
@property(nonatomic) BOOL errorLoading;           ///< the load in progress is the page of an error
@property(nonatomic) BOOL showsError;             ///< the page is the page of an error: it is no visit
- (instancetype)initWithConfiguration:(const WebViewConfiguration&)configuration;
- (WebView&)webView;
/// HTTPS first: load the https address for the http address of `request`, and keep the http address as the fallback.
- (void)loadHttpsFirst:(const URLRequest&)request;
- (NSView*)view;
- (NSString*)url;    ///< empty for the start page
- (NSString*)title;
@end

@implementation BrowserTab {
    std::unique_ptr<TabHost> _host;
    NSView* _view;
}

- (instancetype)initWithConfiguration:(const WebViewConfiguration&)configuration
{
    self = [super init];
    if (!self)
        return nil;
    _host = std::make_unique<TabHost>(configuration);
    _host->tab = self;
    WebView& view = _host->view;
    view.navigationDelegate = _host.get();
    view.uiDelegate = _host.get();
    view.host = _host.get();  // (before nativeView(): the native view passes on what it does not do itself)
    __weak BrowserTab* weakSelf = self;
    view.onChange = [weakSelf](WebView&) {
        BrowserTab* tab = weakSelf;
        [tab.controller tabChanged:tab];
    };
    _view = (__bridge NSView*)view.nativeView();
    return self;
}

- (void)dealloc { [_view removeFromSuperview]; }

- (WebView&)webView { return _host->view; }
- (NSView*)view { return _view; }

- (void)loadHttpsFirst:(const URLRequest&)request
{
    URLRequest secure = request;
    secure.url = httpsAddress(request.url);
    self.httpFallback = ns(request.url);
    self.pendingURL = ns(secure.url);
    _host->httpsAttempt = true;
    _host->view.load(secure);
    _host->httpsAttempt = false;
}

- (NSString*)url
{
    const std::string url = _host->view.url();
    if (url == kHttpWarningURL)
        return _httpWarningURL ?: @"";  // (the address that the page asks about)
    return url == kStartURL || url == "about:blank" ? @"" : ns(url);
}

- (NSString*)title
{
    const std::string title = _host->view.title();
    if (!title.empty())
        return ns(title);
    NSString* url = _pendingURL.length ? _pendingURL : self.url;
    if (!url.length)
        return @"Start Page";
    NSString* host = displayHost(url);
    return host.length ? host : url;
}

@end

/// Takes the item chosen in the menu of a <select>.
@interface SelectMenuTarget : NSObject
@property(nonatomic, assign) NSInteger chosen;
- (void)choose:(NSMenuItem*)item;
@end

@implementation SelectMenuTarget
- (void)choose:(NSMenuItem*)item { self.chosen = item.tag; }
@end

namespace {

/// A page that the browser makes itself. It can hold the history: a web page must not open it.
bool isBrowserPage(const std::string& url)
{
    return url == kStartURL || url == kHistoryURL || url == kHttpWarningURL || url == "about:source";
}

void TabHost::decidePolicyForNavigationAction(WebView&, const NavigationAction& action,
                                              std::function<void(NavigationActionPolicy)> decision)
{
    // The browser opens its pages with loadHTMLString, which asks for no decision. So a request for one of them comes
    // from Back or Forward, or from a web page (a link, `location`): only the first can go on.
    const std::string& url = action.request.url;
    if (isBrowserPage(url) && action.navigationType != NavigationType::BackForward) {
        decision(NavigationActionPolicy::Cancel);
        return;
    }
    BrowserTab* t = tab;
    // HTTPS first: no http request goes to a host before the load with https failed and the user said "continue".
    if (needsHttpsFirst(url) && ![httpHosts() containsObject:[NSURL URLWithString:ns(url)].host.lowercaseString]) {
        decision(NavigationActionPolicy::Cancel);
        const URLRequest request = action.request;
        dispatch_async(dispatch_get_main_queue(), ^{
            [t loadHttpsFirst:request];
            [t.controller tabChanged:t];
        });
        return;
    }
    if (!httpsAttempt)
        t.httpFallback = nil;
    decision(NavigationActionPolicy::Allow);
}

void TabHost::didStartProvisionalNavigation(WebView&, const Navigation&) { [tab.controller tabChanged:tab]; }
void TabHost::didCommitNavigation(WebView&, const Navigation&) { [tab.controller tabCommitted:tab]; }
void TabHost::didFinishNavigation(WebView&, const Navigation&) { [tab.controller tabFinished:tab]; }
void TabHost::didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error) { [tab.controller tab:tab failed:error]; }
void TabHost::didFailNavigation(WebView&, const Navigation&, const Error&) { [tab.controller tabChanged:tab]; }

void TabHost::didReceiveDownload(WebView&, const URLResponse& response, const std::string& body)
{
    NSString* name = downloadFileName(response);
    NSURL* folder = [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL* target = [folder URLByAppendingPathComponent:name];
    NSString* stem = name.stringByDeletingPathExtension;
    NSString* extension = name.pathExtension;
    for (int i = 2; [NSFileManager.defaultManager fileExistsAtPath:target.path]; ++i) {
        // (a name with no extension gets no dot: "LICENSE 2")
        NSString* next = extension.length ? [NSString stringWithFormat:@"%@ %d.%@", stem, i, extension] : [NSString stringWithFormat:@"%@ %d", stem, i];
        target = [folder URLByAppendingPathComponent:next];
    }
    NSData* data = [NSData dataWithBytes:body.data() length:body.size()];
    if ([data writeToURL:target atomically:YES])
        [(AppDelegate*)NSApp.delegate addDownload:target];
    else
        NSBeep();
}

WebView* TabHost::createWebView(WebView&, const WebViewConfiguration& configuration, const NavigationAction& action, const WindowFeatures&)
{
    if (isBrowserPage(action.request.url))
        return nullptr;
    return [tab.controller tab:tab opensWithConfiguration:configuration];
}

void TabHost::webViewDidClose(WebView&)
{
    BrowserTab* t = tab;
    dispatch_async(dispatch_get_main_queue(), ^{
        [t.controller closeTab:t];
    });
}

void TabHost::runJavaScriptAlertPanel(WebView& v, const std::string& message, std::function<void()> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = displayHost(ns(v.url()));
    alert.informativeText = ns(message);
    [alert addButtonWithTitle:@"Close"];
    runAlert(alert, tab.controller.window);
    completion();
}

void TabHost::runJavaScriptConfirmPanel(WebView& v, const std::string& message, std::function<void(bool)> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = displayHost(ns(v.url()));
    alert.informativeText = ns(message);
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    completion(runAlert(alert, tab.controller.window) == NSAlertFirstButtonReturn);
}

void TabHost::runJavaScriptTextInputPanel(WebView& v, const std::string& prompt, const std::string& defaultText,
                                          std::function<void(bool, const std::string&)> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = displayHost(ns(v.url()));
    alert.informativeText = ns(prompt);
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 230, 24)];
    field.stringValue = ns(defaultText);
    alert.accessoryView = field;
    alert.window.initialFirstResponder = field;
    const bool ok = runAlert(alert, tab.controller.window) == NSAlertFirstButtonReturn;
    completion(ok, ok ? str(field.stringValue) : std::string());
}

void TabHost::runSelectMenu(WebView& v, const std::vector<std::string>& options, int selected, float x, float y,
                            std::function<void(int)> completion)
{
    NSMenu* menu = [[NSMenu alloc] init];
    menu.autoenablesItems = NO;
    SelectMenuTarget* target = [[SelectMenuTarget alloc] init];
    target.chosen = -1;
    for (std::size_t i = 0; i < options.size(); ++i) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:ns(options[i]) action:@selector(choose:) keyEquivalent:@""];
        item.target = target;
        item.tag = NSInteger(i);
        item.state = int(i) == selected ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:item];
    }
    NSMenuItem* at = selected >= 0 && selected < int(options.size()) ? [menu itemAtIndex:selected] : nil;
    const float zoom = v.pageZoom();
    // Runs the menu until it closes.
    [menu popUpMenuPositioningItem:at atLocation:NSMakePoint(x * zoom, y * zoom) inView:[tab.controller webContentView]];
    completion(int(target.chosen));
}

void TabHost::hoverLink(WebView&, const std::string& url) { [tab.controller tab:tab hovers:ns(url)]; }

}  // namespace

// ------------------------------------------------------------------------------------- content views ---

/// A bar of the content area: the window's background and a line to the page.
@interface BarView : NSView
@property(nonatomic) BOOL lineAtTop;
@end

@implementation BarView
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirty
{
    [NSColor.windowBackgroundColor setFill];
    NSRectFill(self.bounds);
    [NSColor.separatorColor setFill];
    NSRectFillUsingOperation(NSMakeRect(0, _lineAtTop ? 0 : NSHeight(self.bounds) - 1, NSWidth(self.bounds), 1), NSCompositingOperationSourceOver);
}
@end

/// The content of the window: the find bar, the page, the status bar. It also takes the gestures of the trackpad
/// that the page does not use.
@interface ContentView : NSView
@property(nonatomic, strong) NSView* top;
@property(nonatomic, strong) NSView* page;
@property(nonatomic, strong) NSView* bottom;
@property(nonatomic, weak) BrowserWindowController* controller;
- (void)arrange;
@end

@implementation ContentView {
    CGFloat _magnification;
}

- (BOOL)isFlipped { return YES; }

- (void)arrange
{
    const NSRect b = self.bounds;
    CGFloat y = 0, h = NSHeight(b);
    if (_top && !_top.hidden) {
        _top.frame = NSMakeRect(0, 0, NSWidth(b), NSHeight(_top.frame));
        y = NSHeight(_top.frame);
    }
    if (_bottom && !_bottom.hidden) {
        h -= NSHeight(_bottom.frame);
        _bottom.frame = NSMakeRect(0, h, NSWidth(b), NSHeight(_bottom.frame));
    }
    _page.frame = NSMakeRect(0, y, NSWidth(b), std::max<CGFloat>(0, h - y));
}

- (void)resizeSubviewsWithOldSize:(NSSize)oldSize { [self arrange]; }

- (void)drawRect:(NSRect)dirty
{
    [NSColor.textBackgroundColor setFill];
    NSRectFill(dirty);
}

- (void)swipeWithEvent:(NSEvent*)event
{
    if (event.deltaX > 0)
        [NSApp sendAction:@selector(goBack:) to:_controller from:self];
    else if (event.deltaX < 0)
        [NSApp sendAction:@selector(goForward:) to:_controller from:self];
}

- (void)magnifyWithEvent:(NSEvent*)event
{
    // A pinch of about a quarter is one step of the zoom.
    _magnification = event.phase == NSEventPhaseBegan ? 0 : _magnification + event.magnification;
    if (_magnification > 0.25) {
        [NSApp sendAction:@selector(zoomIn:) to:_controller from:self];
        _magnification = 0;
    } else if (_magnification < -0.25) {
        [NSApp sendAction:@selector(zoomOut:) to:_controller from:self];
        _magnification = 0;
    }
}

@end

/// The find bar: the count of the matches, previous and next, the search field, Done.
@interface FindBar : BarView
@property(nonatomic, readonly) NSTextField* field;
@property(nonatomic, readonly) NSTextField* count;
@property(nonatomic, readonly) NSSegmentedControl* arrows;
@property(nonatomic, readonly) NSButton* done;
@end

@implementation FindBar

- (instancetype)initWithFrame:(NSRect)frame
{
    self = [super initWithFrame:frame];
    if (!self)
        return nil;
    _count = [NSTextField labelWithString:@""];
    _count.font = [NSFont systemFontOfSize:12];
    _count.textColor = NSColor.secondaryLabelColor;
    _count.alignment = NSTextAlignmentRight;
    _arrows = [NSSegmentedControl segmentedControlWithImages:@[
        [NSImage imageWithSystemSymbolName:@"chevron.left" accessibilityDescription:@"Previous"],
        [NSImage imageWithSystemSymbolName:@"chevron.right" accessibilityDescription:@"Next"]
    ]
                                                trackingMode:NSSegmentSwitchTrackingMomentary
                                                      target:nil
                                                      action:nil];
    // The bar draws the background of the field and its magnifier (see drawRect:).
    _field = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _field.bordered = NO;
    _field.drawsBackground = NO;
    _field.focusRingType = NSFocusRingTypeNone;
    _field.font = [NSFont systemFontOfSize:13];
    _field.placeholderString = @"Find on Page";
    _field.lineBreakMode = NSLineBreakByTruncatingTail;
    _field.cell.scrollable = YES;
    _field.cell.usesSingleLineMode = YES;
    _done = [NSButton buttonWithTitle:@"Done" target:nil action:nil];
    for (NSView* v in @[ _count, _arrows, _field, _done ])
        [self addSubview:v];
    return self;
}

- (void)resizeSubviewsWithOldSize:(NSSize)oldSize
{
    const CGFloat h = NSHeight(self.bounds) - 1;
    CGFloat x = NSWidth(self.bounds) - 10;
    auto place = [&](NSView* v, CGFloat width) {
        const CGFloat height = v.intrinsicContentSize.height > 0 ? v.intrinsicContentSize.height : 22;
        x -= width;
        v.frame = NSMakeRect(x, std::round((h - height) / 2), width, height);
        x -= 8;
    };
    place(_done, std::max<CGFloat>(54, _done.intrinsicContentSize.width));
    x -= 8;
    place(_field, std::min<CGFloat>(230, std::max<CGFloat>(100, NSWidth(self.bounds) - 330)));
    x -= 28;
    place(_arrows, _arrows.intrinsicContentSize.width);
    place(_count, 120);
}

- (void)drawRect:(NSRect)dirty
{
    [super drawRect:dirty];
    const NSRect r = NSMakeRect(NSMinX(_field.frame) - 28, std::round((NSHeight(self.bounds) - 1 - 28) / 2), NSWidth(_field.frame) + 36, 28);
    NSBezierPath* capsule = [NSBezierPath bezierPathWithRoundedRect:r xRadius:14 yRadius:14];
    const BOOL editing = _field.currentEditor != nil;
    if (editing)
        [NSColor.textBackgroundColor setFill];
    else
        [[NSColor colorWithWhite:isDark(self.effectiveAppearance) ? 1 : 0 alpha:isDark(self.effectiveAppearance) ? 0.10 : 0.06] setFill];
    [capsule fill];
    if (editing) {
        NSBezierPath* ring = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(r, 1.25, 1.25) xRadius:12.75 yRadius:12.75];
        ring.lineWidth = 2.5;
        [[NSColor.controlAccentColor colorWithAlphaComponent:0.7] setStroke];
        [ring stroke];
    }
    NSImage* glass = [NSImage imageWithSystemSymbolName:@"magnifyingglass" accessibilityDescription:nil];
    glass = [glass imageWithSymbolConfiguration:[[NSImageSymbolConfiguration configurationWithPointSize:12 weight:NSFontWeightMedium]
                                                    configurationByApplyingConfiguration:[NSImageSymbolConfiguration
                                                                                             configurationWithHierarchicalColor:NSColor.secondaryLabelColor]]];
    const NSSize s = glass.size;
    [glass drawInRect:NSMakeRect(NSMinX(r) + 9, NSMidY(r) - s.height / 2, s.width, s.height)
             fromRect:NSZeroRect
            operation:NSCompositingOperationSourceOver
             fraction:1
       respectFlipped:YES
                hints:nil];
}

@end

/// A button of the favorites bar.
@interface FavoriteButton : NSButton
@property(nonatomic, copy) NSString* url;
@end

@implementation FavoriteButton
- (BOOL)mouseDownCanMoveWindow { return NO; }
@end

// ------------------------------------------------------------------------------------------- window ---

static NSToolbarItemIdentifier const kNavigation = @"navigation";
static NSToolbarItemIdentifier const kAddress = @"address";
static NSToolbarItemIdentifier const kDownloads = @"downloads";
static NSToolbarItemIdentifier const kShare = @"share";
static NSToolbarItemIdentifier const kNewTab = @"newTab";

static NSString* const kShowStatusBar = @"ShowStatusBar";
static NSString* const kShowFavoritesBar = @"ShowFavoritesBar";
static NSString* const kAlwaysShowTabBar = @"AlwaysShowTabBar";

@implementation BrowserWindowController {
    WebViewConfiguration _configuration;
    BOOL _private;
    NSMutableArray<BrowserTab*>* _tabs;
    NSInteger _selected;
    NSUInteger _openedBehind;  // the tabs opened behind the selected one since it was selected

    NSSegmentedControl* _navigation;
    AddressField* _address;
    NSLayoutConstraint* _addressWidth;
    TabBarView* _tabBar;
    NSTitlebarAccessoryViewController* _tabAccessory;
    NSView* _favorites;
    NSTitlebarAccessoryViewController* _favoritesAccessory;
    ContentView* _content;
    FindBar* _findBar;
    BarView* _statusBar;
    NSTextField* _status;
    NSPopover* _downloadsPopover;
    NSMenu* _pageMenu;
    std::unique_ptr<ScriptMessageHandler> _messages;  // the handler "motor" of the pages that the browser makes
}

- (instancetype)initPrivate:(BOOL)privateBrowsing
{
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1180, 800)
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                             NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    self = [super initWithWindow:window];
    if (!self)
        return nil;
    _private = privateBrowsing;
    if (_private)
        _configuration.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
    struct Messages final : ScriptMessageHandler
    {
        __weak BrowserWindowController* controller = nil;
        void didReceiveScriptMessage(UserContentController&, const ScriptMessage& message) override { [controller pageMessage:message]; }
    };
    auto messages = std::make_unique<Messages>();
    messages->controller = self;
    _messages = std::move(messages);
    _configuration.userContentController->addScriptMessageHandler(_messages.get(), "motor");
    _tabs = [NSMutableArray array];
    _selected = -1;

    window.delegate = self;
    window.releasedWhenClosed = NO;
    window.tabbingMode = NSWindowTabbingModeDisallowed;  // (the window has its own tab bar)
    window.minSize = NSMakeSize(520, 320);
    window.titleVisibility = NSWindowTitleHidden;
    window.title = @"Start Page";

    _content = [[ContentView alloc] initWithFrame:window.contentView.bounds];
    _content.controller = self;
    _content.wantsLayer = YES;
    window.contentView = _content;

    _findBar = [[FindBar alloc] initWithFrame:NSMakeRect(0, 0, 100, 44)];
    _findBar.hidden = YES;
    _findBar.field.delegate = self;
    _findBar.arrows.target = self;
    _findBar.arrows.action = @selector(findArrow:);
    _findBar.done.target = self;
    _findBar.done.action = @selector(hideFindBar:);
    _content.top = _findBar;
    [_content addSubview:_findBar];

    _statusBar = [[BarView alloc] initWithFrame:NSMakeRect(0, 0, 100, 22)];
    _statusBar.lineAtTop = YES;
    _statusBar.hidden = ![NSUserDefaults.standardUserDefaults boolForKey:kShowStatusBar];
    _status = [NSTextField labelWithString:@""];
    _status.font = [NSFont systemFontOfSize:11];
    _status.textColor = NSColor.secondaryLabelColor;
    _status.lineBreakMode = NSLineBreakByTruncatingMiddle;
    _status.frame = NSMakeRect(14, 4, 72, 14);
    _status.autoresizingMask = NSViewWidthSizable;
    [_statusBar addSubview:_status];
    _content.bottom = _statusBar;
    [_content addSubview:_statusBar];

    _tabBar = [[TabBarView alloc] initWithFrame:NSMakeRect(0, 0, 400, 34)];
    _tabBar.delegate = self;
    _tabAccessory = [[NSTitlebarAccessoryViewController alloc] init];
    _tabAccessory.view = _tabBar;
    _tabAccessory.layoutAttribute = NSLayoutAttributeBottom;
    _tabAccessory.hidden = YES;

    _favorites = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 26)];
    _favoritesAccessory = [[NSTitlebarAccessoryViewController alloc] init];
    _favoritesAccessory.view = _favorites;
    _favoritesAccessory.layoutAttribute = NSLayoutAttributeBottom;
    _favoritesAccessory.hidden = ![NSUserDefaults.standardUserDefaults boolForKey:kShowFavoritesBar];
    [window addTitlebarAccessoryViewController:_favoritesAccessory];
    [window addTitlebarAccessoryViewController:_tabAccessory];
    [self rebuildFavorites];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(rebuildFavorites) name:BrowserBookmarksChanged object:nil];

    _pageMenu = [[NSMenu alloc] init];
    _pageMenu.identifier = @"page";
    _pageMenu.delegate = self;

    NSToolbar* toolbar = [[NSToolbar alloc] initWithIdentifier:@"Browser"];
    toolbar.delegate = self;
    toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    toolbar.allowsUserCustomization = NO;
    toolbar.centeredItemIdentifiers = [NSSet setWithObject:kAddress];
    window.toolbar = toolbar;
    window.toolbarStyle = NSWindowToolbarStyleUnified;

    [self addTab:_configuration select:YES];
    return self;
}

- (void)dealloc
{
    [NSNotificationCenter.defaultCenter removeObserver:self];
    _configuration.userContentController->removeScriptMessageHandler("motor");
}

- (BrowserTab*)tab { return _selected >= 0 && _selected < NSInteger(_tabs.count) ? _tabs[NSUInteger(_selected)] : nil; }
- (NSView*)webContentView { return self.tab.view; }

// --------------------------------------------------------------------------------------------- tabs ---

- (BrowserTab*)addTab:(const WebViewConfiguration&)configuration select:(BOOL)select
{
    BrowserTab* tab = [[BrowserTab alloc] initWithConfiguration:configuration];
    tab.controller = self;
    tab.view.menu = _pageMenu;
    // A new tab opens to the right of the selected one, after the tabs that it opened behind it.
    const NSUInteger at = _selected >= 0 ? std::min<NSUInteger>(NSUInteger(_selected) + 1 + _openedBehind, _tabs.count) : _tabs.count;
    if (!select)
        ++_openedBehind;
    [_tabs insertObject:tab atIndex:at];
    tab.view.frame = _content.page ? _content.page.frame : _content.bounds;
    if (select)
        [self selectTab:NSInteger(at)];
    else
        [self updateTabBar];
    return tab;
}

- (void)selectTab:(NSInteger)index
{
    if (index < 0 || index >= NSInteger(_tabs.count))
        return;
    BrowserTab* tab = _tabs[NSUInteger(index)];
    _selected = index;
    _openedBehind = 0;
    if (_content.page != tab.view) {
        [_content.page removeFromSuperview];
        _content.page = tab.view;
        [_content addSubview:tab.view positioned:NSWindowBelow relativeTo:nil];
        [_content arrange];
    }
    if (!_findBar.hidden)
        [self hideFindBar:nil];
    [self updateTabBar];
    [self updateState];
    // The start page takes text for the address field; any other page takes the keys itself.
    if (tab.webView.url() == kStartURL && !tab.webView.isLoading())
        [_address beginEditing];
    else
        [self.window makeFirstResponder:tab.view];
}

- (void)closeTab:(BrowserTab*)tab
{
    const NSUInteger index = [_tabs indexOfObjectIdenticalTo:tab];
    if (index == NSNotFound)
        return;
    if (_tabs.count == 1) {
        [self.window performClose:nil];
        return;
    }
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    if (!_private && tab.url.length)
        [app.closedTabs addObject:tab.url];
    tab.webView.stopLoading();
    [_tabs removeObjectAtIndex:index];
    if (NSInteger(index) < _selected)
        --_selected;
    if (_content.page == tab.view) {
        [tab.view removeFromSuperview];
        _content.page = nil;
        [self selectTab:std::min<NSInteger>(NSInteger(index), NSInteger(_tabs.count) - 1)];
    } else {
        [self updateTabBar];
    }
    // The tab goes on the next turn: this call can come from its own page.
    dispatch_async(dispatch_get_main_queue(), ^{
        (void)tab;
    });
}

- (void)updateTabBar
{
    NSMutableArray<NSString*>* titles = [NSMutableArray array];
    NSMutableArray* icons = [NSMutableArray array];
    for (BrowserTab* tab in _tabs) {
        [titles addObject:tab.title];
        [icons addObject:tab.icon ?: (id)NSNull.null];
    }
    [_tabBar setTitles:titles icons:icons selected:_selected];
    const BOOL hidden = _tabs.count < 2 && ![NSUserDefaults.standardUserDefaults boolForKey:kAlwaysShowTabBar];
    if (_tabAccessory.hidden != hidden)
        _tabAccessory.hidden = hidden;
}

- (void)tabBarSelect:(NSInteger)index { [self selectTab:index]; }

- (void)tabBarClose:(NSInteger)index
{
    if (index >= 0 && index < NSInteger(_tabs.count))
        [self closeTab:_tabs[NSUInteger(index)]];
}

- (void)tabBarCloseOthers:(NSInteger)index
{
    if (index < 0 || index >= NSInteger(_tabs.count))
        return;
    BrowserTab* keep = _tabs[NSUInteger(index)];
    for (BrowserTab* tab in [_tabs copy])
        if (tab != keep)
            [self closeTab:tab];
}

- (void)tabBarMove:(NSInteger)from to:(NSInteger)to
{
    if (from < 0 || to < 0 || from >= NSInteger(_tabs.count) || to >= NSInteger(_tabs.count) || from == to)
        return;
    BrowserTab* selected = self.tab;
    BrowserTab* tab = _tabs[NSUInteger(from)];
    [_tabs removeObjectAtIndex:NSUInteger(from)];
    [_tabs insertObject:tab atIndex:NSUInteger(to)];
    _selected = NSInteger([_tabs indexOfObjectIdenticalTo:selected]);
    [self updateTabBar];
}

- (void)openURL:(const std::string&)url inTab:(BrowserTab*)tab
{
    if (url.empty() || !tab)
        return;
    const bool dark = isDark(self.window.effectiveAppearance);
    tab.pendingURL = nil;
    tab.httpFallback = nil;
    if (url == kStartURL || url == kHistoryURL) {
        tab.madePage = YES;
        tab.webView.loadHTMLString(url == kStartURL ? startPageHtml(dark, _private) : historyPageHtml(dark), url);
    } else {
        tab.pendingURL = ns(url);
        tab.webView.load(URLRequest(url));
    }
    if (tab == self.tab) {
        [self updateState];
        if (url == kStartURL)
            [_address beginEditing];
        else
            [self.window makeFirstResponder:tab.view];
    }
}

- (void)openURL:(const std::string&)url { [self openURL:url inTab:self.tab]; }

- (void)openInNewTab:(const std::string&)url select:(BOOL)select
{
    [self openURL:url inTab:[self addTab:_configuration select:select]];
}

// ------------------------------------------------------------------------------ what the tabs report ---

- (void)tabChanged:(BrowserTab*)tab
{
    if (!tab)
        return;
    if (!_private && tab.url.length && !tab.showsError)
        [BrowserData.shared setTitle:ns(tab.webView.title()) forURL:tab.url];
    if (tab == self.tab)
        [self updateState];
    [self updateTabBar];
}

- (void)loadIconOf:(BrowserTab*)tab candidates:(NSArray<NSString*>*)candidates
{
    NSString* url = tab.url;
    __weak BrowserTab* weakTab = tab;
    __weak BrowserWindowController* weakSelf = self;
    [Favicons iconForPage:url
               candidates:candidates
                    store:!_private
                     view:^WebView* {
                         BrowserTab* t = weakTab;
                         return t ? &t.webView : nullptr;
                     }
               completion:^(NSImage* icon) {
                   BrowserTab* t = weakTab;
                   // (the tab can be on another site by now)
                   if (!t || ![displayHost(t.url) isEqualToString:displayHost(url)] || (!icon && candidates.count == 0))
                       return;
                   t.icon = icon;
                   [weakSelf updateTabBar];
                   if (t == weakSelf.tab)
                       [weakSelf updateState];
               }];
}

- (void)tabCommitted:(BrowserTab*)tab
{
    tab.pendingURL = nil;
    tab.hoverURL = nil;
    // Back or Forward to a page of the browser gives its address without its content: write the content.
    const std::string address = tab.webView.url();
    if ((address == kStartURL || address == kHistoryURL || (address == kHttpWarningURL && tab.httpWarningURL)) && !tab.madePage) {
        const bool dark = isDark(self.window.effectiveAppearance);
        NSString* html = ns(address == kStartURL     ? startPageHtml(dark, _private)
                            : address == kHistoryURL ? historyPageHtml(dark)
                                                     : httpWarningHtml(str(tab.httpWarningURL), str(tab.httpWarningToken), dark));
        NSData* json = [NSJSONSerialization dataWithJSONObject:html options:NSJSONWritingFragmentsAllowed error:nil];
        tab.webView.evaluateJavaScript("(function (html) { var d = document; if (!d.documentElement) d.appendChild(d.createElement('html'));"
                                       " d.documentElement.innerHTML = html; })(" +
                                       str([[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding]) + ")");
    }
    tab.madePage = NO;
    tab.showsError = tab.errorLoading || address == kHttpWarningURL;
    tab.errorLoading = NO;
    NSString* url = tab.url;
    NSString* scheme = [NSURL URLWithString:url].scheme;
    if (!_private && !tab.showsError && ([scheme hasPrefix:@"http"] || [scheme isEqualToString:@"file"]))
        [BrowserData.shared addVisit:url title:ns(tab.webView.title())];
    tab.icon = [Favicons cachedIconForHost:[NSURL URLWithString:url].host];
    if (!tab.icon && !tab.showsError)  // (no request to a site whose page did not load)
        [self loadIconOf:tab candidates:@[]];
    [self tabChanged:tab];
}

- (void)tabFinished:(BrowserTab*)tab
{
    [self tabChanged:tab];
    if (tab.icon || !tab.url.length)
        return;
    __weak BrowserTab* weakTab = tab;
    __weak BrowserWindowController* weakSelf = self;
    tab.webView.evaluateJavaScript(
        "Array.from(document.querySelectorAll('link[rel~=\"icon\"], link[rel=\"apple-touch-icon\"]')).map(function (l) { return l.href; })",
        [weakTab, weakSelf](const std::string& json, const Error* error) {
            BrowserTab* t = weakTab;
            if (error || !t)
                return;
            NSArray* list = [NSJSONSerialization JSONObjectWithData:[ns(json) dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
            NSMutableArray<NSString*>* candidates = [NSMutableArray array];
            if ([list isKindOfClass:NSArray.class])
                for (id item in list)
                    if ([item isKindOfClass:NSString.class] && [item length])
                        [candidates addObject:item];
            if (candidates.count)
                [weakSelf loadIconOf:t candidates:candidates];
        });
}

- (void)tab:(BrowserTab*)tab failed:(const Error&)error
{
    tab.pendingURL = nil;
    // HTTPS first: the load with https failed, and the host has a name that resolves. Ask before http (decision D3).
    if (NSString* fallback = tab.httpFallback; fallback && error.code != ErrorCanceled && error.code != ErrorFrameLoadInterrupted &&
                                               error.code != ErrorCannotFindHost) {
        tab.httpFallback = nil;
        tab.httpWarningURL = fallback;
        tab.httpWarningToken = NSUUID.UUID.UUIDString;
        tab.errorLoading = YES;
        tab.madePage = YES;
        tab.webView.loadHTMLString(httpWarningHtml(str(fallback), str(tab.httpWarningToken), isDark(self.window.effectiveAppearance)), kHttpWarningURL);
        [self tabChanged:tab];
        return;
    }
    if (error.code != ErrorCanceled && error.code != ErrorFrameLoadInterrupted) {
        // The page's URL is the one that failed: Reload tries it again.
        tab.errorLoading = YES;
        tab.webView.loadHTMLString(errorPageHtml(error, isDark(self.window.effectiveAppearance)),
                                   error.failingUrl.empty() ? std::string("about:blank") : error.failingUrl);
    }
    [self tabChanged:tab];
}

/// A message of a page to the handler "motor". Only the warning page of the browser can ask for something: the message
/// must come from its address and carry the token that the browser gave to the warning page of one of the tabs.
- (void)pageMessage:(const ScriptMessage&)message
{
    if (message.frameUrl != kHttpWarningURL)
        return;
    NSDictionary* body = [NSJSONSerialization JSONObjectWithData:[ns(message.body) dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if (![body isKindOfClass:NSDictionary.class])
        return;
    NSString* token = body[@"token"];
    NSString* action = body[@"action"];
    if (![token isKindOfClass:NSString.class] || ![action isKindOfClass:NSString.class])
        return;
    for (BrowserTab* tab in _tabs) {
        if (![tab.httpWarningToken isEqualToString:token] || tab.webView.url() != kHttpWarningURL)
            continue;
        // (after the script of the page that posted the message)
        __weak BrowserWindowController* weakSelf = self;
        if ([action isEqualToString:@"continue"]) {
            NSString* url = tab.httpWarningURL;
            [httpHosts() addObject:[NSURL URLWithString:url].host.lowercaseString];
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf openURL:str(url) inTab:tab];
            });
        } else if ([action isEqualToString:@"back"]) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (tab.webView.canGoBack())
                    tab.webView.goBack();
                else
                    [weakSelf openURL:kStartURL inTab:tab];
            });
        }
        return;
    }
}

- (void)tab:(BrowserTab*)tab hovers:(NSString*)url
{
    tab.hoverURL = url;
    if (tab == self.tab)
        _status.stringValue = url.length ? [NSString stringWithFormat:@"Go to “%@”", url] : @"";
}

- (WebView*)tab:(BrowserTab*)tab opensWithConfiguration:(const WebViewConfiguration&)configuration
{
    // A click with Command opens the tab behind the others; with Shift too, in front.
    const NSEventModifierFlags flags = NSEvent.modifierFlags;
    const BOOL behind = (flags & NSEventModifierFlagCommand) && !(flags & NSEventModifierFlagShift);
    return &[[self addTab:configuration select:!behind] webView];
}

// ------------------------------------------------------------------------------------------- toolbar ---

- (NSArray<NSToolbarItemIdentifier>*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar
{
    NSMutableArray<NSToolbarItemIdentifier>* items =
        [@[ kNavigation, NSToolbarFlexibleSpaceItemIdentifier, kAddress, NSToolbarFlexibleSpaceItemIdentifier ] mutableCopy];
    if (((AppDelegate*)NSApp.delegate).downloads.count)
        [items addObject:kDownloads];
    [items addObjectsFromArray:@[ kShare, kNewTab ]];
    return items;
}

- (NSArray<NSToolbarItemIdentifier>*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar
{
    return @[ kNavigation, NSToolbarFlexibleSpaceItemIdentifier, kAddress, kDownloads, kShare, kNewTab ];
}

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier willBeInsertedIntoToolbar:(BOOL)flag
{
    if ([identifier isEqualToString:kShare]) {
        NSSharingServicePickerToolbarItem* share = [[NSSharingServicePickerToolbarItem alloc] initWithItemIdentifier:identifier];
        share.delegate = self;
        share.label = @"Share";
        share.toolTip = @"Share this page";
        return share;
    }
    NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:identifier];
    if ([identifier isEqualToString:kNavigation]) {
        _navigation = [NSSegmentedControl segmentedControlWithImages:@[
            [NSImage imageWithSystemSymbolName:@"chevron.backward" accessibilityDescription:@"Back"],
            [NSImage imageWithSystemSymbolName:@"chevron.forward" accessibilityDescription:@"Forward"]
        ]
                                                        trackingMode:NSSegmentSwitchTrackingMomentary
                                                              target:self
                                                              action:@selector(navigate:)];
        // A long press shows the pages to go to.
        for (NSInteger i = 0; i < 2; ++i) {
            NSMenu* menu = [[NSMenu alloc] init];
            menu.identifier = i == 0 ? @"back" : @"forward";
            menu.delegate = self;
            [_navigation setMenu:menu forSegment:i];
            [_navigation setToolTip:i == 0 ? @"Show the previous page" : @"Show the next page" forSegment:i];
        }
        item.view = _navigation;
        item.label = @"Back/Forward";
        item.navigational = YES;
    } else if ([identifier isEqualToString:kAddress]) {
        _address = [[AddressField alloc] initWithFrame:NSMakeRect(0, 0, 600, 34)];
        _address.delegate = self;
        _address.privateBrowsing = _private;
        _address.translatesAutoresizingMaskIntoConstraints = NO;
        [_address.widthAnchor constraintGreaterThanOrEqualToConstant:220].active = YES;
        [_address.heightAnchor constraintEqualToConstant:34].active = YES;
        _addressWidth = [_address.widthAnchor constraintEqualToConstant:600];
        _addressWidth.priority = NSLayoutPriorityDefaultHigh;
        _addressWidth.active = YES;
        item.view = _address;
        item.label = @"Address and Search";
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        [self sizeAddress];
    } else if ([identifier isEqualToString:kDownloads]) {
        item.image = [NSImage imageWithSystemSymbolName:@"arrow.down.circle" accessibilityDescription:@"Downloads"];
        item.label = @"Downloads";
        item.toolTip = @"Show downloads";
        item.bordered = YES;
        item.target = self;
        item.action = @selector(showDownloads:);
    } else if ([identifier isEqualToString:kNewTab]) {
        item.image = [NSImage imageWithSystemSymbolName:@"plus" accessibilityDescription:@"New Tab"];
        item.label = @"New Tab";
        item.toolTip = @"Open a new tab";
        item.bordered = YES;
        item.target = self;
        item.action = @selector(newTab:);
    }
    return item;
}

/// The address field takes about half of the window, as far as the other items leave room.
- (void)sizeAddress { _addressWidth.constant = std::max<CGFloat>(260, std::min<CGFloat>(NSWidth(self.window.frame) * 0.5, 900)); }

- (void)windowDidResize:(NSNotification*)notification { [self sizeAddress]; }

- (NSArray*)itemsForSharingServicePickerToolbarItem:(NSSharingServicePickerToolbarItem*)item
{
    NSURL* url = [NSURL URLWithString:self.tab.url];
    return url ? @[ url ] : @[];
}

- (void)navigate:(NSSegmentedControl*)sender
{
    if (sender.selectedSegment == 0)
        [self goBack:sender];
    else
        [self goForward:sender];
}

- (void)addressField:(AddressField*)field didEnter:(NSString*)text
{
    const std::string url = urlForInput(str(text));
    BrowserTab* tab = self.tab;
    [self openURL:url];
    // An address typed without a scheme gets https. When that load fails, the browser asks before it uses http.
    NSString* typed = [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (url == "https://" + str(typed))
        tab.httpFallback = ns("http://" + str(typed));
}

- (void)addressFieldDidCancel:(AddressField*)field
{
    if (self.tab)
        [self.window makeFirstResponder:self.tab.view];
}

- (void)addressFieldReloadOrStop:(AddressField*)field
{
    if (self.tab.webView.isLoading())
        [self stopLoading:field];
    else
        [self reload:field];
}

// --------------------------------------------------------------------------------------------- menus ---

- (void)menuNeedsUpdate:(NSMenu*)menu
{
    BrowserTab* tab = self.tab;
    if (!tab)
        return;
    [menu removeAllItems];
    auto add = [&](NSString* title, SEL action, id object = nil) {
        NSMenuItem* item = [menu addItemWithTitle:title action:action keyEquivalent:@""];
        item.target = self;
        item.representedObject = object;
        return item;
    };
    if ([menu.identifier isEqualToString:@"back"] || [menu.identifier isEqualToString:@"forward"]) {
        const bool back = [menu.identifier isEqualToString:@"back"];
        const std::vector<BackForwardListItem> list = back ? tab.webView.backForwardList().backList() : tab.webView.backForwardList().forwardList();
        // The nearest page first: the back list ends with it, the forward list starts with it.
        for (std::size_t i = 0; i < list.size() && i < 20; ++i) {
            const BackForwardListItem& entry = back ? list[list.size() - 1 - i] : list[i];
            NSString* title = entry.title.empty() ? (entry.url == kStartURL ? @"Start Page" : ns(entry.url)) : ns(entry.title);
            add(title, @selector(goToListItem:)).tag = back ? -NSInteger(i) - 1 : NSInteger(i) + 1;
        }
        return;
    }
    // The menu of the page.
    NSString* link = tab.hoverURL;
    NSString* selection = ns(tab.webView.selectedText());
    if (link.length) {
        add(@"Open Link in New Tab", @selector(openLinkInNewTab:), link);
        add(@"Open Link in New Window", @selector(openLinkInNewWindow:), link);
        [menu addItem:NSMenuItem.separatorItem];
        add(@"Copy Link", @selector(copyText:), ns(removeTrackingParameters(str(link))));
    }
    if (selection.length) {
        if (menu.numberOfItems)
            [menu addItem:NSMenuItem.separatorItem];
        NSString* shown = selection.length > 30 ? [[selection substringToIndex:30] stringByAppendingString:@"…"] : selection;
        add([NSString stringWithFormat:@"Search with %@ for “%@”", searchEngineName(), shown], @selector(searchFor:), selection);
        [menu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@""];
    }
    if (!menu.numberOfItems) {
        add(@"Back", @selector(goBack:));
        add(@"Forward", @selector(goForward:));
        add(@"Reload Page", @selector(reload:));
        [menu addItem:NSMenuItem.separatorItem];
        add(@"Show Page Source", @selector(showSource:));
    }
}

- (void)goToListItem:(NSMenuItem*)item { self.tab.webView.goToBackForwardListItem(int(item.tag)); }
- (void)openLinkInNewTab:(NSMenuItem*)item { [self openInNewTab:str(item.representedObject) select:NO]; }

- (void)openLinkInNewWindow:(NSMenuItem*)item
{
    [[(AppDelegate*)NSApp.delegate newWindowPrivate:_private] openURL:str(item.representedObject)];
}

- (void)copyText:(NSMenuItem*)item
{
    [NSPasteboard.generalPasteboard clearContents];
    [NSPasteboard.generalPasteboard setString:item.representedObject forType:NSPasteboardTypeString];
}

- (void)searchFor:(NSMenuItem*)item
{
    [self openInNewTab:urlForInput("? " + str(item.representedObject)) select:YES];
}

/// A page of the History or Bookmarks menu, or of the favorites bar (with Command: in a new tab).
- (void)openMenuURL:(id)sender
{
    NSString* url = [sender isKindOfClass:FavoriteButton.class] ? [(FavoriteButton*)sender url] : [sender representedObject];
    if (NSEvent.modifierFlags & NSEventModifierFlagCommand)
        [self openInNewTab:str(url) select:NO];
    else
        [self openURL:str(url)];
}

- (BOOL)validateMenuItem:(NSMenuItem*)item
{
    BrowserTab* tab = self.tab;
    const SEL action = item.action;
    if (action == @selector(goBack:))
        return tab.webView.canGoBack();
    if (action == @selector(goForward:))
        return tab.webView.canGoForward();
    if (action == @selector(stopLoading:))
        return tab.webView.isLoading();
    if (action == @selector(selectNextTab:) || action == @selector(selectPreviousTab:))
        return _tabs.count > 1;
    if (action == @selector(selectTabByNumber:))
        return item.tag <= NSInteger(_tabs.count) || item.tag == 9;
    if (action == @selector(reopenClosedTab:))
        return ((AppDelegate*)NSApp.delegate).closedTabs.count > 0;
    if (action == @selector(findNext:) || action == @selector(findPrevious:))
        return _findBar.field.stringValue.length > 0;
    if (action == @selector(toggleStatusBar:))
        item.title = _statusBar.hidden ? @"Show Status Bar" : @"Hide Status Bar";
    if (action == @selector(toggleFavoritesBar:))
        item.title = _favoritesAccessory.hidden ? @"Show Favorites Bar" : @"Hide Favorites Bar";
    if (action == @selector(toggleTabBar:)) {
        item.state = [NSUserDefaults.standardUserDefaults boolForKey:kAlwaysShowTabBar] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    if (action == @selector(toggleBookmark:)) {
        item.title = [BrowserData.shared hasBookmark:tab.url] ? @"Remove Bookmark" : @"Add Bookmark…";
        return tab.url.length > 0;
    }
    if (action == @selector(showSource:) || action == @selector(savePageAs:))
        return tab.url.length > 0;
    return YES;
}

// ------------------------------------------------------------------------------------------- state ---

- (void)updateState
{
    BrowserTab* tab = self.tab;
    if (!tab)
        return;
    WebView& view = tab.webView;
    self.window.title = _private ? [tab.title stringByAppendingString:@" — Private"] : tab.title;
    _address.url = view.isLoading() && tab.pendingURL.length ? tab.pendingURL : tab.url;
    _address.siteIcon = tab.icon;
    _address.loading = view.isLoading();
    _address.progress = view.estimatedProgress();
    [_navigation setEnabled:view.canGoBack() forSegment:0];
    [_navigation setEnabled:view.canGoForward() forSegment:1];
    if (!tab.hoverURL.length)
        _status.stringValue = @"";
}

- (void)rebuildFavorites
{
    for (NSView* v in [_favorites.subviews copy])
        [v removeFromSuperview];
    NSStackView* stack = [[NSStackView alloc] init];
    stack.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    stack.spacing = 4;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    for (NSDictionary* bookmark in BrowserData.shared.bookmarks) {
        FavoriteButton* button = [FavoriteButton buttonWithTitle:bookmark[@"title"] target:self action:@selector(openMenuURL:)];
        button.url = bookmark[@"url"];
        button.bordered = NO;
        button.font = [NSFont systemFontOfSize:12];
        button.contentTintColor = NSColor.secondaryLabelColor;
        button.toolTip = bookmark[@"url"];
        NSMenu* menu = [[NSMenu alloc] init];
        NSMenuItem* remove = [menu addItemWithTitle:@"Delete" action:@selector(removeFavorite:) keyEquivalent:@""];
        remove.target = self;
        remove.representedObject = bookmark[@"url"];
        button.menu = menu;
        [button.widthAnchor constraintEqualToConstant:button.intrinsicContentSize.width + 14].active = YES;
        [stack addArrangedSubview:button];
        [stack setVisibilityPriority:NSStackViewVisibilityPriorityDetachOnlyIfNecessary forView:button];
    }
    [_favorites addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.centerXAnchor constraintEqualToAnchor:_favorites.centerXAnchor],
        [stack.centerYAnchor constraintEqualToAnchor:_favorites.centerYAnchor constant:-2],
        [stack.widthAnchor constraintLessThanOrEqualToAnchor:_favorites.widthAnchor constant:-16]
    ]];
}

- (void)removeFavorite:(NSMenuItem*)item { [BrowserData.shared removeBookmark:item.representedObject]; }

// -------------------------------------------------------------------------------------- menu actions ---

- (void)goBack:(id)sender { self.tab.webView.goBack(); }
- (void)goForward:(id)sender { self.tab.webView.goForward(); }
- (void)stopLoading:(id)sender { self.tab.webView.stopLoading(); }

- (void)reload:(id)sender
{
    BrowserTab* tab = self.tab;
    const std::string url = tab.webView.url();
    if (url == kStartURL || url == kHistoryURL)
        [self openURL:url];  // (a page of the browser: make it again)
    else if (url == kHttpWarningURL)
        [self openURL:str(tab.httpWarningURL)];  // (try the address again, with https first)
    else
        tab.webView.reload();
}

- (void)goHome:(id)sender
{
    NSString* home = [NSUserDefaults.standardUserDefaults stringForKey:@"HomePage"];
    [self openURL:home.length ? urlForInput(str(home)) : std::string(kStartURL)];
}

- (void)showHistory:(id)sender
{
    if (self.tab.url.length)
        [self openInNewTab:kHistoryURL select:YES];
    else
        [self openURL:kHistoryURL];
}

- (void)newTab:(id)sender { [self openInNewTab:kStartURL select:YES]; }
- (void)closeCurrentTab:(id)sender { [self closeTab:self.tab]; }

- (void)reopenClosedTab:(id)sender
{
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    if (!app.closedTabs.count)
        return;
    NSString* url = app.closedTabs.lastObject;
    [app.closedTabs removeLastObject];
    [self openInNewTab:str(url) select:YES];
}

- (void)selectNextTab:(id)sender { [self selectTab:(_selected + 1) % NSInteger(_tabs.count)]; }
- (void)selectPreviousTab:(id)sender { [self selectTab:(_selected + NSInteger(_tabs.count) - 1) % NSInteger(_tabs.count)]; }

/// Command-1 to Command-8 select a tab by its place; Command-9 selects the last tab.
- (void)selectTabByNumber:(NSMenuItem*)sender
{
    [self selectTab:sender.tag == 9 ? NSInteger(_tabs.count) - 1 : sender.tag - 1];
}

- (void)openLocation:(id)sender { [_address beginEditing]; }

- (void)openFile:(id)sender
{
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
                      if (response == NSModalResponseOK && panel.URL)
                          [self openURL:str(panel.URL.absoluteString)];
                  }];
}

- (void)pageSource:(void (^)(NSString* source))completion
{
    self.tab.webView.evaluateJavaScript("document.documentElement.outerHTML", [completion](const std::string& json, const Error* error) {
        if (error)
            return;
        NSString* source = [NSJSONSerialization JSONObjectWithData:[ns(json) dataUsingEncoding:NSUTF8StringEncoding]
                                                           options:NSJSONReadingFragmentsAllowed
                                                             error:nil];
        if ([source isKindOfClass:NSString.class])
            completion(source);
    });
}

- (void)savePageAs:(id)sender
{
    NSSavePanel* panel = [NSSavePanel savePanel];
    NSString* name = self.tab.title;
    panel.nameFieldStringValue = [[name stringByReplacingOccurrencesOfString:@"/" withString:@"-"] stringByAppendingPathExtension:@"html"];
    [panel beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
                      if (response != NSModalResponseOK || !panel.URL)
                          return;
                      NSURL* target = panel.URL;
                      [self pageSource:^(NSString* source) {
                          [[@"<!DOCTYPE html>\n" stringByAppendingString:source] writeToURL:target
                                                                                 atomically:YES
                                                                                   encoding:NSUTF8StringEncoding
                                                                                      error:nil];
                      }];
                  }];
}

- (void)showSource:(id)sender
{
    const std::string url = self.tab.webView.url();
    __weak BrowserWindowController* weakSelf = self;
    [self pageSource:^(NSString* source) {
        BrowserWindowController* me = weakSelf;
        BrowserTab* tab = [me addTab:me->_configuration select:YES];
        tab.webView.loadHTMLString(sourcePageHtml(url, str(source)), "about:source");
    }];
}

- (void)setZoom:(float)zoom { self.tab.webView.setPageZoom(std::min(3.f, std::max(0.5f, zoom))); }
- (void)zoomIn:(id)sender { [self setZoom:self.tab.webView.pageZoom() * 1.1f]; }
- (void)zoomOut:(id)sender { [self setZoom:self.tab.webView.pageZoom() / 1.1f]; }
- (void)actualSize:(id)sender { [self setZoom:1]; }

- (void)toggleStatusBar:(id)sender
{
    _statusBar.hidden = !_statusBar.hidden;
    [NSUserDefaults.standardUserDefaults setBool:!_statusBar.hidden forKey:kShowStatusBar];
    [_content arrange];
}

- (void)toggleFavoritesBar:(id)sender
{
    _favoritesAccessory.hidden = !_favoritesAccessory.hidden;
    [NSUserDefaults.standardUserDefaults setBool:!_favoritesAccessory.hidden forKey:kShowFavoritesBar];
}

- (void)toggleTabBar:(id)sender
{
    NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
    [defaults setBool:![defaults boolForKey:kAlwaysShowTabBar] forKey:kAlwaysShowTabBar];
    [self updateTabBar];
}

- (void)toggleBookmark:(id)sender
{
    BrowserTab* tab = self.tab;
    if (!tab.url.length)
        return;
    if ([BrowserData.shared hasBookmark:tab.url]) {
        [BrowserData.shared removeBookmark:tab.url];
        return;
    }
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"Add this page to Favorites";
    alert.informativeText = tab.url;
    alert.icon = [NSImage imageWithSystemSymbolName:@"star.fill" accessibilityDescription:nil];
    [alert addButtonWithTitle:@"Add"];
    [alert addButtonWithTitle:@"Cancel"];
    NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 230, 24)];
    field.stringValue = tab.title;
    alert.accessoryView = field;
    alert.window.initialFirstResponder = field;
    NSString* url = tab.url;
    [alert beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
                      if (response == NSAlertFirstButtonReturn)
                          [BrowserData.shared addBookmark:url title:field.stringValue];
                  }];
}

// -------------------------------------------------------------------------------------------- find ---

- (void)performFind:(id)sender
{
    if (_findBar.hidden) {
        _findBar.hidden = NO;
        [_content arrange];
    }
    NSString* selection = ns(self.tab.webView.selectedText());
    if (selection.length && selection.length < 200 && [selection rangeOfString:@"\n"].location == NSNotFound)
        _findBar.field.stringValue = selection;
    [self.window makeFirstResponder:_findBar.field];
    _findBar.needsDisplay = YES;
    [self countMatches];
}

- (void)controlTextDidEndEditing:(NSNotification*)notification
{
    if (notification.object == _findBar.field)
        _findBar.needsDisplay = YES;
}

- (void)hideFindBar:(id)sender
{
    _findBar.hidden = YES;
    [_content arrange];
    if (self.tab)
        [self.window makeFirstResponder:self.tab.view];
}

- (void)find:(BOOL)backwards
{
    NSString* text = _findBar.field.stringValue;
    if (text.length && !self.tab.webView.findString(str(text), backwards, false))
        NSBeep();
}

- (void)findNext:(id)sender { [self find:NO]; }
- (void)findPrevious:(id)sender { [self find:YES]; }
- (void)findArrow:(NSSegmentedControl*)sender { [self find:sender.selectedSegment == 0]; }

- (void)countMatches
{
    NSString* text = _findBar.field.stringValue;
    if (!text.length) {
        _findBar.count.stringValue = @"";
        return;
    }
    // (the count of the engine: what Find Next finds, one after the other)
    const int n = self.tab.webView.countMatches(str(text));
    _findBar.count.stringValue = n == 0 ? @"Not found" : (n == 1 ? @"1 match" : [NSString stringWithFormat:@"%d matches", n]);
}

- (void)controlTextDidChange:(NSNotification*)notification
{
    if (notification.object != _findBar.field)
        return;
    NSString* text = _findBar.field.stringValue;
    if (text.length)
        self.tab.webView.findString(str(text), false, false);
    [self countMatches];
}

- (BOOL)control:(NSControl*)control textView:(NSTextView*)textView doCommandBySelector:(SEL)selector
{
    if (control != _findBar.field)
        return NO;
    if (selector == @selector(cancelOperation:)) {
        [self hideFindBar:nil];
        return YES;
    }
    if (selector == @selector(insertNewline:)) {
        [self find:(NSEvent.modifierFlags & NSEventModifierFlagShift) != 0];
        return YES;
    }
    return NO;
}

// ------------------------------------------------------------------------------------------ downloads ---

- (void)downloadsChanged
{
    NSToolbar* toolbar = self.window.toolbar;
    for (NSToolbarItem* item in toolbar.items)
        if ([item.itemIdentifier isEqualToString:kDownloads])
            return;
    NSUInteger at = toolbar.items.count;
    for (NSUInteger i = 0; i < toolbar.items.count; ++i)
        if ([toolbar.items[i].itemIdentifier isEqualToString:kShare])
            at = i;
    [toolbar insertItemWithItemIdentifier:kDownloads atIndex:NSInteger(at)];
}

- (void)showDownloads:(id)sender
{
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    NSStackView* stack = [[NSStackView alloc] init];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 10;
    stack.edgeInsets = NSEdgeInsetsMake(14, 14, 14, 14);
    NSTextField* heading = [NSTextField labelWithString:@"Downloads"];
    heading.font = [NSFont boldSystemFontOfSize:13];
    [stack addArrangedSubview:heading];
    NSUInteger shown = 0;
    for (NSURL* file in app.downloads) {
        if (++shown > 8)
            break;
        NSImageView* icon = [NSImageView imageViewWithImage:[NSWorkspace.sharedWorkspace iconForFile:file.path]];
        [icon.widthAnchor constraintEqualToConstant:32].active = YES;
        [icon.heightAnchor constraintEqualToConstant:32].active = YES;
        NSTextField* name = [NSTextField labelWithString:file.lastPathComponent];
        name.lineBreakMode = NSLineBreakByTruncatingMiddle;
        NSNumber* size = nil;
        [file getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
        NSTextField* detail = [NSTextField labelWithString:[NSByteCountFormatter stringFromByteCount:size.longLongValue
                                                                                         countStyle:NSByteCountFormatterCountStyleFile]];
        detail.font = [NSFont systemFontOfSize:11];
        detail.textColor = NSColor.secondaryLabelColor;
        NSStackView* text = [NSStackView stackViewWithViews:@[ name, detail ]];
        text.orientation = NSUserInterfaceLayoutOrientationVertical;
        text.alignment = NSLayoutAttributeLeading;
        text.spacing = 1;
        NSButton* reveal = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"magnifyingglass.circle.fill"
                                                                accessibilityDescription:@"Show in Finder"]
                                              target:self
                                              action:@selector(revealDownload:)];
        reveal.bordered = NO;
        reveal.toolTip = @"Show in Finder";
        reveal.identifier = file.path;
        NSStackView* row = [NSStackView stackViewWithViews:@[ icon, text, reveal ]];
        row.spacing = 10;
        [text setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [row.widthAnchor constraintEqualToConstant:300].active = YES;
        [stack addArrangedSubview:row];
    }
    NSViewController* controller = [[NSViewController alloc] init];
    controller.view = stack;
    _downloadsPopover = [[NSPopover alloc] init];
    _downloadsPopover.behavior = NSPopoverBehaviorTransient;
    _downloadsPopover.contentViewController = controller;
    for (NSToolbarItem* item in self.window.toolbar.items)
        if ([item.itemIdentifier isEqualToString:kDownloads]) {
            [_downloadsPopover showRelativeToToolbarItem:item];
            return;
        }
}

- (void)revealDownload:(NSButton*)sender
{
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:sender.identifier] ]];
}

// --------------------------------------------------------------------------------------------- window ---

- (void)windowDidBecomeMain:(NSNotification*)notification { _tabBar.needsDisplay = YES; }
- (void)windowDidResignMain:(NSNotification*)notification { _tabBar.needsDisplay = YES; }

- (void)windowWillClose:(NSNotification*)notification
{
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    for (BrowserTab* tab in _tabs)
        tab.webView.stopLoading();
    BrowserWindowController* me = self;
    // Released on the next turn: this call runs inside the window's own close.
    dispatch_async(dispatch_get_main_queue(), ^{
        [app.windows removeObject:me];
    });
}

@end
