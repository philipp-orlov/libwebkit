// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebBrowser: a small browser on libwebkit. One window is one tab (the system's window tabs join them); each has
// a toolbar (back, forward, reload, the address field), a progress line and a status line for links.
//
// Usage: WebBrowser [url]

#import <Cocoa/Cocoa.h>

#include <memory>
#include <string>

#include "webkit/webkit.hpp"

using namespace webkit;

@class BrowserWindowController;

namespace {

NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }
std::string str(NSString* s) { return s ? std::string(s.UTF8String) : std::string(); }

std::string escapeHtml(const std::string& s)
{
    std::string out;
    for (char c : s) {
        if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '&')
            out += "&amp;";
        else if (c == '"')
            out += "&quot;";
        else
            out += c;
    }
    return out;
}

const char* kSearch = "https://html.duckduckgo.com/html/?q=";

/// What the address field holds, as a URL: a URL, a host name, or words to search for.
std::string urlForInput(std::string text)
{
    while (!text.empty() && std::isspace(std::uint8_t(text.front())))
        text.erase(text.begin());
    while (!text.empty() && std::isspace(std::uint8_t(text.back())))
        text.pop_back();
    if (text.empty())
        return std::string();
    if (text.find("://") != std::string::npos || text.rfind("about:", 0) == 0 || text.rfind("data:", 0) == 0 ||
        text.rfind("javascript:", 0) == 0 || text.rfind("file:", 0) == 0)
        return text;
    if (text[0] == '/' || text[0] == '~')
        return "file://" + str([ns(text) stringByExpandingTildeInPath]);
    const bool word = text.find(' ') == std::string::npos;
    if (word && (text.rfind("localhost", 0) == 0 || text.rfind("127.", 0) == 0))
        return "http://" + text;
    if (word && text.find('.') != std::string::npos)
        return "https://" + text;
    NSString* q = [ns(text) stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLQueryAllowedCharacterSet];
    return kSearch + str([q stringByReplacingOccurrencesOfString:@"&" withString:@"%26"]);
}

const char* kStartPage = R"(<!doctype html>
<html><head><meta charset=utf-8><title>Start</title>
<style>
  :root { color-scheme: light; }
  body { font: 15px -apple-system, Helvetica, sans-serif; margin: 0; background: #f5f5f7; color: #1d1d1f; }
  main { max-width: 560px; margin: 18vh auto 0; padding: 0 24px; text-align: center; }
  h1 { font-weight: 600; font-size: 34px; margin: 0 0 24px; letter-spacing: -0.5px; }
  form { display: flex; gap: 8px; }
  input { flex: 1; font: inherit; padding: 10px 14px; border: 1px solid #c7c7cc; border-radius: 10px; background: #fff; }
  button { font: inherit; padding: 10px 18px; border: 0; border-radius: 10px; background: #0071e3; color: #fff; }
  ul { list-style: none; padding: 0; margin: 32px 0 0; display: flex; gap: 12px; justify-content: center; flex-wrap: wrap; }
  a { color: #0066cc; text-decoration: none; padding: 8px 12px; background: #fff; border-radius: 8px;
      box-shadow: 0 1px 2px rgba(0,0,0,.08); }
  a:hover { text-decoration: underline; }
  footer { margin-top: 40px; color: #86868b; font-size: 12px; }
</style></head>
<body><main>
  <h1>WebBrowser</h1>
  <form action="https://html.duckduckgo.com/html/" method="get">
    <input name="q" placeholder="Search or enter an address" autofocus><button>Search</button>
  </form>
  <ul>
    <li><a href="https://example.com/">example.com</a></li>
    <li><a href="https://en.wikipedia.org/wiki/Special:Random">Wikipedia</a></li>
    <li><a href="https://news.ycombinator.com/">Hacker News</a></li>
    <li><a href="https://lite.cnn.com/">CNN Lite</a></li>
  </ul>
  <footer>libwebkit __VERSION__</footer>
</main></body></html>)";

/// The C++ side of a tab: the web view and its delegates.
struct Tab final : NavigationDelegate, UIDelegate, WebViewHost
{
    explicit Tab(const WebViewConfiguration& configuration) : view(configuration) {}

    WebView view;
    __weak BrowserWindowController* controller = nil;
    std::string lastFind;

    // NavigationDelegate.
    void didStartProvisionalNavigation(WebView&, const Navigation&) override;
    void didCommitNavigation(WebView&, const Navigation&) override;
    void didFinishNavigation(WebView&, const Navigation&) override;
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error) override;
    void didFailNavigation(WebView&, const Navigation&, const Error& error) override;
    void didReceiveDownload(WebView&, const URLResponse& response, const std::string& body) override;

    // UIDelegate.
    WebView* createWebView(WebView&, const WebViewConfiguration& configuration, const NavigationAction&,
                           const WindowFeatures&) override;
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
        static const bool show = std::getenv("WEBBROWSER_CONSOLE") != nullptr;
        if (show)
            NSLog(@"[console %d] %s", level, text.c_str());
    }

    void showError(const Error& error);
};

}  // namespace

