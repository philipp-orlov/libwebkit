// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The history, the bookmarks, the site icons, and the pages that the browser makes itself.

#import "Browser.h"

using namespace webkit;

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

bool isDark(NSAppearance* appearance)
{
    return [[appearance bestMatchFromAppearancesWithNames:@[ NSAppearanceNameAqua, NSAppearanceNameDarkAqua ]]
        isEqualToString:NSAppearanceNameDarkAqua];
}

const char* const kStartURL = "about:start";
const char* const kHistoryURL = "about:history";
const char* const kHttpWarningURL = "about:http-warning";
NSNotificationName const BrowserBookmarksChanged = @"BrowserBookmarksChanged";

NSArray<NSArray<NSString*>*>* searchEngines()
{
    return @[
        @[ @"DuckDuckGo", @"https://html.duckduckgo.com/html/?q=" ], @[ @"Google", @"https://www.google.com/search?q=" ],
        @[ @"Bing", @"https://www.bing.com/search?q=" ], @[ @"Yahoo", @"https://search.yahoo.com/search?p=" ],
        @[ @"Ecosia", @"https://www.ecosia.org/search?q=" ]
    ];
}

static NSArray<NSString*>* searchEngine()
{
    NSString* name = [NSUserDefaults.standardUserDefaults stringForKey:@"SearchEngine"];
    for (NSArray<NSString*>* engine in searchEngines())
        if ([engine[0] isEqualToString:name])
            return engine;
    return searchEngines()[0];
}

NSString* searchEngineName() { return searchEngine()[0]; }

std::string urlForInput(std::string text)
{
    while (!text.empty() && std::isspace(std::uint8_t(text.front())))
        text.erase(text.begin());
    while (!text.empty() && std::isspace(std::uint8_t(text.back())))
        text.pop_back();
    if (text.empty())
        return std::string();
    const bool search = text.rfind("? ", 0) == 0;  // (a search row of the address field)
    if (search)
        text.erase(0, 2);
    if (!search) {
        // (No javascript: and no data: URL: a person can be asked to paste one, and its script would run in the open page.)
        if (text.find("://") != std::string::npos || text.rfind("about:", 0) == 0 || text.rfind("file:", 0) == 0)
            return text;
        if (text[0] == '/' || text[0] == '~')
            return "file://" + str([ns(text) stringByExpandingTildeInPath]);
        const bool word = text.find(' ') == std::string::npos;
        // A host by its IPv4 address, and this computer: local servers, which have http as a rule.
        const std::string host = text.substr(0, text.find_first_of(":/"));
        if (word && (host == "localhost" || (host.find('.') != std::string::npos && host.find_first_not_of("0123456789.") == std::string::npos)))
            return "http://" + text;
        if (word && text.find('.') != std::string::npos)
            return "https://" + text;
    }
    NSString* q = [ns(text) stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLQueryAllowedCharacterSet];
    q = [[q stringByReplacingOccurrencesOfString:@"&" withString:@"%26"] stringByReplacingOccurrencesOfString:@"+" withString:@"%2B"];
    return str(searchEngine()[1]) + str(q);
}

bool needsHttpsFirst(const std::string& url)
{
    if (url.rfind("http://", 0) != 0)
        return false;
    std::string host = str([NSURL URLWithString:ns(url)].host.lowercaseString);
    if (host.empty() || host == "localhost" || (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0))
        return false;
    if (host.find(':') != std::string::npos)  // IPv6: this computer, unique local (fc00::/7), link local (fe80::/10)
        return !(host == "::1" || host.rfind("fc", 0) == 0 || host.rfind("fd", 0) == 0 || host.rfind("fe8", 0) == 0 ||
                 host.rfind("fe9", 0) == 0 || host.rfind("fea", 0) == 0 || host.rfind("feb", 0) == 0);
    int a = 0, b = 0, c = 0, d = 0;
    char end = 0;
    if (std::sscanf(host.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &end) == 4)  // IPv4: 10/8, 172.16/12, 192.168/16, 127/8, 169.254/16
        return !(a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254));
    return true;
}

