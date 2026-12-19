// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Motor: a browser on libwebkit, with the interface of a Mac browser. A window has a toolbar (back and forward,
// the address field, share, new tab), tabs, a favorites bar, a find bar and a status bar; the application keeps
// the history, the bookmarks and the downloads.
//
// Usage: Motor [url ...]

#import "Browser.h"

using namespace webkit;

// ------------------------------------------------------------------------------------------ settings ---

@interface SettingsController : NSWindowController
@end

@implementation SettingsController {
    NSTextField* _home;
    NSPopUpButton* _opens;
    NSPopUpButton* _search;
}

- (instancetype)init
{
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 520, 170)
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                     backing:NSBackingStoreBuffered
                                                       defer:YES];
    self = [super initWithWindow:window];
    if (!self)
        return nil;
    window.title = @"General";
    window.releasedWhenClosed = NO;
    NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;

    _opens = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    _opens.target = self;
    _opens.action = @selector(changed:);
    [_opens addItemsWithTitles:@[ @"Start Page", @"Homepage" ]];
    [_opens selectItemAtIndex:[defaults boolForKey:@"OpenHomePage"] ? 1 : 0];

    _home = [NSTextField textFieldWithString:[defaults stringForKey:@"HomePage"] ?: @""];
    _home.placeholderString = @"https://www.example.com/";
    _home.target = self;
    _home.action = @selector(changed:);
    [_home.widthAnchor constraintEqualToConstant:280].active = YES;

    _search = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    _search.target = self;
    _search.action = @selector(changed:);
    for (NSArray<NSString*>* engine in searchEngines())
        [_search addItemWithTitle:engine[0]];
    [_search selectItemWithTitle:searchEngineName()];

    NSGridView* grid = [NSGridView gridViewWithViews:@[
        @[ [NSTextField labelWithString:@"New windows open with:"], _opens ], @[ [NSTextField labelWithString:@"Homepage:"], _home ],
        @[ [NSTextField labelWithString:@"Search engine:"], _search ]
    ]];
    [grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;
    grid.rowAlignment = NSGridRowAlignmentFirstBaseline;
    grid.rowSpacing = 12;
    grid.columnSpacing = 8;
    grid.translatesAutoresizingMaskIntoConstraints = NO;
    [window.contentView addSubview:grid];
    [NSLayoutConstraint activateConstraints:@[
        [grid.centerXAnchor constraintEqualToAnchor:window.contentView.centerXAnchor],
        [grid.centerYAnchor constraintEqualToAnchor:window.contentView.centerYAnchor]
    ]];
    [window center];
    return self;
}

- (void)changed:(id)sender
{
    NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
    [defaults setBool:_opens.indexOfSelectedItem == 1 forKey:@"OpenHomePage"];
    [defaults setObject:_home.stringValue forKey:@"HomePage"];
    [defaults setObject:_search.titleOfSelectedItem forKey:@"SearchEngine"];
}

- (void)windowWillClose:(NSNotification*)notification { [self changed:nil]; }

@end

// ---------------------------------------------------------------------------------------- application ---

@implementation AppDelegate {
    std::vector<std::string> _pending;
    SettingsController* _settings;
    NSMenu* _historyMenu;
    NSMenu* _bookmarksMenu;
    NSInteger _historyFixed;    // the items of the History menu before the pages
    NSInteger _bookmarksFixed;
}

/// The page of a new window: the start page, or the homepage of the settings.
static std::string firstPage()
{
    NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
    NSString* home = [defaults stringForKey:@"HomePage"];
    return [defaults boolForKey:@"OpenHomePage"] && home.length ? urlForInput(str(home)) : std::string(kStartURL);
}

- (BrowserWindowController*)newWindowPrivate:(BOOL)privateBrowsing
{
    BrowserWindowController* c = [[BrowserWindowController alloc] initPrivate:privateBrowsing];
    NSWindow* last = self.windows.lastObject.window;
    [self.windows addObject:c];
    if (last) {
        [c.window setFrame:NSOffsetRect(last.frame, 24, -24) display:NO];
    } else if (![c.window setFrameUsingName:@"BrowserWindow"]) {
        [c.window center];
    }
    c.window.frameAutosaveName = @"BrowserWindow";
    [c showWindow:nil];
    [c.window makeKeyAndOrderFront:nil];
    return c;
}