// ------------------------------------------------------------------------------------------- window ---

@interface BrowserWindowController : NSWindowController <NSWindowDelegate, NSToolbarDelegate, NSTextFieldDelegate>
- (instancetype)initWithConfiguration:(const WebViewConfiguration&)configuration;
- (WebView&)webView;
- (void)updateState;
- (void)setStatus:(NSString*)text;
- (void)openURL:(const std::string&)url;
- (NSRect)screenRectForViewPoint:(NSPoint)point;
- (NSView*)webContentView;
@end

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property(nonatomic, strong) NSMutableArray<BrowserWindowController*>* windows;
- (BrowserWindowController*)newWindowWithConfiguration:(const WebViewConfiguration&)configuration tabbed:(BOOL)tabbed;
- (WebViewConfiguration&)configuration;
@end

static NSToolbarItemIdentifier const kNavigation = @"navigation";
static NSToolbarItemIdentifier const kReload = @"reload";
static NSToolbarItemIdentifier const kAddress = @"address";

@implementation BrowserWindowController {
    std::unique_ptr<Tab> _tab;
    NSSegmentedControl* _navigation;
    NSButton* _reload;
    NSTextField* _address;
    NSProgressIndicator* _progress;
    NSTextField* _status;
    NSView* _webView;
    BOOL _editingAddress;
}

- (instancetype)initWithConfiguration:(const WebViewConfiguration&)configuration
{
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1100, 760)
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                             NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    self = [super initWithWindow:window];
    if (!self)
        return nil;
    window.delegate = self;
    window.releasedWhenClosed = NO;
    window.tabbingMode = NSWindowTabbingModePreferred;
    window.tabbingIdentifier = @"WebBrowser";
    window.minSize = NSMakeSize(400, 300);
    window.titleVisibility = NSWindowTitleHidden;
    window.title = @"New Tab";
    window.frameAutosaveName = @"WebBrowserWindow";

    _tab = std::make_unique<Tab>(configuration);
    _tab->controller = self;
    WebView& view = _tab->view;
    view.navigationDelegate = _tab.get();
    view.uiDelegate = _tab.get();
    view.host = _tab.get();  // (before nativeView(): the native view passes on what it does not do itself)
    __weak BrowserWindowController* weakSelf = self;
    view.onChange = [weakSelf](WebView&) { [weakSelf updateState]; };

    NSView* content = window.contentView;
    _webView = (__bridge NSView*)view.nativeView();
    _webView.frame = content.bounds;
    _webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [content addSubview:_webView];

    _progress = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(0, NSHeight(content.bounds) - 3, NSWidth(content.bounds), 3)];
    _progress.style = NSProgressIndicatorStyleBar;
    _progress.indeterminate = NO;
    _progress.minValue = 0;
    _progress.maxValue = 1;
    _progress.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    _progress.hidden = YES;
    [content addSubview:_progress];

    _status = [NSTextField labelWithString:@""];
    _status.font = [NSFont systemFontOfSize:11];
    _status.drawsBackground = YES;
    _status.backgroundColor = [NSColor.windowBackgroundColor colorWithAlphaComponent:0.95];
    _status.bordered = NO;
    _status.lineBreakMode = NSLineBreakByTruncatingMiddle;
    _status.autoresizingMask = NSViewMaxXMargin | NSViewMaxYMargin;
    _status.hidden = YES;
    [content addSubview:_status];

    NSToolbar* toolbar = [[NSToolbar alloc] initWithIdentifier:@"WebBrowserToolbar"];
    toolbar.delegate = self;
    toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    toolbar.allowsUserCustomization = NO;
    window.toolbar = toolbar;
    window.toolbarStyle = NSWindowToolbarStyleUnified;

    [window makeFirstResponder:_webView];
    [self updateState];
    return self;
}