std::string httpsAddress(const std::string& url)
{
    NSURLComponents* parts = [NSURLComponents componentsWithString:ns(url)];
    parts.scheme = @"https";
    if (parts.port.intValue == 80)
        parts.port = nil;
    return str(parts.string);
}

NSString* downloadFileName(const URLResponse& response)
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
    if (name.length == 0 || [name isEqualToString:@"/"] || [name isEqualToString:@".."] || [name isEqualToString:@"."])
        name = @"download";
    return name;
}

NSString* displayHost(NSString* url)
{
    if (!url.length)
        return @"";
    NSURL* u = [NSURL URLWithString:url];
    if (u.isFileURL)
        return u.lastPathComponent ?: @"";
    NSString* host = u.host ?: @"";
    return [host hasPrefix:@"www."] ? [host substringFromIndex:4] : host;
}

/// The address as it is typed: no scheme, no "www.", no slash at the end of a bare host.
static NSString* typedForm(NSString* url)
{
    NSRange scheme = [url rangeOfString:@"://"];
    NSString* s = scheme.location == NSNotFound ? url : [url substringFromIndex:NSMaxRange(scheme)];
    if ([s hasPrefix:@"www."])
        s = [s substringFromIndex:4];
    return s;
}

// --------------------------------------------------------------------------------------------- data ---

NSURL* dataFolder()
{
    static NSURL* folder = [] {
        NSFileManager* files = NSFileManager.defaultManager;
        NSURL* support = [files URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject;
        NSURL* motor = [support URLByAppendingPathComponent:@"Motor" isDirectory:YES];
        // The first start with the new name: the data and the settings of "WebBrowser" (the name before) move over.
        NSURL* old = [support URLByAppendingPathComponent:@"WebBrowser" isDirectory:YES];
        if (![files fileExistsAtPath:motor.path] && [files fileExistsAtPath:old.path] && [files moveItemAtURL:old toURL:motor error:nil])
            for (NSString* key in [NSUserDefaults.standardUserDefaults persistentDomainForName:@"net.gotcf.webbrowser"])
                [NSUserDefaults.standardUserDefaults
                    setObject:[NSUserDefaults.standardUserDefaults persistentDomainForName:@"net.gotcf.webbrowser"][key]
                       forKey:key];
        [files createDirectoryAtURL:motor withIntermediateDirectories:YES attributes:nil error:nil];
        return motor;
    }();
    return folder;
}

@implementation BrowserData {
    NSMutableArray<NSDictionary*>* _history;
    NSMutableArray<NSDictionary*>* _bookmarks;
    NSURL* _folder;
    BOOL _saveScheduled;
}

+ (BrowserData*)shared
{
    static BrowserData* data = [[BrowserData alloc] init];
    return data;
}

- (instancetype)init
{
    self = [super init];
    if (!self)
        return nil;
    _folder = dataFolder();
    _history = [[NSArray arrayWithContentsOfURL:[_folder URLByAppendingPathComponent:@"History.plist"]] mutableCopy] ?: [NSMutableArray array];
    _bookmarks = [[NSArray arrayWithContentsOfURL:[_folder URLByAppendingPathComponent:@"Bookmarks.plist"]] mutableCopy];
    if (!_bookmarks)
        _bookmarks = [NSMutableArray array];
    return self;
}

- (NSArray<NSDictionary*>*)history { return _history; }
- (NSArray<NSDictionary*>*)bookmarks { return _bookmarks; }

- (void)saveSoon
{
    if (_saveScheduled)
        return;
    _saveScheduled = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self save];
    });
}

- (void)save
{
    _saveScheduled = NO;
    [_history writeToURL:[_folder URLByAppendingPathComponent:@"History.plist"] atomically:YES];
    [_bookmarks writeToURL:[_folder URLByAppendingPathComponent:@"Bookmarks.plist"] atomically:YES];
}

