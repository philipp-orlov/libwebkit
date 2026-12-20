// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebKitView: the NSView of a WebView, or of a page that another process draws (makeNativeView, ViewPage). For a
// WebView it draws the view's display list with Core Graphics; for another page it shows the pixels of the page's last
// frame. It gives the page the mouse, the wheel and the keys. The view keeps its picture in surfaces that its layer shows: for a new frame it
// moves the last picture by the scroll and draws only the damage (WebView::takeDamage). Its own WebViewHost passes what it does not do itself to the host the application
// set before nativeView() (setNeedsDisplay, the cursor and the clipboard are the view's).

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "platform/mac/draw_mac.hpp"
#include "webkit/webkit.hpp"

using namespace webkit;

@class WebKitView;

namespace {

struct ViewHost final : WebViewHost
{
    __weak WebKitView* view = nil;
    WebViewHost* next = nullptr;

    void setNeedsDisplay(WebView& v) override;
    void setCursor(WebView& v, CursorType cursor) override;
    void setToolTip(WebView& v, const std::string& text) override;
    void hoverLink(WebView& v, const std::string& url) override
    {
        if (next)
            next->hoverLink(v, url);
    }
    void consoleMessage(WebView& v, int level, const std::string& text) override
    {
        if (next)
            next->consoleMessage(v, level, text);
    }
    void writeClipboard(const std::string& text) override
    {
        NSPasteboard* board = NSPasteboard.generalPasteboard;
        [board clearContents];
        [board setString:[NSString stringWithUTF8String:text.c_str()] ?: @"" forType:NSPasteboardTypeString];
    }
    std::string readClipboard() override
    {
        NSString* s = [NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
        return s ? std::string(s.UTF8String) : std::string();
    }
};

/// The page of the view of a WebView: the WebView itself.
struct WebViewPage final : ViewPage
{
    explicit WebViewPage(WebView& v) : view(v) {}
    WebView& view;

    void setFrame(float width, float height) override { view.setFrame(width, height); }
    void setDeviceScale(float scale) override { view.setDeviceScale(scale); }
    void setPrefersDarkColorScheme(bool dark) override { view.setPrefersDarkColorScheme(dark); }
    void setFocused(bool focused) override { view.setFocused(focused); }
    void mouseMove(float x, float y, int modifiers) override { view.mouseMove(x, y, modifiers); }
    void mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers) override { view.mouseDown(x, y, button, clickCount, modifiers); }
    void mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers) override { view.mouseUp(x, y, button, clickCount, modifiers); }
    void mouseExit() override { view.mouseExit(); }
    void scrollWheel(float x, float y, float deltaX, float deltaY, int modifiers) override { view.scrollWheel(x, y, deltaX, deltaY, modifiers); }
    void keyDown(const KeyEventInfo& key) override { view.keyDown(key); }
    void keyUp(const KeyEventInfo& key) override { view.keyUp(key); }
    void copy() override { view.copy(); }
    void cut() override { view.cut(); }
    void paste() override { view.paste(); }
    void selectAll() override { view.selectAll(); }
    AccessibilityNode accessibilityTree() override { return view.accessibilityTree(); }
    bool accessibilityPress(std::uint64_t id) override { return view.accessibilityPress(id); }
    bool accessibilityFocus(std::uint64_t id) override { return view.accessibilityFocus(id); }
    bool frame(const std::function<void(const std::uint8_t*, std::size_t, std::size_t, std::size_t)>&) override { return false; }
};

void showCursor(CursorType cursor)
{
    NSCursor* c = NSCursor.arrowCursor;
    switch (cursor) {
    case CursorType::Pointer: c = NSCursor.pointingHandCursor; break;
    case CursorType::IBeam: c = NSCursor.IBeamCursor; break;
    case CursorType::Move: c = NSCursor.openHandCursor; break;
    case CursorType::NotAllowed: c = NSCursor.operationNotAllowedCursor; break;
    case CursorType::Crosshair: c = NSCursor.crosshairCursor; break;
    case CursorType::Grab: c = NSCursor.openHandCursor; break;
    case CursorType::Grabbing: c = NSCursor.closedHandCursor; break;
    case CursorType::ResizeEW: c = NSCursor.resizeLeftRightCursor; break;
    case CursorType::ResizeNS: c = NSCursor.resizeUpDownCursor; break;
    default: break;
    }
    if (cursor == CursorType::None)
        [NSCursor setHiddenUntilMouseMoves:YES];
    else
        [c set];
}

/// A picture of the view, in device pixels (BGRA, rows from the top).
struct Surface
{
    IOSurfaceRef surface = nullptr;
    std::uint64_t frame = 0;  ///< the number of the frame it holds (0: none)
};

/// What a frame changed, in device pixels.
struct FrameDamage
{
    std::uint64_t frame = 0;
    bool moved = false;  ///< all of it changed, or the picture moved
    std::vector<CGRect> rects;
};

double milliseconds()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

IOSurfaceRef createSurface(std::size_t width, std::size_t height)
{
    NSDictionary* properties = @{
        (id)kIOSurfaceWidth : @(width),
        (id)kIOSurfaceHeight : @(height),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @(std::uint32_t('BGRA')),
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!surface)
        return nullptr;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (CFPropertyListRef list = CGColorSpaceCopyPropertyList(space)) {
        IOSurfaceSetValue(surface, kIOSurfaceColorSpace, list);
        CFRelease(list);
    }
    CGColorSpaceRelease(space);
    return surface;
}