- (BrowserWindowController*)frontBrowser
{
    for (NSWindow* window in NSApp.orderedWindows)
        for (BrowserWindowController* c in self.windows)
            if (c.window == window && window.visible)
                return c;
    return nil;
}

- (void)newWindow:(id)sender { [[self newWindowPrivate:NO] openURL:firstPage()]; }
- (void)newPrivateWindow:(id)sender { [[self newWindowPrivate:YES] openURL:kStartURL]; }

// With no window, these commands of a window open one.
- (void)newTab:(id)sender { [self newWindow:sender]; }
- (void)openLocation:(id)sender { [self newWindow:sender]; }
- (void)showHistory:(id)sender { [[self newWindowPrivate:NO] openURL:kHistoryURL]; }

- (void)reopenClosedTab:(id)sender
{
    if (!self.closedTabs.count)
        return;
    NSString* url = self.closedTabs.lastObject;
    [self.closedTabs removeLastObject];
    [[self newWindowPrivate:NO] openURL:str(url)];
}

- (void)openMenuURL:(NSMenuItem*)sender { [[self newWindowPrivate:NO] openURL:str(sender.representedObject)]; }

- (BOOL)validateMenuItem:(NSMenuItem*)item
{
    if (item.action == @selector(reopenClosedTab:))
        return self.closedTabs.count > 0;
    return YES;
}

- (void)showSettings:(id)sender
{
    if (!_settings)
        _settings = [[SettingsController alloc] init];
    [_settings showWindow:sender];
    [_settings.window makeKeyAndOrderFront:sender];
}

- (void)clearHistory:(id)sender
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"Clear the history?";
    alert.informativeText = @"This removes the history, the cookies and the other website data.";
    [alert addButtonWithTitle:@"Clear History"];
    [alert addButtonWithTitle:@"Cancel"];
    if ([alert runModal] != NSAlertFirstButtonReturn)
        return;
    [BrowserData.shared clearHistory];
    [self.closedTabs removeAllObjects];
    WebsiteDataStore::defaultDataStore()->removeAllData();
}

- (void)addDownload:(NSURL*)file
{
    [self.downloads insertObject:file atIndex:0];
    for (BrowserWindowController* c in self.windows)
        [c downloadsChanged];
    // The Downloads stack of the Dock shows the new file.
    [NSDistributedNotificationCenter.defaultCenter postNotificationName:@"com.apple.DownloadFileFinished" object:file.path];
}

// ---------------------------------------------------------------------- the History and Bookmarks menus ---

- (void)menuNeedsUpdate:(NSMenu*)menu
{
    const BOOL history = menu == _historyMenu;
    while (menu.numberOfItems > (history ? _historyFixed : _bookmarksFixed))
        [menu removeItemAtIndex:menu.numberOfItems - 1];
    NSMutableSet<NSString*>* seen = [NSMutableSet set];
    NSArray<NSDictionary*>* entries = history ? BrowserData.shared.history : BrowserData.shared.bookmarks;
    if (entries.count)
        [menu addItem:NSMenuItem.separatorItem];
    for (NSDictionary* entry in entries) {
        if (seen.count >= (history ? 20 : 60))
            break;
        if ([seen containsObject:entry[@"url"]])
            continue;
        [seen addObject:entry[@"url"]];
        NSString* title = [entry[@"title"] length] ? entry[@"title"] : entry[@"url"];
        if (title.length > 60)
            title = [[title substringToIndex:60] stringByAppendingString:@"…"];
        NSMenuItem* item = [menu addItemWithTitle:title action:@selector(openMenuURL:) keyEquivalent:@""];
        item.representedObject = entry[@"url"];
        item.toolTip = entry[@"url"];
        item.image = [[Favicons cachedIconForHost:[NSURL URLWithString:entry[@"url"]].host] copy]
                         ?: [NSImage imageWithSystemSymbolName:@"globe" accessibilityDescription:nil];
        item.image.size = NSMakeSize(16, 16);
    }
    if (history && entries.count) {
        [menu addItem:NSMenuItem.separatorItem];
        [menu addItemWithTitle:@"Clear History…" action:@selector(clearHistory:) keyEquivalent:@""];
    }
}

// --------------------------------------------------------------------------------------------- launch ---

- (void)applicationWillFinishLaunching:(NSNotification*)notification
{
    self.windows = [NSMutableArray array];
    self.downloads = [NSMutableArray array];
    self.closedTabs = [NSMutableArray array];
    [NSAppleEventManager.sharedAppleEventManager setEventHandler:self
                                                     andSelector:@selector(handleURLEvent:withReplyEvent:)
                                                   forEventClass:kInternetEventClass
                                                      andEventID:kAEGetURL];
}