- (void)addVisit:(NSString*)url title:(NSString*)title
{
    if (!url.length)
        return;
    if (_history.count && [_history[0][@"url"] isEqualToString:url]) {
        _history[0] = @{@"url" : url, @"title" : title.length ? title : _history[0][@"title"], @"date" : NSDate.date};
    } else {
        [_history insertObject:@{@"url" : url, @"title" : title ?: @"", @"date" : NSDate.date} atIndex:0];
        if (_history.count > 5000)
            [_history removeLastObject];
    }
    [self saveSoon];
}

- (void)setTitle:(NSString*)title forURL:(NSString*)url
{
    if (!title.length)
        return;
    for (NSUInteger i = 0; i < std::min<NSUInteger>(_history.count, 16); ++i) {
        NSDictionary* entry = _history[i];
        if (![entry[@"url"] isEqualToString:url])
            continue;
        if (![entry[@"title"] isEqualToString:title]) {
            _history[i] = @{@"url" : url, @"title" : title, @"date" : entry[@"date"]};
            [self saveSoon];
        }
        return;
    }
}

- (void)clearHistory
{
    [_history removeAllObjects];
    [self save];
}

- (BOOL)hasBookmark:(NSString*)url
{
    for (NSDictionary* b in _bookmarks)
        if ([b[@"url"] isEqualToString:url])
            return YES;
    return NO;
}

- (void)addBookmark:(NSString*)url title:(NSString*)title
{
    if (!url.length || [self hasBookmark:url])
        return;
    [_bookmarks addObject:@{@"url" : url, @"title" : title.length ? title : displayHost(url)}];
    [self save];
    [NSNotificationCenter.defaultCenter postNotificationName:BrowserBookmarksChanged object:nil];
}

- (void)removeBookmark:(NSString*)url
{
    for (NSUInteger i = 0; i < _bookmarks.count; ++i)
        if ([_bookmarks[i][@"url"] isEqualToString:url]) {
            [_bookmarks removeObjectAtIndex:i];
            break;
        }
    [self save];
    [NSNotificationCenter.defaultCenter postNotificationName:BrowserBookmarksChanged object:nil];
}

- (NSArray<NSDictionary*>*)matchesFor:(NSString*)text limit:(NSUInteger)limit
{
    NSMutableArray<NSDictionary*>* out = [NSMutableArray array];
    NSMutableSet<NSString*>* seen = [NSMutableSet set];
    for (NSArray<NSDictionary*>* list in @[ _bookmarks, _history ])
        for (NSDictionary* entry in list) {
            if (out.count >= limit)
                return out;
            NSString* url = entry[@"url"];
            if ([seen containsObject:url])
                continue;
            if ([url rangeOfString:text options:NSCaseInsensitiveSearch].location == NSNotFound &&
                [entry[@"title"] rangeOfString:text options:NSCaseInsensitiveSearch].location == NSNotFound)
                continue;
            [seen addObject:url];
            [out addObject:entry];
        }
    return out;
}

- (NSString*)completionFor:(NSString*)text
{
    if ([text rangeOfString:@" "].location != NSNotFound)
        return nil;
    for (NSArray<NSDictionary*>* list in @[ _bookmarks, _history ])
        for (NSDictionary* entry in list) {
            NSString* url = entry[@"url"];
            if (![url hasPrefix:@"http"])
                continue;
            NSString* typed = typedForm(url);
            if (![typed.lowercaseString hasPrefix:text.lowercaseString])
                continue;
            // The site alone, unless the typed text is already in its path.
            const NSRange slash = [typed rangeOfString:@"/"];
            if (slash.location != NSNotFound && slash.location >= text.length)
                typed = [typed substringToIndex:slash.location];
            return [text stringByAppendingString:[typed substringFromIndex:text.length]];
        }
    return nil;
}