int modifiersOf(NSEvent* event)
{
    const NSEventModifierFlags f = event.modifierFlags;
    int m = 0;
    if (f & NSEventModifierFlagShift)
        m |= ModifierShift;
    if (f & NSEventModifierFlagControl)
        m |= ModifierControl;
    if (f & NSEventModifierFlagOption)
        m |= ModifierAlt;
    if (f & NSEventModifierFlagCommand)
        m |= ModifierMeta;
    if (f & NSEventModifierFlagCapsLock)
        m |= ModifierCapsLock;
    return m;
}

/// KeyboardEvent.code, key and keyCode of the keys that type no text.
struct SpecialKey
{
    unsigned short virtualKey;
    const char* code;
    const char* key;
    int keyCode;
};

const SpecialKey kSpecial[] = {
    {kVK_Return, "Enter", "Enter", 13},          {kVK_ANSI_KeypadEnter, "NumpadEnter", "Enter", 13},
    {kVK_Tab, "Tab", "Tab", 9},                  {kVK_Delete, "Backspace", "Backspace", 8},
    {kVK_ForwardDelete, "Delete", "Delete", 46}, {kVK_Escape, "Escape", "Escape", 27},
    {kVK_LeftArrow, "ArrowLeft", "ArrowLeft", 37}, {kVK_RightArrow, "ArrowRight", "ArrowRight", 39},
    {kVK_UpArrow, "ArrowUp", "ArrowUp", 38},     {kVK_DownArrow, "ArrowDown", "ArrowDown", 40},
    {kVK_Home, "Home", "Home", 36},              {kVK_End, "End", "End", 35},
    {kVK_PageUp, "PageUp", "PageUp", 33},        {kVK_PageDown, "PageDown", "PageDown", 34},
    {kVK_F1, "F1", "F1", 112},  {kVK_F2, "F2", "F2", 113},  {kVK_F3, "F3", "F3", 114},  {kVK_F4, "F4", "F4", 115},
    {kVK_F5, "F5", "F5", 116},  {kVK_F6, "F6", "F6", 117},  {kVK_F7, "F7", "F7", 118},  {kVK_F8, "F8", "F8", 119},
    {kVK_F9, "F9", "F9", 120},  {kVK_F10, "F10", "F10", 121}, {kVK_F11, "F11", "F11", 122}, {kVK_F12, "F12", "F12", 123},
};

/// KeyboardEvent.code of the keys that type text (the US layout's names, as browsers give them).
const char* codeOf(unsigned short k)
{
    switch (k) {
    case kVK_ANSI_A: return "KeyA"; case kVK_ANSI_B: return "KeyB"; case kVK_ANSI_C: return "KeyC";
    case kVK_ANSI_D: return "KeyD"; case kVK_ANSI_E: return "KeyE"; case kVK_ANSI_F: return "KeyF";
    case kVK_ANSI_G: return "KeyG"; case kVK_ANSI_H: return "KeyH"; case kVK_ANSI_I: return "KeyI";
    case kVK_ANSI_J: return "KeyJ"; case kVK_ANSI_K: return "KeyK"; case kVK_ANSI_L: return "KeyL";
    case kVK_ANSI_M: return "KeyM"; case kVK_ANSI_N: return "KeyN"; case kVK_ANSI_O: return "KeyO";
    case kVK_ANSI_P: return "KeyP"; case kVK_ANSI_Q: return "KeyQ"; case kVK_ANSI_R: return "KeyR";
    case kVK_ANSI_S: return "KeyS"; case kVK_ANSI_T: return "KeyT"; case kVK_ANSI_U: return "KeyU";
    case kVK_ANSI_V: return "KeyV"; case kVK_ANSI_W: return "KeyW"; case kVK_ANSI_X: return "KeyX";
    case kVK_ANSI_Y: return "KeyY"; case kVK_ANSI_Z: return "KeyZ";
    case kVK_ANSI_0: return "Digit0"; case kVK_ANSI_1: return "Digit1"; case kVK_ANSI_2: return "Digit2";
    case kVK_ANSI_3: return "Digit3"; case kVK_ANSI_4: return "Digit4"; case kVK_ANSI_5: return "Digit5";
    case kVK_ANSI_6: return "Digit6"; case kVK_ANSI_7: return "Digit7"; case kVK_ANSI_8: return "Digit8";
    case kVK_ANSI_9: return "Digit9";
    case kVK_Space: return "Space"; case kVK_ANSI_Minus: return "Minus"; case kVK_ANSI_Equal: return "Equal";
    case kVK_ANSI_LeftBracket: return "BracketLeft"; case kVK_ANSI_RightBracket: return "BracketRight";
    case kVK_ANSI_Backslash: return "Backslash"; case kVK_ANSI_Semicolon: return "Semicolon";
    case kVK_ANSI_Quote: return "Quote"; case kVK_ANSI_Comma: return "Comma"; case kVK_ANSI_Period: return "Period";
    case kVK_ANSI_Slash: return "Slash"; case kVK_ANSI_Grave: return "Backquote";
    default: return "";
    }
}