- (WebView&)webView { return _tab->view; }
- (NSView*)webContentView { return _webView; }

- (void)openURL:(const std::string&)url
{
    if (url.empty())
        return;
    if (url == "about:start") {
        std::string page = kStartPage;
        page.replace(page.find("__VERSION__"), 11, webkit::version());
        _tab->view.loadHTMLString(page, "about:start");
    } else {
        _tab->view.load(URLRequest(url));
    }
    [self.window makeFirstResponder:_webView];
}

// ------------------------------------------------------------------------------------------- toolbar ---

- (NSArray<NSToolbarItemIdentifier>*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar
{
    return @[ kNavigation, kReload, kAddress ];
}

- (NSArray<NSToolbarItemIdentifier>*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar
{
    return [self toolbarDefaultItemIdentifiers:toolbar];
}

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier willBeInsertedIntoToolbar:(BOOL)flag
{
    NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:identifier];
    if ([identifier isEqualToString:kNavigation]) {
        _navigation = [NSSegmentedControl segmentedControlWithImages:@[
            [NSImage imageWithSystemSymbolName:@"chevron.backward" accessibilityDescription:@"Back"],
            [NSImage imageWithSystemSymbolName:@"chevron.forward" accessibilityDescription:@"Forward"]
        ]
                                                        trackingMode:NSSegmentSwitchTrackingMomentary
                                                              target:self
                                                              action:@selector(navigate:)];
        _navigation.segmentStyle = NSSegmentStyleSeparated;
        item.view = _navigation;
        item.label = @"Back/Forward";
    } else if ([identifier isEqualToString:kReload]) {
        _reload = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"arrow.clockwise" accessibilityDescription:@"Reload"]
                                     target:self
                                     action:@selector(reloadOrStop:)];
        _reload.bezelStyle = NSBezelStyleTexturedRounded;
        item.view = _reload;
        item.label = @"Reload";
    } else if ([identifier isEqualToString:kAddress]) {
        _address = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 600, 24)];
        _address.placeholderString = @"Search or enter website name";
        _address.delegate = self;
        _address.target = self;
        _address.action = @selector(addressEntered:);
        _address.bezelStyle = NSTextFieldRoundedBezel;
        _address.lineBreakMode = NSLineBreakByTruncatingTail;
        _address.cell.scrollable = YES;
        [_address.widthAnchor constraintGreaterThanOrEqualToConstant:200].active = YES;
        [_address.widthAnchor constraintLessThanOrEqualToConstant:2000].active = YES;
        NSLayoutConstraint* wide = [_address.widthAnchor constraintEqualToConstant:900];
        wide.priority = NSLayoutPriorityDefaultLow;
        wide.active = YES;
        item.view = _address;
        item.label = @"Address";
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
    }
    return item;
}

- (void)navigate:(NSSegmentedControl*)sender
{
    if (sender.selectedSegment == 0)
        [self goBack:sender];
    else
        [self goForward:sender];
}

- (void)reloadOrStop:(id)sender
{
    if (_tab->view.isLoading())
        _tab->view.stopLoading();
    else
        _tab->view.reload();
}

- (void)addressEntered:(NSTextField*)sender
{
    _editingAddress = NO;
    [self openURL:urlForInput(str(sender.stringValue))];
}

- (void)controlTextDidBeginEditing:(NSNotification*)notification { _editingAddress = YES; }
- (void)controlTextDidEndEditing:(NSNotification*)notification
{
    _editingAddress = NO;
    [self updateState];
}

- (BOOL)control:(NSControl*)control textView:(NSTextView*)textView doCommandBySelector:(SEL)selector
{
    if (selector == @selector(cancelOperation:)) {
        _editingAddress = NO;
        [self updateState];
        [self.window makeFirstResponder:_webView];
        return YES;
    }
    return NO;
}

// ------------------------------------------------------------------------------------------- state ---