- (NSArray<NSDictionary*>*)frequentlyVisited:(NSUInteger)limit
{
    NSMutableSet<NSString*>* bookmarked = [NSMutableSet set];
    for (NSDictionary* b in _bookmarks)
        [bookmarked addObject:displayHost(b[@"url"])];
    NSCountedSet<NSString*>* counts = [NSCountedSet set];
    NSMutableDictionary<NSString*, NSString*>* urls = [NSMutableDictionary dictionary];
    for (NSDictionary* entry in _history) {
        NSURL* u = [NSURL URLWithString:entry[@"url"]];
        NSString* host = displayHost(entry[@"url"]);
        if (!u.host.length || ![u.scheme hasPrefix:@"http"] || [bookmarked containsObject:host])
            continue;
        [counts addObject:host];
        if (!urls[host])
            urls[host] = [NSString stringWithFormat:@"%@://%@/", u.scheme, u.host];
    }
    NSArray<NSString*>* hosts = [counts.allObjects sortedArrayUsingComparator:^NSComparisonResult(NSString* a, NSString* b) {
        const NSUInteger x = [counts countForObject:a], y = [counts countForObject:b];
        return x > y ? NSOrderedAscending : (x < y ? NSOrderedDescending : [a compare:b]);
    }];
    NSMutableArray<NSDictionary*>* out = [NSMutableArray array];
    for (NSString* host in hosts) {
        if (out.count >= limit || [counts countForObject:host] < 2)
            break;
        [out addObject:@{@"url" : urls[host], @"title" : host}];
    }
    return out;
}

@end

// -------------------------------------------------------------------------------------------- icons ---

@implementation Favicons

+ (NSCache<NSString*, NSImage*>*)cache
{
    static NSCache<NSString*, NSImage*>* cache = [[NSCache alloc] init];
    return cache;
}

/// The file of the icon of a site: the icons stay from one run of the browser to the next.
+ (NSURL*)fileForHost:(NSString*)host
{
    NSURL* folder = [dataFolder() URLByAppendingPathComponent:@"Icons" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nil];
    return [folder URLByAppendingPathComponent:[host stringByReplacingOccurrencesOfString:@"/" withString:@"_"]];
}

+ (NSImage*)cachedIconForHost:(NSString*)host
{
    if (!host.length)
        return nil;
    if (NSImage* cached = [self.cache objectForKey:host])
        return cached;
    NSImage* stored = [[NSImage alloc] initWithContentsOfURL:[self fileForHost:host]];
    if (!stored.isValid)
        return nil;
    [self.cache setObject:stored forKey:host];
    return stored;
}

/// The first of `urls` that gives an image, with the loader of the web view that `view` returns: the request obeys the
/// rules of the engine and of the store of that view. `view` returns null when the tab is gone: the work stops there.
+ (void)fetch:(NSArray<NSURL*>*)urls at:(NSUInteger)index host:(NSString*)host store:(BOOL)store view:(WebView* (^)(void))view completion:(void (^)(NSImage*))completion
{
    WebView* webView = view();
    if (!webView)
        return;
    if (index >= urls.count) {
        completion(nil);
        return;
    }
    // (A data: URL is decoded in place by the loader, with no request.)
    URLRequest request(str(urls[index].absoluteString));
    request.headers.emplace_back("Accept", "image/*,*/*;q=0.8");
    request.headers.emplace_back("Sec-Fetch-Dest", "image");
    webView->loadResource(request, [=](const URLResponse& response, const std::string& body, const Error* error) {
        NSData* data = error || response.statusCode != 200 ? nil : [NSData dataWithBytes:body.data() length:body.size()];
        NSImage* image = data.length ? [[NSImage alloc] initWithData:data] : nil;
        if (!image.isValid || image.size.width < 1) {
            [self fetch:urls at:index + 1 host:host store:store view:view completion:completion];
            return;
        }
        [self.cache setObject:image forKey:host];
        if (store)
            [data writeToURL:[self fileForHost:host] atomically:YES];
        completion(image);
    });
}

