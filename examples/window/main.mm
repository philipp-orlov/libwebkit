// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The smallest application on libwebkit: one window with one web view. The title of the window is the title of the page.
//
// Usage: webkit_window [url]

#import <Cocoa/Cocoa.h>

#include <memory>
#include <string>

#include "webkit/webkit.hpp"

using namespace webkit;

namespace {

/// The delegates of the view: this example only writes a load that failed to the log.
struct Host final : NavigationDelegate
{
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error) override
    {
        NSLog(@"The page did not load: %s", error.description.c_str());
    }
};

}  // namespace

@interface AppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation AppDelegate {
    NSWindow* _window;
    Host _host;
    std::unique_ptr<WebView> _view;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1000, 700)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                                                    NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.releasedWhenClosed = NO;

    // A view with the default configuration keeps its cookies and its storage in the default website data store.
    _view = std::make_unique<WebView>(WebViewConfiguration());
    _view->navigationDelegate = &_host;
    NSWindow* window = _window;
    _view->onChange = [window](WebView& view) { window.title = [NSString stringWithUTF8String:view.title().c_str()]; };
    _window.contentView = (__bridge NSView*)_view->nativeView();

    NSArray<NSString*>* arguments = NSProcessInfo.processInfo.arguments;
    _view->load(URLRequest(arguments.count > 1 ? arguments[1].UTF8String : "https://example.com/"));

    [_window center];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender { return YES; }

@end

int main()
{
    @autoreleasepool {
        NSApplication* app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        NSMenu* bar = [[NSMenu alloc] init];
        NSMenuItem* item = [bar addItemWithTitle:@"" action:nil keyEquivalent:@""];
        item.submenu = [[NSMenu alloc] init];
        [item.submenu addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        app.mainMenu = bar;
        AppDelegate* delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