- (void)updateState
{
    WebView& view = _tab->view;
    std::string url = view.url();
    if (url == "about:start" || url == "about:blank")
        url.clear();
    std::string title = view.title();
    if (title.empty())
        title = url.empty() ? "New Tab" : url;
    self.window.title = ns(title);
    self.window.tab.title = ns(title);
    if (url.rfind("http", 0) == 0 || url.rfind("file", 0) == 0)
        self.window.representedURL = [NSURL URLWithString:ns(url)];
    if (!_editingAddress)
        _address.stringValue = ns(url);
    [_navigation setEnabled:view.canGoBack() forSegment:0];
    [_navigation setEnabled:view.canGoForward() forSegment:1];
    _reload.image = [NSImage imageWithSystemSymbolName:view.isLoading() ? @"xmark" : @"arrow.clockwise"
                              accessibilityDescription:view.isLoading() ? @"Stop" : @"Reload"];
    _progress.hidden = !view.isLoading();
    _progress.doubleValue = view.estimatedProgress();
}

- (void)setStatus:(NSString*)text
{
    _status.hidden = text.length == 0;
    _status.stringValue = text ?: @"";
    [_status sizeToFit];
    NSRect f = _status.frame;
    f.size.width = std::min(NSWidth(f) + 12, NSWidth(self.window.contentView.bounds) * 0.6);
    f.origin = NSMakePoint(0, 0);
    _status.frame = f;
}

- (NSRect)screenRectForViewPoint:(NSPoint)point
{
    NSPoint inWindow = [_webView convertPoint:point toView:nil];
    return [self.window convertRectToScreen:NSMakeRect(inWindow.x, inWindow.y, 1, 1)];
}

// ------------------------------------------------------------------------------------------- menu actions ---

- (void)goBack:(id)sender { _tab->view.goBack(); }
- (void)goForward:(id)sender { _tab->view.goForward(); }
- (void)reload:(id)sender { _tab->view.reload(); }
- (void)stopLoading:(id)sender { _tab->view.stopLoading(); }
- (void)goHome:(id)sender { [self openURL:"about:start"]; }

- (void)openLocation:(id)sender
{
    [self.window makeFirstResponder:_address];
    [_address selectText:sender];
}

- (void)zoomIn:(id)sender { _tab->view.setPageZoom(std::min(3.f, _tab->view.pageZoom() * 1.1f)); }
- (void)zoomOut:(id)sender { _tab->view.setPageZoom(std::max(0.3f, _tab->view.pageZoom() / 1.1f)); }
- (void)actualSize:(id)sender { _tab->view.setPageZoom(1); }

- (void)performFind:(id)sender
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"Find";
    [alert addButtonWithTitle:@"Find"];
    [alert addButtonWithTitle:@"Cancel"];
    NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
    field.stringValue = ns(_tab->lastFind);
    alert.accessoryView = field;
    alert.window.initialFirstResponder = field;
    if ([alert runModal] != NSAlertFirstButtonReturn)
        return;
    _tab->lastFind = str(field.stringValue);
    [self findNext:sender];
}

- (void)findNext:(id)sender
{
    if (!_tab->lastFind.empty() && !_tab->view.findString(_tab->lastFind, false, false))
        NSBeep();
}

- (void)findPrevious:(id)sender
{
    if (!_tab->lastFind.empty() && !_tab->view.findString(_tab->lastFind, true, false))
        NSBeep();
}

- (void)showSource:(id)sender
{
    _tab->view.evaluateJavaScript("document.documentElement.outerHTML", [self](const std::string& json, const Error* error) {
        if (error)
            return;
        NSString* source = [NSJSONSerialization JSONObjectWithData:[ns(json) dataUsingEncoding:NSUTF8StringEncoding]
                                                           options:NSJSONReadingFragmentsAllowed
                                                             error:nil];
        if (![source isKindOfClass:NSString.class])
            return;
        AppDelegate* app = (AppDelegate*)NSApp.delegate;
        BrowserWindowController* w = [app newWindowWithConfiguration:app.configuration tabbed:YES];
        const std::string html = "<title>Source of " + escapeHtml(_tab->view.url()) +
                                 "</title><pre style='white-space:pre-wrap;font:12px Menlo'>" + escapeHtml(str(source)) + "</pre>";
        [w webView].loadHTMLString(html, "about:source");
    });
}

- (BOOL)validateMenuItem:(NSMenuItem*)item
{
    if (item.action == @selector(goBack:))
        return _tab->view.canGoBack();
    if (item.action == @selector(goForward:))
        return _tab->view.canGoForward();
    if (item.action == @selector(stopLoading:))
        return _tab->view.isLoading();
    return YES;
}