+ (void)iconForPage:(NSString*)pageURL candidates:(NSArray<NSString*>*)candidates store:(BOOL)store view:(WebView* (^)(void))view completion:(void (^)(NSImage*))completion
{
    NSURL* page = [NSURL URLWithString:pageURL];
    if (!page.host.length || ![page.scheme hasPrefix:@"http"]) {
        completion(nil);
        return;
    }
    if (NSImage* cached = [self cachedIconForHost:page.host]) {
        completion(cached);
        return;
    }
    NSMutableArray<NSURL*>* urls = [NSMutableArray array];
    for (NSString* candidate in candidates)
        // (a page can give its icon in the link itself, as a data: URL)
        if (NSURL* u = [NSURL URLWithString:candidate relativeToURL:page]; [u.scheme hasPrefix:@"http"] || [u.scheme isEqualToString:@"data"])
            [urls addObject:u.absoluteURL];
    // (with the port of the site: a local server is not at port 80)
    if (NSURL* root = [NSURL URLWithString:@"/favicon.ico" relativeToURL:page])
        [urls addObject:root.absoluteURL];
    [self fetch:urls at:0 host:page.host store:store view:view completion:completion];
}

@end

// -------------------------------------------------------------------------------------------- pages ---

namespace {

struct Palette
{
    const char* background;
    const char* text;
    const char* secondary;
    const char* panel;
    const char* link;
};

Palette palette(bool dark)
{
    return dark ? Palette{"#1e1e1e", "#ffffff", "#98989d", "#2c2c2e", "#4da3ff"} : Palette{"#f5f5f7", "#1d1d1f", "#6e6e73", "#ffffff", "#0066cc"};
}

std::string pageHead(const std::string& title, bool dark, const std::string& css)
{
    const Palette p = palette(dark);
    return "<!doctype html><html><head><meta charset=utf-8><title>" + escapeHtml(title) +
           "</title><style>html{background:" + p.background + "}body{margin:0;font:13px -apple-system,'Helvetica Neue',Helvetica,sans-serif;background:" + p.background +
           ";color:" + p.text + "}a{color:" + p.link + ";text-decoration:none}" + css + "</style></head><body>";
}

/// A tile of the start page: the icon of the site (the icon that the browser has kept, over a letter) and its name.
/// The page makes no request: a site must not learn that the user opened a new tab.
std::string tile(NSDictionary* entry)
{
    static const char* colors[] = {"#ff9f0a", "#30b0c7", "#34c759", "#5856d6", "#ff375f", "#007aff", "#af52de", "#a2845e"};
    NSString* host = displayHost(entry[@"url"]);
    NSString* title = [entry[@"title"] length] ? entry[@"title"] : host;
    NSString* letter = title.length ? [[title substringWithRange:[title rangeOfComposedCharacterSequenceAtIndex:0]] uppercaseString] : @"?";
    NSURL* u = [NSURL URLWithString:entry[@"url"]];
    std::string html = "<a class=tile href=\"" + escapeHtml(str(entry[@"url"])) + "\"><div class=icon style=\"background:" +
                       colors[host.hash % 8] + "\">" + escapeHtml(str(letter));
    if (NSImage* icon = [Favicons cachedIconForHost:u.host]) {
        NSData* png = [[NSBitmapImageRep imageRepWithData:icon.TIFFRepresentation] representationUsingType:NSBitmapImageFileTypePNG
                                                                                                properties:@{}];
        if (png.length)
            html += "<img src=\"data:image/png;base64," + str([png base64EncodedStringWithOptions:0]) + "\">";
    }
    return html + "</div><div class=label>" + escapeHtml(str(title)) + "</div></a>";
}

}  // namespace

