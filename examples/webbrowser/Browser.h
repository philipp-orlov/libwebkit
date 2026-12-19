// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Motor: what its parts share.

#import <Cocoa/Cocoa.h>

#include <string>

#include "webkit/webkit.hpp"

NSString* ns(const std::string& s);
std::string str(NSString* s);
std::string escapeHtml(const std::string& s);
bool isDark(NSAppearance* appearance);

/// What the address field holds, as a URL: a URL, a host name, or words to search for.
std::string urlForInput(std::string text);
/// HTTPS first: true for an http address whose host is not this computer (localhost) and not a private numeric
/// address. The browser tries such an address with https, and asks before it uses http.
bool needsHttpsFirst(const std::string& url);
/// The https address for an http address (port 80 becomes the default port).
std::string httpsAddress(const std::string& url);
/// The name of the file for a download: from Content-Disposition, else from the address. It is one name, never a path.
NSString* downloadFileName(const webkit::URLResponse& response);
/// The host of a URL without "www." ("example.com"); the last path component of a file; empty when it has none.
NSString* displayHost(NSString* url);

// The pages that the browser makes itself.
extern const char* const kStartURL;    // "about:start"
extern const char* const kHistoryURL;  // "about:history"
extern const char* const kHttpWarningURL;  // "about:http-warning"
std::string startPageHtml(bool dark, bool privateBrowsing);
std::string historyPageHtml(bool dark);
std::string errorPageHtml(const webkit::Error& error, bool dark);
/// The page that asks before the browser uses http for `url`. Its buttons post {action, token} to the script message
/// handler "motor": action is "back" or "continue".
std::string httpWarningHtml(const std::string& url, const std::string& token, bool dark);
std::string sourcePageHtml(const std::string& url, const std::string& source);

/// The folder of the data of the browser: ~/Library/Application Support/Motor. It holds the history, the bookmarks,
/// the icons, and the website data of the engine (WebsiteData).
NSURL* dataFolder();

/// Posted when the bookmarks changed.
extern NSNotificationName const BrowserBookmarksChanged;

/// The history and the bookmarks, kept in Application Support. An entry is a dictionary: url, title, and for the
/// history date (an NSDate).
@interface BrowserData : NSObject
+ (BrowserData*)shared;
@property(nonatomic, readonly) NSArray<NSDictionary*>* history;  ///< the newest first
@property(nonatomic, readonly) NSArray<NSDictionary*>* bookmarks;
- (void)addVisit:(NSString*)url title:(NSString*)title;
- (void)setTitle:(NSString*)title forURL:(NSString*)url;
- (void)clearHistory;
- (BOOL)hasBookmark:(NSString*)url;
- (void)addBookmark:(NSString*)url title:(NSString*)title;
- (void)removeBookmark:(NSString*)url;
/// Bookmarks and history entries whose title or URL has `text`, one for each URL.
- (NSArray<NSDictionary*>*)matchesFor:(NSString*)text limit:(NSUInteger)limit;
/// The address ("example.com/path") that starts with `text`, to complete what is typed; nil when none.
- (NSString*)completionFor:(NSString*)text;
/// The hosts with the most visits that are no bookmarks: url, title.
- (NSArray<NSDictionary*>*)frequentlyVisited:(NSUInteger)limit;
- (void)save;
@end

/// The search engines of the settings: the name and the URL that takes the query.
NSArray<NSArray<NSString*>*>* searchEngines();
NSString* searchEngineName();

/// The icon of a site, by its host. The completion runs on the main thread, with nil when the site has none.
@interface Favicons : NSObject
+ (NSImage*)cachedIconForHost:(NSString*)host;
/// `store`: keep the icon in a file for the next run (not for a private window). `view`: the web view of the tab,
/// whose loader makes the requests, or null when the tab is gone (then the completion does not run).
+ (void)iconForPage:(NSString*)pageURL
         candidates:(NSArray<NSString*>*)candidates
              store:(BOOL)store
               view:(webkit::WebView* (^)(void))view
         completion:(void (^)(NSImage*))completion;
@end

@class BrowserWindowController;

@interface AppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(nonatomic, strong) NSMutableArray<BrowserWindowController*>* windows;
@property(nonatomic, strong) NSMutableArray<NSURL*>* downloads;       ///< the files, the newest first
@property(nonatomic, strong) NSMutableArray<NSString*>* closedTabs;  ///< the URLs, the last closed at the end
- (BrowserWindowController*)newWindowPrivate:(BOOL)privateBrowsing;
- (void)addDownload:(NSURL*)file;
@end

@interface BrowserWindowController : NSWindowController
- (instancetype)initPrivate:(BOOL)privateBrowsing;
/// Load in the selected tab.
- (void)openURL:(const std::string&)url;
- (void)openInNewTab:(const std::string&)url select:(BOOL)select;
- (void)downloadsChanged;
@end