KeyEventInfo keyInfo(NSEvent* event)
{
    KeyEventInfo info;
    info.modifiers = modifiersOf(event);
    info.repeat = event.type == NSEventTypeKeyDown && event.isARepeat;
    for (const SpecialKey& s : kSpecial)
        if (s.virtualKey == event.keyCode) {
            info.code = s.code;
            info.key = s.key;
            info.keyCode = s.keyCode;
            return info;
        }
    info.code = codeOf(event.keyCode);
    NSString* chars = (info.modifiers & (ModifierMeta | ModifierControl)) ? event.charactersIgnoringModifiers : event.characters;
    std::string text = chars ? std::string(chars.UTF8String) : std::string();
    // The private use characters of AppKit's function keys type nothing.
    if (!text.empty() && std::uint8_t(text[0]) == 0xEF && text.size() >= 3 && std::uint8_t(text[1]) >= 0x9C && std::uint8_t(text[1]) <= 0x9F)
        text.clear();
    info.key = text.empty() ? std::string("Unidentified") : text;
    if (text == " ")
        info.keyCode = 32;
    else if (text.size() == 1 && std::isalnum(std::uint8_t(text[0])))
        info.keyCode = std::toupper(std::uint8_t(text[0]));
    if (!(info.modifiers & (ModifierMeta | ModifierControl)))
        info.text = text;
    return info;
}

}  // namespace

@interface WebKitView : NSView
@property(nonatomic, assign) WebView* webView;  ///< null for the page of another process (and after detach)
- (ViewPage*)page;                              ///< where the input goes; null after detach
@end

/// One item of the page for VoiceOver and the other assistive applications, from the engine's accessibility tree.
@interface WebKitAccessibilityItem : NSAccessibilityElement
@property(nonatomic, weak) WebKitView* owner;
@property(nonatomic) std::uint64_t itemID;
@property(nonatomic) NSRect viewRect;  ///< in the coordinates of the view (flipped)
@property(nonatomic) BOOL hasFocus;
@end

@implementation WebKitAccessibilityItem

- (NSRect)accessibilityFrame
{
    WebKitView* owner = self.owner;
    if (!owner.window)
        return NSZeroRect;
    return [owner.window convertRectToScreen:[owner convertRect:self.viewRect toView:nil]];
}

- (id)accessibilityParent { return self.owner; }

- (BOOL)isAccessibilitySelectorAllowed:(SEL)selector
{
    if (selector == @selector(accessibilityPerformPress))
        return self.itemID != 0 && [@[ NSAccessibilityLinkRole, NSAccessibilityButtonRole, NSAccessibilityCheckBoxRole, NSAccessibilityRadioButtonRole,
                                        NSAccessibilityPopUpButtonRole ] containsObject:self.accessibilityRole];
    if (selector == @selector(setAccessibilityFocused:))
        return self.itemID != 0;
    return [super isAccessibilitySelectorAllowed:selector];
}

- (BOOL)accessibilityPerformPress
{
    WebKitView* owner = self.owner;
    return owner.page && self.itemID && owner.page->accessibilityPress(self.itemID);
}

- (BOOL)isAccessibilityFocused { return self.hasFocus; }

- (void)setAccessibilityFocused:(BOOL)focused
{
    WebKitView* owner = self.owner;
    if (focused && owner.page && self.itemID && owner.page->accessibilityFocus(self.itemID)) {
        [owner.window makeFirstResponder:owner];
        self.hasFocus = YES;
    }
}

@end

@implementation WebKitView {
    ViewHost _host;
    ViewPage* _page;
    std::unique_ptr<WebViewPage> _own;  // (the page of a WebView)
    NSTrackingArea* _tracking;
    // The pictures: the layer shows one, the next frame goes into another one (the window server can still read the
    // one it shows).
    std::vector<Surface> _surfaces;
    int _front;
    std::size_t _pixelWidth, _pixelHeight;
    CGFloat _pixelsPerPx;  // device pixels for each px of the display list
    std::uint64_t _frame;
    std::vector<FrameDamage> _history;  // the last frames
    std::vector<DisplayItem> _items;
    double _fullDrawMs, _copyMs;  // what the last full drawing and the last full copy took
    bool _checkDamage, _logDamage;
    std::uint64_t _fullFrames, _partFrames, _badFrames;
    double _drawMs;
    // Accessibility: the items of the last tree (an element keeps its item), and when it was made.
    NSMutableDictionary<NSNumber*, WebKitAccessibilityItem*>* _axItems;
    NSArray* _axChildren;
    NSString* _axTitle;
    double _axTime;
}

- (instancetype)initWithWebView:(WebView*)webView
{
    self = [super initWithFrame:NSMakeRect(0, 0, webView->width(), webView->height())];
    if (self) {
        _webView = webView;
        _own = std::make_unique<WebViewPage>(*webView);
        _page = _own.get();
        _host.view = self;
        _host.next = webView->host;
        webView->host = &_host;
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        _front = -1;
        _fullDrawMs = 1e9;
        _copyMs = 1;
        _checkDamage = std::getenv("WEBKIT_DAMAGE_CHECK") != nullptr;
        _logDamage = std::getenv("WEBKIT_DAMAGE_LOG") != nullptr;
    }
    return self;
}

- (instancetype)initWithPage:(ViewPage*)page width:(float)width height:(float)height
{
    self = [super initWithFrame:NSMakeRect(0, 0, width, height)];
    if (self) {
        _page = page;
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        _front = -1;
        _fullDrawMs = 1e9;
        _copyMs = 1;
    }
    return self;
}

- (ViewPage*)page { return _page; }

- (void)dropSurfaces
{
    for (Surface& s : _surfaces)
        if (s.surface)
            CFRelease(s.surface);
    _surfaces.clear();
    _history.clear();
    _front = -1;
}

- (void)dealloc
{
    [self dropSurfaces];
}