std::string startPageHtml(bool dark, bool privateBrowsing)
{
    const Palette p = palette(dark);
    std::string html = pageHead(
        "Start Page", dark,
        std::string("main{max-width:770px;margin:0 auto;padding:56px 32px 32px}h2{font-size:22px;font-weight:700;margin:0 0 16px}"
                    "section{margin:0 0 40px}.grid{display:flex;flex-wrap:wrap;gap:22px 14px}"
                    ".tile{display:block;width:98px;text-align:center;color:") +
            p.text +
            "}.icon{position:relative;width:64px;height:64px;margin:0 auto 7px;border-radius:15px;overflow:hidden;"
            "font-size:30px;font-weight:600;line-height:64px;color:#fff;box-shadow:0 1px 3px rgba(0,0,0,.18)}"
            ".icon img{position:absolute;left:0;top:0;width:64px;height:64px;background:#fff}"
            ".label{font-size:12px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
            ".private{background:" +
            p.panel + ";border-radius:14px;padding:18px 22px}.private p{margin:6px 0 0;color:" + p.secondary + ";line-height:1.45}");
    html += "<main>";
    if (privateBrowsing)
        html += "<section class=private><h2>Private Browsing</h2><p>Motor keeps no history of the pages of this window. "
                "It drops the cookies and the website data of this window when the application quits.</p></section>";
    BrowserData* data = BrowserData.shared;
    if (data.bookmarks.count) {
        html += "<section><h2>Favorites</h2><div class=grid>";
        for (NSDictionary* b in data.bookmarks)
            html += tile(b);
        html += "</div></section>";
    }
    NSArray<NSDictionary*>* frequent = privateBrowsing ? @[] : [data frequentlyVisited:14];
    if (frequent.count) {
        html += "<section><h2>Frequently Visited</h2><div class=grid>";
        for (NSDictionary* f in frequent)
            html += tile(f);
        html += "</div></section>";
    }
    return html + "</main></body></html>";
}

std::string historyPageHtml(bool dark)
{
    const Palette p = palette(dark);
    std::string html = pageHead("History", dark,
                                std::string("main{max-width:820px;margin:0 auto;padding:40px 32px}h1{font-size:26px;margin:0 0 8px}"
                                            "h2{font-size:13px;font-weight:600;margin:26px 0 6px;color:") +
                                    p.secondary + "}.row{display:flex;gap:12px;padding:7px 12px;background:" + p.panel +
                                    ";margin-bottom:1px}.row:first-of-type{border-radius:9px 9px 0 0}.row:last-of-type{border-radius:0 0 9px 9px}"
                                    ".time{width:52px;flex:none;color:" +
                                    p.secondary + "}.title{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:" + p.text +
                                    "}.host{flex:none;max-width:240px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:" +
                                    p.secondary + "}.none{color:" + p.secondary + "}");
    html += "<main><h1>History</h1>";
    NSArray<NSDictionary*>* history = BrowserData.shared.history;
    if (!history.count)
        html += "<p class=none>The history is empty.</p>";
    NSDateFormatter* day = [[NSDateFormatter alloc] init];
    day.dateStyle = NSDateFormatterFullStyle;
    day.doesRelativeDateFormatting = YES;
    NSDateFormatter* time = [[NSDateFormatter alloc] init];
    time.timeStyle = NSDateFormatterShortStyle;
    NSString* current = nil;
    NSUInteger count = 0;
    for (NSDictionary* entry in history) {
        if (++count > 1000)
            break;
        NSString* d = [day stringFromDate:entry[@"date"]];
        if (![d isEqualToString:current]) {
            if (current)
                html += "</div>";
            html += "<h2>" + escapeHtml(str(d)) + "</h2><div>";
            current = d;
        }
        NSString* title = [entry[@"title"] length] ? entry[@"title"] : entry[@"url"];
        html += "<a class=row href=\"" + escapeHtml(str(entry[@"url"])) + "\"><span class=time>" +
                escapeHtml(str([time stringFromDate:entry[@"date"]])) + "</span><span class=title>" + escapeHtml(str(title)) +
                "</span><span class=host>" + escapeHtml(str(displayHost(entry[@"url"]))) + "</span></a>";
    }
    if (current)
        html += "</div>";
    return html + "</main></body></html>";
}