- (void)newWindowForTab:(id)sender
{
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    [[app newWindowWithConfiguration:app.configuration tabbed:YES] openURL:"about:start"];
}

- (void)windowWillClose:(NSNotification*)notification
{
    _tab->view.stopLoading();
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    BrowserWindowController* me = self;
    // Released on the next turn: this call runs inside the window's own close.
    dispatch_async(dispatch_get_main_queue(), ^{
        [app.windows removeObject:me];
    });
}

@end

// ----------------------------------------------------------------------------------------- the tab ---

/// Takes the item chosen in the menu of a <select>.
@interface SelectMenuTarget : NSObject
@property(nonatomic, assign) NSInteger chosen;
- (void)choose:(NSMenuItem*)item;
@end

@implementation SelectMenuTarget
- (void)choose:(NSMenuItem*)item { self.chosen = item.tag; }
@end

namespace {

void Tab::didStartProvisionalNavigation(WebView&, const Navigation&) { [controller updateState]; }
void Tab::didCommitNavigation(WebView&, const Navigation&) { [controller updateState]; }
void Tab::didFinishNavigation(WebView&, const Navigation&) { [controller updateState]; }

void Tab::showError(const Error& error)
{
    if (error.code == ErrorCanceled || error.code == ErrorFrameLoadInterrupted)
        return;
    const std::string page =
        "<!doctype html><meta charset=utf-8><title>Failed to open page</title>"
        "<style>body{font:15px -apple-system,Helvetica,sans-serif;background:#f5f5f7;color:#1d1d1f;margin:0}"
        "main{max-width:520px;margin:20vh auto 0;padding:0 24px;text-align:center}"
        "h1{font-size:24px;font-weight:600}p{color:#6e6e73;line-height:1.5}code{word-break:break-all}</style>"
        "<main><h1>WebBrowser can't open the page</h1><p>" +
        escapeHtml(error.description) + "</p><p><code>" + escapeHtml(error.failingUrl) + "</code></p></main>";
    // The page's URL is the one that failed: Reload tries it again.
    view.loadHTMLString(page, error.failingUrl.empty() ? std::string("about:blank") : error.failingUrl);
}

void Tab::didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error)
{
    showError(error);
    [controller updateState];
}

void Tab::didFailNavigation(WebView&, const Navigation&, const Error&) { [controller updateState]; }

void Tab::didReceiveDownload(WebView&, const URLResponse& response, const std::string& body)
{
    NSString* name = [NSURL URLWithString:ns(response.url)].lastPathComponent;
    for (const auto& h : response.headers) {
        if (strcasecmp(h.first.c_str(), "content-disposition") != 0)
            continue;
        const std::size_t f = h.second.find("filename=");
        if (f == std::string::npos)
            continue;
        std::string v = h.second.substr(f + 9);
        if (!v.empty() && v[0] == '"')
            v = v.substr(1, v.find('"', 1) - 1);
        else
            v = v.substr(0, v.find(';'));
        if (!v.empty())
            name = ns(v);
    }
    name = name.lastPathComponent;
    if (name.length == 0 || [name isEqualToString:@"/"])
        name = @"download";
    NSURL* folder = [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL* target = [folder URLByAppendingPathComponent:name];
    for (int i = 2; [NSFileManager.defaultManager fileExistsAtPath:target.path]; ++i)
        target = [folder URLByAppendingPathComponent:[NSString stringWithFormat:@"%@ %d.%@", name.stringByDeletingPathExtension, i,
                                                                                 name.pathExtension]];
    NSData* data = [NSData dataWithBytes:body.data() length:body.size()];
    if ([data writeToURL:target atomically:YES])
        [controller setStatus:[@"Downloaded " stringByAppendingString:target.lastPathComponent]];
    else
        NSBeep();
}

WebView* Tab::createWebView(WebView&, const WebViewConfiguration& configuration, const NavigationAction&, const WindowFeatures&)
{
    AppDelegate* app = (AppDelegate*)NSApp.delegate;
    return &[[app newWindowWithConfiguration:configuration tabbed:YES] webView];
}

void Tab::webViewDidClose(WebView&)
{
    BrowserWindowController* c = controller;
    dispatch_async(dispatch_get_main_queue(), ^{
        [c.window close];
    });
}

void Tab::runJavaScriptAlertPanel(WebView& v, const std::string& message, std::function<void()> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = ns(message);
    alert.informativeText = [NSURL URLWithString:ns(v.url())].host ?: @"";
    [alert runModal];
    completion();
}

void Tab::runJavaScriptConfirmPanel(WebView& v, const std::string& message, std::function<void(bool)> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = ns(message);
    alert.informativeText = [NSURL URLWithString:ns(v.url())].host ?: @"";
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    completion([alert runModal] == NSAlertFirstButtonReturn);
}

void Tab::runJavaScriptTextInputPanel(WebView& v, const std::string& prompt, const std::string& defaultText,
                                      std::function<void(bool, const std::string&)> completion)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = ns(prompt);
    alert.informativeText = [NSURL URLWithString:ns(v.url())].host ?: @"";
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
    field.stringValue = ns(defaultText);
    alert.accessoryView = field;
    alert.window.initialFirstResponder = field;
    const bool ok = [alert runModal] == NSAlertFirstButtonReturn;
    completion(ok, ok ? str(field.stringValue) : std::string());
}