- (void)detach
{
    if (_webView && _webView->host == &_host)
        _webView->host = _host.next;
    _webView = nullptr;
    _page = nullptr;
    _own.reset();
}

- (BOOL)wantsUpdateLayer { return YES; }

/// A context that draws on the surface (locked) in the px of the display list.
- (CGContextRef)newContextFor:(IOSurfaceRef)surface
{
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), _pixelWidth, _pixelHeight, 8, IOSurfaceGetBytesPerRow(surface),
                                                 space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
    if (!context)
        return nullptr;
    CGContextTranslateCTM(context, 0, CGFloat(_pixelHeight));
    CGContextScaleCTM(context, _pixelsPerPx, -_pixelsPerPx);
    return context;
}

/// The surface for the next frame: one that the window server does not read.
- (int)backSurface
{
    for (int i = 0; i < int(_surfaces.size()); ++i)
        if (i != _front && !IOSurfaceIsInUse(_surfaces[std::size_t(i)].surface))
            return i;
    if (_surfaces.size() < 4) {
        IOSurfaceRef made = createSurface(_pixelWidth, _pixelHeight);
        if (!made)
            return -1;
        _surfaces.push_back(Surface{made, 0});
        return int(_surfaces.size()) - 1;
    }
    // All are in use: the one with the oldest frame.
    int oldest = -1;
    for (int i = 0; i < int(_surfaces.size()); ++i)
        if (i != _front && (oldest < 0 || _surfaces[std::size_t(i)].frame < _surfaces[std::size_t(oldest)].frame))
            oldest = i;
    return oldest;
}

/// The size of the surfaces for the bounds of the view; a new size drops them.
- (CGFloat)fitSurfacesWithZoom:(CGFloat)zoom
{
    const CGFloat backing = self.window ? self.window.backingScaleFactor : 1;
    const CGFloat pixelsPerPx = backing * zoom;
    const std::size_t width = std::size_t(std::max<CGFloat>(1, std::round(self.bounds.size.width * backing)));
    const std::size_t height = std::size_t(std::max<CGFloat>(1, std::round(self.bounds.size.height * backing)));
    if (width != _pixelWidth || height != _pixelHeight || pixelsPerPx != _pixelsPerPx) {
        [self dropSurfaces];
        _pixelWidth = width;
        _pixelHeight = height;
        _pixelsPerPx = pixelsPerPx;
    }
    return backing;
}

/// The picture of a page that another process draws: the pixels of its last frame, copied into a surface.
- (void)updateLayerFromPage
{
    const CGFloat backing = [self fitSurfacesWithZoom:1];
    const int back = [self backSurface];
    if (back < 0)
        return;
    Surface& to = _surfaces[std::size_t(back)];
    IOSurfaceLock(to.surface, 0, nullptr);
    auto* dst = static_cast<std::uint8_t*>(IOSurfaceGetBaseAddress(to.surface));
    const std::size_t stride = IOSurfaceGetBytesPerRow(to.surface);
    const bool drawn = _page->frame([&](const std::uint8_t* pixels, std::size_t pixelStride, std::size_t width, std::size_t height) {
        // (The frame can be of another size for a moment, while the page takes a new size: white around it.)
        const std::size_t w = std::min(width, _pixelWidth), h = std::min(height, _pixelHeight);
        for (std::size_t y = 0; y < _pixelHeight; ++y) {
            std::uint8_t* row = dst + y * stride;
            if (y < h)
                std::memcpy(row, pixels + y * pixelStride, w * 4);
            if (y >= h || w < _pixelWidth)
                std::memset(row + (y < h ? w * 4 : 0), 0xff, (_pixelWidth - (y < h ? w : 0)) * 4);
        }
    });
    if (!drawn)
        for (std::size_t y = 0; y < _pixelHeight; ++y)
            std::memset(dst + y * stride, 0xff, _pixelWidth * 4);
    IOSurfaceUnlock(to.surface, 0, nullptr);
    to.frame = ++_frame;
    _front = back;
    CALayer* layer = self.layer;
    layer.contentsGravity = kCAGravityTopLeft;
    layer.contentsScale = backing;
    layer.contents = (__bridge id)to.surface;
}