- (void)handleURLEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply
{
    const std::string url = str([event paramDescriptorForKeyword:keyDirectObject].stringValue);
    if (!NSApp.running)
        _pending.push_back(url);
    else if (BrowserWindowController* front = [self frontBrowser])
        [front openInNewTab:url select:YES];
    else
        [[self newWindowPrivate:NO] openURL:url];
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    NSArray<NSString*>* args = NSProcessInfo.processInfo.arguments;
    for (NSUInteger i = 1; i < args.count; ++i)
        if (![args[i] hasPrefix:@"-"])
            _pending.push_back(urlForInput(str(args[i])));
    if (_pending.empty())
        _pending.push_back(firstPage());
    BrowserWindowController* window = [self newWindowPrivate:NO];
    [window openURL:_pending[0]];
    for (std::size_t i = 1; i < _pending.size(); ++i)
        [window openInNewTab:_pending[i] select:NO];
    _pending.clear();
    [NSApp activateIgnoringOtherApps:YES];
}

/// A click on the Dock icon with no window open.
- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)visible
{
    if (!visible)
        [self newWindow:sender];
    return YES;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender { return NO; }

- (void)applicationWillTerminate:(NSNotification*)notification
{
    [BrowserData.shared save];
    WebsiteDataStore::defaultDataStore()->save();
}

- (BOOL)applicationSupportsSecureRestorableState:(NSApplication*)app { return YES; }

// ----------------------------------------------------------------------------------------------- menus ---

static NSMenuItem* addItem(NSMenu* menu, NSString* title, SEL action, NSString* key, NSEventModifierFlags modifiers = NSEventModifierFlagCommand)
{
    NSMenuItem* item = [menu addItemWithTitle:title action:action keyEquivalent:key];
    item.keyEquivalentModifierMask = modifiers;
    return item;
}

- (void)buildMenus
{
    const NSEventModifierFlags command = NSEventModifierFlagCommand, shift = NSEventModifierFlagShift, option = NSEventModifierFlagOption,
                               control = NSEventModifierFlagControl;
    NSMenu* bar = [[NSMenu alloc] init];
    auto submenu = [&](NSString* title) {
        NSMenuItem* top = [bar addItemWithTitle:title action:nil keyEquivalent:@""];
        NSMenu* menu = [[NSMenu alloc] initWithTitle:title];
        top.submenu = menu;
        return menu;
    };

    NSMenu* app = submenu(@"Motor");
    addItem(app, @"About Motor", @selector(orderFrontStandardAboutPanel:), @"");
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Settings…", @selector(showSettings:), @",");
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Clear History…", @selector(clearHistory:), @"");
    [app addItem:NSMenuItem.separatorItem];
    NSMenu* services = [[NSMenu alloc] initWithTitle:@"Services"];
    [app addItemWithTitle:@"Services" action:nil keyEquivalent:@""].submenu = services;
    NSApp.servicesMenu = services;
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Hide Motor", @selector(hide:), @"h");
    addItem(app, @"Hide Others", @selector(hideOtherApplications:), @"h", command | option);
    addItem(app, @"Show All", @selector(unhideAllApplications:), @"");
    [app addItem:NSMenuItem.separatorItem];
    addItem(app, @"Quit Motor", @selector(terminate:), @"q");

    NSMenu* file = submenu(@"File");
    addItem(file, @"New Window", @selector(newWindow:), @"n");
    addItem(file, @"New Private Window", @selector(newPrivateWindow:), @"N");
    addItem(file, @"New Tab", @selector(newTab:), @"t");
    addItem(file, @"Open File…", @selector(openFile:), @"o");
    addItem(file, @"Open Location…", @selector(openLocation:), @"l");
    [file addItem:NSMenuItem.separatorItem];
    addItem(file, @"Close Window", @selector(performClose:), @"W");
    addItem(file, @"Close Tab", @selector(closeCurrentTab:), @"w");
    addItem(file, @"Save As…", @selector(savePageAs:), @"s");

    NSMenu* edit = submenu(@"Edit");
    addItem(edit, @"Undo", @selector(undo:), @"z");
    addItem(edit, @"Redo", @selector(redo:), @"Z");
    [edit addItem:NSMenuItem.separatorItem];
    addItem(edit, @"Cut", @selector(cut:), @"x");
    addItem(edit, @"Copy", @selector(copy:), @"c");
    addItem(edit, @"Paste", @selector(paste:), @"v");
    addItem(edit, @"Select All", @selector(selectAll:), @"a");
    [edit addItem:NSMenuItem.separatorItem];
    NSMenu* find = [[NSMenu alloc] initWithTitle:@"Find"];
    [edit addItemWithTitle:@"Find" action:nil keyEquivalent:@""].submenu = find;
    addItem(find, @"Find…", @selector(performFind:), @"f");
    addItem(find, @"Find Next", @selector(findNext:), @"g");
    addItem(find, @"Find Previous", @selector(findPrevious:), @"G");
    addItem(find, @"Hide Find Banner", @selector(hideFindBar:), @"F");

    NSMenu* view = submenu(@"View");
    addItem(view, @"Always Show Tab Bar", @selector(toggleTabBar:), @"");
    addItem(view, @"Show Favorites Bar", @selector(toggleFavoritesBar:), @"B");
    addItem(view, @"Show Status Bar", @selector(toggleStatusBar:), @"/");
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"Stop", @selector(stopLoading:), @".");
    addItem(view, @"Reload Page", @selector(reload:), @"r");
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"Actual Size", @selector(actualSize:), @"0");
    addItem(view, @"Zoom In", @selector(zoomIn:), @"+");
    addItem(view, @"Zoom Out", @selector(zoomOut:), @"-");
    [view addItem:NSMenuItem.separatorItem];
    addItem(view, @"Enter Full Screen", @selector(toggleFullScreen:), @"f", command | control);

    _historyMenu = submenu(@"History");
    addItem(_historyMenu, @"Show All History", @selector(showHistory:), @"y");
    [_historyMenu addItem:NSMenuItem.separatorItem];
    addItem(_historyMenu, @"Back", @selector(goBack:), @"[");
    addItem(_historyMenu, @"Forward", @selector(goForward:), @"]");
    addItem(_historyMenu, @"Home", @selector(goHome:), @"H");
    [_historyMenu addItem:NSMenuItem.separatorItem];
    addItem(_historyMenu, @"Reopen Last Closed Tab", @selector(reopenClosedTab:), @"T");
    _historyFixed = _historyMenu.numberOfItems;
    _historyMenu.delegate = self;

    _bookmarksMenu = submenu(@"Bookmarks");
    addItem(_bookmarksMenu, @"Add Bookmark…", @selector(toggleBookmark:), @"d");
    _bookmarksFixed = _bookmarksMenu.numberOfItems;
    _bookmarksMenu.delegate = self;

    NSMenu* develop = submenu(@"Develop");
    addItem(develop, @"Show Page Source", @selector(showSource:), @"u", command | option);

    NSMenu* window = submenu(@"Window");
    addItem(window, @"Minimize", @selector(performMiniaturize:), @"m");
    addItem(window, @"Zoom", @selector(performZoom:), @"");
    [window addItem:NSMenuItem.separatorItem];
    addItem(window, @"Show Previous Tab", @selector(selectPreviousTab:), @"\t", control | shift);
    addItem(window, @"Show Next Tab", @selector(selectNextTab:), @"\t", control);
    // Command-1 to Command-9 select a tab; the items take the keys without a place in the menu.
    for (NSInteger i = 1; i <= 9; ++i) {
        NSMenuItem* item = addItem(window, [NSString stringWithFormat:@"Show Tab %ld", long(i)], @selector(selectTabByNumber:),
                                   [NSString stringWithFormat:@"%ld", long(i)]);
        item.tag = i;
        item.hidden = YES;
        item.allowsKeyEquivalentWhenHidden = YES;
    }
    [window addItem:NSMenuItem.separatorItem];
    addItem(window, @"Bring All to Front", @selector(arrangeInFront:), @"");
    NSApp.windowsMenu = window;

    NSMenu* help = submenu(@"Help");
    NSApp.helpMenu = help;

    NSApp.mainMenu = bar;
}

@end

int main(int argc, const char* argv[])
{
    @autoreleasepool {
        dataFolder();  // (before the website data store, which is in this folder: the first start moves the old folder)
        NSApplication* app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        NSWindow.allowsAutomaticWindowTabbing = NO;
        AppDelegate* delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        [delegate buildMenus];
        [app run];
    }
    return 0;
}