void Tab::runSelectMenu(WebView& v, const std::vector<std::string>& options, int selected, float x, float y,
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
    [menu popUpMenuPositioningItem:at atLocation:NSMakePoint(x * zoom, y * zoom) inView:[controller webContentView]];
    completion(int(target.chosen));
}

void Tab::hoverLink(WebView&, const std::string& url) { [controller setStatus:ns(url)]; }

}  // namespace

// ---------------------------------------------------------------------------------------- application ---

@implementation AppDelegate {
    WebViewConfiguration _configuration;
    std::vector<std::string> _pending;
}

- (WebViewConfiguration&)configuration { return _configuration; }

- (BrowserWindowController*)newWindowWithConfiguration:(const WebViewConfiguration&)configuration tabbed:(BOOL)tabbed
{
    BrowserWindowController* c = [[BrowserWindowController alloc] initWithConfiguration:configuration];
    [self.windows addObject:c];
    NSWindow* key = NSApp.keyWindow;
    if (tabbed && key && key.tabbingIdentifier && [key.tabbingIdentifier isEqualToString:@"WebBrowser"]) {
        [key addTabbedWindow:c.window ordered:NSWindowAbove];
    } else if (NSWindow* last = self.windows.count > 1 ? self.windows[self.windows.count - 2].window : nil) {
        [c.window setFrame:NSOffsetRect(last.frame, 24, -24) display:NO];
    } else if (!c.window.frameAutosaveName.length || ![c.window setFrameUsingName:c.window.frameAutosaveName]) {
        [c.window center];
    }
    [c showWindow:nil];
    [c.window makeKeyAndOrderFront:nil];
    return c;
}

- (void)newWindow:(id)sender { [[self newWindowWithConfiguration:_configuration tabbed:NO] openURL:"about:start"]; }

- (void)newTab:(id)sender { [[self newWindowWithConfiguration:_configuration tabbed:YES] openURL:"about:start"]; }

- (void)applicationWillFinishLaunching:(NSNotification*)notification
{
    self.windows = [NSMutableArray array];
    [NSAppleEventManager.sharedAppleEventManager setEventHandler:self
                                                     andSelector:@selector(handleURLEvent:withReplyEvent:)
                                                   forEventClass:kInternetEventClass
                                                      andEventID:kAEGetURL];
}