std::string errorPageHtml(const Error& error, bool dark)
{
    const Palette p = palette(dark);
    // Why, after "because"; other errors give their own sentence.
    std::string because, sentence;
    const std::string host = str([NSURL URLWithString:ns(error.failingUrl)].host);
    if (error.code == ErrorCannotFindHost)
        because = "Motor can\xE2\x80\x99t find the server \xE2\x80\x9C" + escapeHtml(host) + "\xE2\x80\x9D";
    else if (error.code == ErrorTimedOut)
        because = "the server where this page is located isn\xE2\x80\x99t responding";
    else if (error.code == ErrorBadURL)
        because = "the address is invalid";
    else
        sentence = escapeHtml(error.description);
    std::string html = pageHead("Failed to open page", dark,
                                std::string("main{max-width:560px;margin:24vh auto 0;padding:0 32px;text-align:center;color:") + p.secondary +
                                    "}h1{font-size:24px;font-weight:700;margin:0 0 12px}p{font-size:14px;line-height:1.5;margin:0;"
                                    "overflow-wrap:anywhere}");
    html += "<main><h1>Motor Can\xE2\x80\x99t Open the Page</h1><p>Motor can\xE2\x80\x99t open the page \xE2\x80\x9C" +
            escapeHtml(error.failingUrl) + "\xE2\x80\x9D";
    if (!because.empty())
        html += " because " + because;
    html += ".";
    if (!sentence.empty())
        html += " " + sentence;
    return html + "</p></main></body></html>";
}

std::string httpWarningHtml(const std::string& url, const std::string& token, bool dark)
{
    const Palette p = palette(dark);
    const std::string host = str([NSURL URLWithString:ns(url)].host);
    // (No script element: Back and Forward write this page again as innerHTML, which runs none.)
    const std::string post = "window.webkit.messageHandlers.motor.postMessage({action:'%',token:'" + escapeHtml(token) + "'})";
    auto button = [&](const char* action, const char* label, const char* kind) {
        std::string call = post;
        call.replace(call.find('%'), 1, action);
        return std::string("<button class=") + kind + " onclick=\"" + call + "\">" + label + "</button>";
    };
    std::string html = pageHead("Not Secure", dark,
                                std::string("main{max-width:560px;margin:22vh auto 0;padding:0 32px;text-align:center;color:") + p.secondary +
                                    "}h1{font-size:24px;font-weight:700;margin:0 0 12px;color:" + p.text +
                                    "}p{font-size:14px;line-height:1.5;margin:0 0 22px;overflow-wrap:anywhere}"
                                    "button{font:13px -apple-system,'Helvetica Neue',Helvetica,sans-serif;padding:6px 16px;margin:0 5px;"
                                    "border-radius:7px;border:1px solid " + p.secondary + ";background:" + p.panel + ";color:" + p.text +
                                    "}button.main{background:" + p.link + ";border-color:" + p.link + ";color:#fff}");
    html += "<main><h1>This Site Is Not Secure</h1><p>The site \xE2\x80\x9C" + escapeHtml(host) +
            "\xE2\x80\x9D does not support a secure connection. Other people on the network can read and change what you send and "
            "receive.</p>" +
            button("back", "Go Back", "main") + button("continue", "Continue to HTTP Site", "plain");
    return html + "</main></body></html>";
}

std::string sourcePageHtml(const std::string& url, const std::string& source)
{
    return "<!doctype html><meta charset=utf-8><title>Source of " + escapeHtml(url) +
           "</title><pre style='white-space:pre-wrap;font:12px Menlo,monospace;margin:12px'>" + escapeHtml(source) + "</pre>";
}