- (void)updateLayer
{
    if (!_webView) {
        if (_page)
            [self updateLayerFromPage];
        return;
    }
    const DisplayList& list = _webView->displayList();
    Damage damage = _webView->takeDamage();
    const CGFloat backing = [self fitSurfacesWithZoom:_webView->pageZoom()];
    const CGFloat pixelsPerPx = _pixelsPerPx;
    const int back = [self backSurface];
    if (back < 0)
        return;
    Surface& to = _surfaces[std::size_t(back)];
    const double start = milliseconds();
    const CGRect whole = CGRectMake(0, 0, CGFloat(_pixelWidth), CGFloat(_pixelHeight));
    // The damage in device pixels (rows from the top).
    FrameDamage now;
    now.frame = ++_frame;
    const long moveX = std::lround(damage.scrollX * pixelsPerPx), moveY = std::lround(damage.scrollY * pixelsPerPx);
    bool all = damage.all || _front < 0;
    if (!all) {
        for (const DamageRect& r : damage.rects) {
            const CGFloat l = std::floor(r.x * pixelsPerPx), t = std::floor(r.y * pixelsPerPx);
            const CGRect device = CGRectIntersection(whole, CGRectMake(l, t, std::ceil((r.x + r.w) * pixelsPerPx) - l, std::ceil((r.y + r.h) * pixelsPerPx) - t));
            if (!CGRectIsEmpty(device))
                now.rects.push_back(device);
        }
        now.moved = moveX != 0 || moveY != 0;
    }
    IOSurfaceLock(to.surface, 0, nullptr);
    if (!all) {
        // The surface gets the picture of the last frame, moved by the scroll. When it holds an older frame without a
        // move since then, only what those frames drew is missing.
        const Surface& from = _surfaces[std::size_t(_front)];
        bool copyAll = now.moved || to.frame == 0;
        std::vector<CGRect> missing;
        if (!copyAll)
            for (std::uint64_t f = to.frame + 1; f < now.frame && !copyAll; ++f) {
                const FrameDamage* found = nullptr;
                for (const FrameDamage& h : _history)
                    if (h.frame == f)
                        found = &h;
                if (!found || found->moved)
                    copyAll = true;
                else
                    missing.insert(missing.end(), found->rects.begin(), found->rects.end());
            }
        if (copyAll) {
            double area = 0;
            for (const CGRect& r : now.rects)
                area += r.size.width * r.size.height;
            const double part = area / (double(_pixelWidth) * double(_pixelHeight));
            // (A page that draws faster than the copy: draw all of it.)
            if (_fullDrawMs * (1 - part) < _copyMs)
                all = true;
        }
        if (!all) {
            IOSurfaceLock(from.surface, kIOSurfaceLockReadOnly, nullptr);
            const std::size_t stride = IOSurfaceGetBytesPerRow(to.surface), fromStride = IOSurfaceGetBytesPerRow(from.surface);
            auto* dst = static_cast<std::uint8_t*>(IOSurfaceGetBaseAddress(to.surface));
            const auto* src = static_cast<const std::uint8_t*>(IOSurfaceGetBaseAddress(from.surface));
            const auto copy = [&](long x0, long y0, long x1, long y1) {
                // The pixels [x0, x1) x [y0, y1) of the new picture, from where they were.
                x0 = std::max({x0, 0l, moveX}), x1 = std::min({x1, long(_pixelWidth), long(_pixelWidth) + moveX});
                y0 = std::max({y0, 0l, moveY}), y1 = std::min({y1, long(_pixelHeight), long(_pixelHeight) + moveY});
                if (x0 >= x1)
                    return;
                for (long y = y0; y < y1; ++y)
                    std::memcpy(dst + std::size_t(y) * stride + std::size_t(x0) * 4,
                                src + std::size_t(y - moveY) * fromStride + std::size_t(x0 - moveX) * 4, std::size_t(x1 - x0) * 4);
            };
            if (copyAll) {
                const double t0 = milliseconds();
                copy(0, 0, long(_pixelWidth), long(_pixelHeight));
                _copyMs = std::max(0.05, milliseconds() - t0);
            } else {
                for (const CGRect& r : missing)
                    copy(long(r.origin.x), long(r.origin.y), long(r.origin.x + r.size.width), long(r.origin.y + r.size.height));
            }
            IOSurfaceUnlock(from.surface, kIOSurfaceLockReadOnly, nullptr);
        }
    }
    if (all) {
        now.moved = true;
        now.rects.clear();
    }
    if (CGContextRef context = [self newContextFor:to.surface]) {
        if (all) {
            const double t0 = milliseconds();
            webkit::platform::drawDisplayList(context, list);
            CGContextFlush(context);
            _fullDrawMs = milliseconds() - t0;
            ++_fullFrames;
        } else {
            for (const CGRect& r : now.rects) {
                CGContextSaveGState(context);
                // (The clip is in whole device pixels: the edge of the part is not soft.)
                CGContextClipToRect(context, CGRectMake(r.origin.x / pixelsPerPx, r.origin.y / pixelsPerPx, r.size.width / pixelsPerPx,
                                                        r.size.height / pixelsPerPx));
                displayItemsIn(list, DamageRect{float(r.origin.x / pixelsPerPx), float(r.origin.y / pixelsPerPx), float(r.size.width / pixelsPerPx),
                                                float(r.size.height / pixelsPerPx)},
                               _items);
                webkit::platform::drawDisplayItems(context, list, _items);
                CGContextRestoreGState(context);
            }
            CGContextFlush(context);
            ++_partFrames;
        }
        CGContextRelease(context);
    }
    _drawMs += milliseconds() - start;
    if (_checkDamage && !all)
        [self checkSurface:to.surface against:list];
    IOSurfaceUnlock(to.surface, 0, nullptr);
    to.frame = now.frame;
    _front = back;
    _history.push_back(std::move(now));
    if (_history.size() > 8)
        _history.erase(_history.begin());
    CALayer* layer = self.layer;
    layer.contentsGravity = kCAGravityTopLeft;
    layer.contentsScale = backing;
    layer.contents = (__bridge id)to.surface;
    if (_logDamage && (_fullFrames + _partFrames) % 100 == 0) {
        std::fprintf(stderr, "webkit view: %llu frames drawn in full, %llu in part, %llu wrong; %.2f ms a frame (full drawing %.2f ms, copy %.2f ms)\n",
                     _fullFrames, _partFrames, _badFrames, _drawMs / 100, _fullDrawMs, _copyMs);
        _drawMs = 0;
    }
}