- (void)handleURLEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply
{
    const std::string url = str([event paramDescriptorForKeyword:keyDirectObject].stringValue);
    if (self.windows.count == 0)
        _pending.push_back(url);
    else
        [[self newWindowWithConfiguration:_configuration tabbed:YES] openURL:url];
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    NSArray<NSString*>* args = NSProcessInfo.processInfo.arguments;
    for (NSUInteger i = 1; i < args.count; ++i)
        if (![args[i] hasPrefix:@"-"])
            _pending.push_back(urlForInput(str(args[i])));
    if (_pending.empty())
        _pending.push_back("about:start");
    for (std::size_t i = 0; i < _pending.size(); ++i)
        [[self newWindowWithConfiguration:_configuration tabbed:i > 0] openURL:_pending[i]];
    _pending.clear();
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender { return YES; }

- (void)applicationWillTerminate:(NSNotification*)notification
{
    if (_configuration.websiteDataStore)
        _configuration.websiteDataStore->save();
}

- (BOOL)applicationSupportsSecureRestorableState:(NSApplication*)app { return YES; }

@end

// ----------------------------------------------------------------------------------------------- menus ---

static NSMenuItem* addItem(NSMenu* menu, NSString* title, SEL action, NSString* key, NSEventModifierFlags modifiers = NSEventModifierFlagCommand)
{
    NSMenuItem* item = [menu addItemWithTitle:title action:action keyEquivalent:key];
    item.keyEquivalentModifierMask = modifiers;
    return item;
}

static void buildMenus()
{
    NSMenu* bar = [[NSMenu alloc] init];
    auto submenu = [&](NSString* title) {
        NSMenuItem* top = [bar addItemWithTitle:title action:nil keyEquivalent:@""];
        NSMenu* menu = [[NSMenu alloc] initWithTitle:title];
        top.submenu = menu;
        return menu;
    };

    NSMenu* app = submenu(@"WebBrowser");
    addItem(app, @"About WebBrowser", @selector(orderFrontStandardAboutPanel:), @"");
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Hide WebBrowser", @selector(hide:), @"h");
    addItem(app, @"Hide Others", @selector(hideOtherApplications:), @"h", NSEventModifierFlagCommand | NSEventModifierFlagOption);
    addItem(app, @"Show All", @selector(unhideAllApplications:), @"");
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Quit WebBrowser", @selector(terminate:), @"q");

    NSMenu* file = submenu(@"File");
    addItem(file, @"New Window", @selector(newWindow:), @"n");
    addItem(file, @"New Tab", @selector(newTab:), @"t");
    addItem(file, @"Open Location…", @selector(openLocation:), @"l");
    [file addItem:NSMenuItem.separatorItem];
    addItem(file, @"Close Tab", @selector(performClose:), @"w");

    NSMenu* edit = submenu(@"Edit");
    addItem(edit, @"Undo", @selector(undo:), @"z");
    addItem(edit, @"Redo", @selector(redo:), @"Z");
    [edit addItem:NSMenuItem.separatorItem];
    addItem(edit, @"Cut", @selector(cut:), @"x");
    addItem(edit, @"Copy", @selector(copy:), @"c");
    addItem(edit, @"Paste", @selector(paste:), @"v");
    addItem(edit, @"Select All", @selector(selectAll:), @"a");
    [edit addItem:NSMenuItem.separatorItem];
    addItem(edit, @"Find…", @selector(performFind:), @"f");
    addItem(edit, @"Find Next", @selector(findNext:), @"g");
    addItem(edit, @"Find Previous", @selector(findPrevious:), @"G");

    NSMenu* view = submenu(@"View");
    addItem(view, @"Reload Page", @selector(reload:), @"r");
    addItem(view, @"Stop", @selector(stopLoading:), @".");
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"Actual Size", @selector(actualSize:), @"0");
    addItem(view, @"Zoom In", @selector(zoomIn:), @"+");
    addItem(view, @"Zoom Out", @selector(zoomOut:), @"-");
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"View Source", @selector(showSource:), @"u", NSEventModifierFlagCommand | NSEventModifierFlagOption);
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"Enter Full Screen", @selector(toggleFullScreen:), @"f", NSEventModifierFlagCommand | NSEventModifierFlagControl);

    NSMenu* history = submenu(@"History");
    addItem(history, @"Back", @selector(goBack:), @"[");
    addItem(history, @"Forward", @selector(goForward:), @"]");
    addItem(history, @"Home", @selector(goHome:), @"H");

    NSMenu* window = submenu(@"Window");
    addItem(window, @"Minimize", @selector(performMiniaturize:), @"m");
    addItem(window, @"Zoom", @selector(performZoom:), @"");
    [window addItem:NSMenuItem.separatorItem];
    addItem(window, @"Show Previous Tab", @selector(selectPreviousTab:), @"{");
    addItem(window, @"Show Next Tab", @selector(selectNextTab:), @"}");
    NSApp.windowsMenu = window;

    NSApp.mainMenu = bar;
}

int main(int argc, const char* argv[])
{
    @autoreleasepool {
        NSApplication* app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        NSWindow.allowsAutomaticWindowTabbing = YES;
        AppDelegate* delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        buildMenus();
        [app run];
    }
    return 0;
}