/// (A self-check, WEBKIT_DAMAGE_CHECK=1.) The picture that was drawn in part must be the picture of the whole list.
- (void)checkSurface:(IOSurfaceRef)surface against:(const DisplayList&)list
{
    IOSurfaceRef full = createSurface(_pixelWidth, _pixelHeight);
    if (!full)
        return;
    IOSurfaceLock(full, 0, nullptr);
    if (CGContextRef context = [self newContextFor:full]) {
        webkit::platform::drawDisplayList(context, list);
        CGContextFlush(context);
        CGContextRelease(context);
    }
    const auto* a = static_cast<const std::uint8_t*>(IOSurfaceGetBaseAddress(surface));
    const auto* b = static_cast<const std::uint8_t*>(IOSurfaceGetBaseAddress(full));
    const std::size_t stride = IOSurfaceGetBytesPerRow(surface), fullStride = IOSurfaceGetBytesPerRow(full);
    long wrong = 0, x0 = long(_pixelWidth), y0 = long(_pixelHeight), x1 = -1, y1 = -1;
    for (std::size_t y = 0; y < _pixelHeight; ++y)
        for (std::size_t x = 0; x < _pixelWidth; ++x) {
            const std::uint8_t* p = a + y * stride + x * 4;
            const std::uint8_t* q = b + y * fullStride + x * 4;
            // (A few pixels differ by one or two steps: a box at another scroll offset has other rounding.)
            if (std::abs(p[0] - q[0]) > 2 || std::abs(p[1] - q[1]) > 2 || std::abs(p[2] - q[2]) > 2) {
                ++wrong;
                x0 = std::min(x0, long(x)), y0 = std::min(y0, long(y)), x1 = std::max(x1, long(x)), y1 = std::max(y1, long(y));
            }
        }
    if (wrong) {
        ++_badFrames;
        std::fprintf(stderr, "webkit view: frame %llu drawn in part has %ld wrong pixels, in %g,%g..%g,%g px\n", _frame, wrong, x0 / _pixelsPerPx,
                     y0 / _pixelsPerPx, x1 / _pixelsPerPx, y1 / _pixelsPerPx);
    }
    IOSurfaceUnlock(full, 0, nullptr);
    CFRelease(full);
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }
- (BOOL)isOpaque { return YES; }

- (BOOL)becomeFirstResponder
{
    if (_page)
        _page->setFocused(true);
    return YES;
}

- (BOOL)resignFirstResponder
{
    if (_page)
        _page->setFocused(false);
    return YES;
}

- (void)setFrameSize:(NSSize)size
{
    [super setFrameSize:size];
    if (_page)
        _page->setFrame(float(size.width), float(size.height));
}

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    if (_page)
        _page->setDeviceScale(float(self.window ? self.window.backingScaleFactor : 1));
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    if (_page) {
        NSAppearanceName match = [self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
        _page->setPrefersDarkColorScheme([match isEqualToString:NSAppearanceNameDarkAqua]);
    }
}

- (void)viewDidMoveToWindow
{
    [super viewDidMoveToWindow];
    [self viewDidChangeBackingProperties];
    [self viewDidChangeEffectiveAppearance];
}

/// (The screen takes the layer's surface, updateLayer. This draws the view into another context: a print, a cache.)
- (void)drawRect:(NSRect)dirty
{
    CGContextRef context = NSGraphicsContext.currentContext.CGContext;
    if (!_webView) {
        CGContextSetRGBFillColor(context, 1, 1, 1, 1);
        CGContextFillRect(context, NSRectToCGRect(self.bounds));
        if (_page) {
            // The frame of the page of another process, as an image over the white.
            _page->frame([&](const std::uint8_t* pixels, std::size_t stride, std::size_t width, std::size_t height) {
                CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                CGDataProviderRef data = CGDataProviderCreateWithData(nullptr, pixels, stride * height, nullptr);
                CGImageRef image = CGImageCreate(width, height, 8, 32, stride, space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host,
                                                 data, nullptr, false, kCGRenderingIntentDefault);
                if (image) {
                    const CGFloat scale = self.window ? self.window.backingScaleFactor : 1;
                    CGContextSaveGState(context);
                    CGContextTranslateCTM(context, 0, CGFloat(height) / scale);
                    CGContextScaleCTM(context, 1, -1);  // (the view is flipped)
                    CGContextDrawImage(context, CGRectMake(0, 0, CGFloat(width) / scale, CGFloat(height) / scale), image);
                    CGContextRestoreGState(context);
                    CGImageRelease(image);
                }
                CGDataProviderRelease(data);
                CGColorSpaceRelease(space);
            });
        }
        return;
    }
    const DisplayList& list = _webView->displayList();
    CGContextSaveGState(context);
    const CGFloat zoom = _webView->pageZoom();
    CGContextScaleCTM(context, zoom, zoom);
    webkit::platform::drawDisplayList(context, list);
    CGContextRestoreGState(context);
}

- (void)updateTrackingAreas
{
    if (_tracking)
        [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                                     NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
    [super updateTrackingAreas];
}

// ------------------------------------------------------------------------------------------ accessibility ---

- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityGroupRole; }
- (NSString*)accessibilityRoleDescription { return @"web page"; }

/// The items of the page, then the subviews (a notice of the application over the page). The items are made again
/// when the last ones are older than 0.3 s (the page changes under them), or after viewAccessibilityChanged.
- (NSArray*)accessibilityChildren
{
    NSArray* subviews = [super accessibilityChildren];
    NSArray* items = [self accessibilityItems];
    return subviews.count ? [items arrayByAddingObjectsFromArray:subviews] : items;
}

- (void)accessibilityChanged
{
    _axChildren = nil;
    NSAccessibilityPostNotification(self, NSAccessibilityLayoutChangedNotification);
}

- (NSArray*)accessibilityItems
{
    const double now = CFAbsoluteTimeGetCurrent();
    if (_axChildren && now - _axTime < 0.3)
        return _axChildren;
    _axTime = now;
    NSMutableArray* children = [NSMutableArray array];
    NSMutableDictionary<NSNumber*, WebKitAccessibilityItem*>* items = [NSMutableDictionary dictionary];
    if (_page) {
        const AccessibilityNode tree = _page->accessibilityTree();
        _axTitle = [NSString stringWithUTF8String:tree.name.c_str()];
        for (const AccessibilityNode& n : tree.children) {
            WebKitAccessibilityItem* item = n.id ? _axItems[@(n.id)] : nil;
            if (!item) {
                item = [[WebKitAccessibilityItem alloc] init];
                item.owner = self;
                item.itemID = n.id;
            }
            if (n.id)
                items[@(n.id)] = item;
            NSString* name = [NSString stringWithUTF8String:n.name.c_str()] ?: @"";
            NSString* value = [NSString stringWithUTF8String:n.value.c_str()] ?: @"";
            item.viewRect = NSMakeRect(n.x, n.y, n.w, n.h);
            item.hasFocus = n.focused;
            item.accessibilityEnabled = !n.disabled;
            item.accessibilityLabel = name;
            item.accessibilityValue = nil;
            using R = AccessibilityNode::Role;
            switch (n.role) {
            case R::Heading:
                item.accessibilityRole = @"AXHeading";
                item.accessibilityValue = @(n.level);
                break;
            case R::Link: item.accessibilityRole = NSAccessibilityLinkRole; break;
            case R::Button: item.accessibilityRole = NSAccessibilityButtonRole; break;
            case R::TextField:
                item.accessibilityRole = NSAccessibilityTextFieldRole;
                item.accessibilityValue = value;
                break;
            case R::CheckBox:
            case R::RadioButton:
                item.accessibilityRole = n.role == R::CheckBox ? NSAccessibilityCheckBoxRole : NSAccessibilityRadioButtonRole;
                item.accessibilityValue = @(n.checked ? 1 : 0);
                break;
            case R::PopUpButton:
                item.accessibilityRole = NSAccessibilityPopUpButtonRole;
                item.accessibilityValue = value;
                break;
            case R::Image: item.accessibilityRole = NSAccessibilityImageRole; break;
            default:
                item.accessibilityRole = NSAccessibilityStaticTextRole;
                item.accessibilityValue = name;
                break;
            }
            [children addObject:item];
        }
    }
    _axItems = items;
    _axChildren = children;
    return children;
}

- (NSString*)accessibilityLabel
{
    [self accessibilityItems];
    return _axTitle;
}

- (id)accessibilityHitTest:(NSPoint)point
{
    for (WebKitAccessibilityItem* item in [self accessibilityChildren].reverseObjectEnumerator)
        if (NSPointInRect(point, item.accessibilityFrame))
            return item;
    return self;
}

- (id)accessibilityFocusedUIElement
{
    for (WebKitAccessibilityItem* item in [self accessibilityItems])
        if (item.hasFocus)
            return item;
    return self;
}

- (NSPoint)pointOf:(NSEvent*)event { return [self convertPoint:event.locationInWindow fromView:nil]; }

- (void)mouseMoved:(NSEvent*)event
{
    const NSPoint p = [self pointOf:event];
    if (_page)
        _page->mouseMove(float(p.x), float(p.y), modifiersOf(event));
}

- (void)mouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)rightMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }

- (void)mouseExited:(NSEvent*)event
{
    if (_page)
        _page->mouseExit();
}

- (void)press:(NSEvent*)event button:(MouseButton)button down:(BOOL)down
{
    if (!_page)
        return;
    if (down && self.window.firstResponder != self)
        [self.window makeFirstResponder:self];
    const NSPoint p = [self pointOf:event];
    if (down)
        _page->mouseDown(float(p.x), float(p.y), button, int(event.clickCount), modifiersOf(event));
    else
        _page->mouseUp(float(p.x), float(p.y), button, int(event.clickCount), modifiersOf(event));
}

- (void)mouseDown:(NSEvent*)event { [self press:event button:MouseButton::Left down:YES]; }
- (void)mouseUp:(NSEvent*)event { [self press:event button:MouseButton::Left down:NO]; }
- (void)rightMouseDown:(NSEvent*)event
{
    [self press:event button:MouseButton::Right down:YES];
    // The menu that the application gave the view (NSView.menu), if any.
    [super rightMouseDown:event];
}
- (void)rightMouseUp:(NSEvent*)event { [self press:event button:MouseButton::Right down:NO]; }
- (void)otherMouseDown:(NSEvent*)event { [self press:event button:MouseButton::Middle down:YES]; }
- (void)otherMouseUp:(NSEvent*)event { [self press:event button:MouseButton::Middle down:NO]; }

- (void)scrollWheel:(NSEvent*)event
{
    if (!_page)
        return;
    const NSPoint p = [self pointOf:event];
    CGFloat dx = -event.scrollingDeltaX, dy = -event.scrollingDeltaY;
    if (!event.hasPreciseScrollingDeltas) {
        dx *= 16;
        dy *= 16;
    }
    _page->scrollWheel(float(p.x), float(p.y), float(dx), float(dy), modifiersOf(event));
}

- (void)keyDown:(NSEvent*)event
{
    if (_page)
        _page->keyDown(keyInfo(event));
}

- (void)keyUp:(NSEvent*)event
{
    if (_page)
        _page->keyUp(keyInfo(event));
}

- (BOOL)performKeyEquivalent:(NSEvent*)event
{
    // Command keys go to the menu (copy:, paste:, ...), except where a page asks for them in a field.
    return [super performKeyEquivalent:event];
}

- (void)copy:(id)sender
{
    if (_page)
        _page->copy();
}

- (void)cut:(id)sender
{
    if (_page)
        _page->cut();
}

- (void)paste:(id)sender
{
    if (_page)
        _page->paste();
}

- (void)selectAll:(id)sender
{
    if (_page)
        _page->selectAll();
}

@end

namespace {

void ViewHost::setNeedsDisplay(WebView& v)
{
    [view setNeedsDisplay:YES];
    if (next)
        next->setNeedsDisplay(v);
}

void ViewHost::setCursor(WebView& v, CursorType cursor)
{
    showCursor(cursor);
    if (next)
        next->setCursor(v, cursor);
}

void ViewHost::setToolTip(WebView& v, const std::string& text)
{
    view.toolTip = text.empty() ? nil : [NSString stringWithUTF8String:text.c_str()];
    if (next)
        next->setToolTip(v, text);
}

}  // namespace

namespace webkit {

void* WebView::nativeView()
{
    if (!nativeView_) {
        WebKitView* view = [[WebKitView alloc] initWithWebView:this];
        nativeView_ = (__bridge_retained void*)view;
    }
    return nativeView_;
}

bool WebView::exportPDF(const std::string& path, float pageWidth, float pageHeight, float margin)
{
    const std::string data = exportPDFData(pageWidth, pageHeight, margin);
    if (data.empty())
        return false;
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file)
        return false;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    return std::fclose(file) == 0 && written;
}

std::string WebView::exportPDFData(float pageWidth, float pageHeight, float margin)
{
    const float viewW = width(), viewH = height(), sx = scrollX(), sy = scrollY(), zoom = pageZoom();
    const float cssW = viewW / zoom, boxW = pageWidth - 2 * margin, boxH = pageHeight - 2 * margin;
    if (boxW <= 0 || boxH <= 0 || cssW <= 0)
        return {};
    CFMutableDataRef bytes = CFDataCreateMutable(nullptr, 0);
    CGDataConsumerRef consumer = CGDataConsumerCreateWithCFData(bytes);
    const CGRect media = CGRectMake(0, 0, pageWidth, pageHeight);
    CGContextRef pdf = CGPDFContextCreate(consumer, &media, nullptr);
    CGDataConsumerRelease(consumer);
    if (!pdf) {
        CFRelease(bytes);
        return {};
    }
    // One display list for the whole page: the view as tall as its content (no scrolling; a fixed box shows once, at
    // the top). The page sees a resize, as in a print preview.
    const float cssH = std::max(contentHeight(), viewH / zoom);
    setFrame(viewW, cssH * zoom);
    const DisplayList& list = displayList();
    const float scale = std::min(1.f, boxW / cssW);  // (never larger than on the screen)
    const float pageCss = boxH / scale;              // the CSS px on one page
    const int pages = std::max(1, int(std::ceil(cssH / pageCss - 0.001f)));
    for (int p = 0; p < pages; ++p) {
        CGPDFContextBeginPage(pdf, nullptr);
        CGContextSaveGState(pdf);
        CGContextTranslateCTM(pdf, margin, pageHeight - margin);
        CGContextScaleCTM(pdf, scale, -scale);  // (CSS px with y down, as the view draws)
        CGContextClipToRect(pdf, CGRectMake(0, 0, cssW, pageCss));
        CGContextTranslateCTM(pdf, 0, -float(p) * pageCss);
        platform::drawDisplayList(pdf, list);
        CGContextRestoreGState(pdf);
        CGPDFContextEndPage(pdf);
    }
    CGPDFContextClose(pdf);
    CGContextRelease(pdf);
    setFrame(viewW, viewH);
    scrollTo(sx, sy);
    std::string out(reinterpret_cast<const char*>(CFDataGetBytePtr(bytes)), std::size_t(CFDataGetLength(bytes)));
    CFRelease(bytes);
    return out;
}

void* makeNativeView(ViewPage& page, float width, float height)
{
    WebKitView* view = [[WebKitView alloc] initWithPage:&page width:width height:height];
    return (__bridge_retained void*)view;
}

void releaseNativeView(void* view)
{
    if (!view)
        return;
    WebKitView* v = (__bridge_transfer WebKitView*)view;
    [v detach];
}

void viewNeedsDisplay(void* view) { [(__bridge WebKitView*)view setNeedsDisplay:YES]; }

void viewAccessibilityChanged(void* view) { [(__bridge WebKitView*)view accessibilityChanged]; }

void setViewCursor(void* view, CursorType cursor)
{
    (void)view;
    showCursor(cursor);
}

void setViewToolTip(void* view, const std::string& text)
{
    ((__bridge WebKitView*)view).toolTip = text.empty() ? nil : [NSString stringWithUTF8String:text.c_str()];
}

void WebView::releaseNativeView()
{
    if (!nativeView_)
        return;
    WebKitView* view = (__bridge_transfer WebKitView*)nativeView_;
    nativeView_ = nullptr;
    [view detach];
}

}  // namespace webkit
