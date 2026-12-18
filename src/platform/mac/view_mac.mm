// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebKitView: the NSView of a WebView. It draws the view's display list with Core Graphics and gives the view the
// mouse, the wheel and the keys. Its own WebViewHost passes what it does not do itself to the host the application
// set before nativeView() (setNeedsDisplay, the cursor and the clipboard are the view's).

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

#include <string>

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
@property(nonatomic, assign) WebView* webView;
@end

@implementation WebKitView {
    ViewHost _host;
    NSTrackingArea* _tracking;
}

- (instancetype)initWithWebView:(WebView*)webView
{
    self = [super initWithFrame:NSMakeRect(0, 0, webView->width(), webView->height())];
    if (self) {
        _webView = webView;
        _host.view = self;
        _host.next = webView->host;
        webView->host = &_host;
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    }
    return self;
}

- (void)detach
{
    if (_webView && _webView->host == &_host)
        _webView->host = _host.next;
    _webView = nullptr;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }
- (BOOL)isOpaque { return YES; }

- (BOOL)becomeFirstResponder
{
    if (_webView)
        _webView->setFocused(true);
    return YES;
}

- (BOOL)resignFirstResponder
{
    if (_webView)
        _webView->setFocused(false);
    return YES;
}

- (void)setFrameSize:(NSSize)size
{
    [super setFrameSize:size];
    if (_webView)
        _webView->setFrame(float(size.width), float(size.height));
}

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    if (_webView)
        _webView->setDeviceScale(float(self.window ? self.window.backingScaleFactor : 1));
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    if (_webView) {
        NSAppearanceName match = [self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
        _webView->setPrefersDarkColorScheme([match isEqualToString:NSAppearanceNameDarkAqua]);
    }
}

- (void)viewDidMoveToWindow
{
    [super viewDidMoveToWindow];
    [self viewDidChangeBackingProperties];
    [self viewDidChangeEffectiveAppearance];
}

- (void)drawRect:(NSRect)dirty
{
    CGContextRef context = NSGraphicsContext.currentContext.CGContext;
    if (!_webView) {
        CGContextSetRGBFillColor(context, 1, 1, 1, 1);
        CGContextFillRect(context, NSRectToCGRect(self.bounds));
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

- (NSPoint)pointOf:(NSEvent*)event { return [self convertPoint:event.locationInWindow fromView:nil]; }

- (void)mouseMoved:(NSEvent*)event
{
    const NSPoint p = [self pointOf:event];
    if (_webView)
        _webView->mouseMove(float(p.x), float(p.y), modifiersOf(event));
}

- (void)mouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)rightMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }

- (void)mouseExited:(NSEvent*)event
{
    if (_webView)
        _webView->mouseExit();
}

- (void)press:(NSEvent*)event button:(MouseButton)button down:(BOOL)down
{
    if (!_webView)
        return;
    if (down && self.window.firstResponder != self)
        [self.window makeFirstResponder:self];
    const NSPoint p = [self pointOf:event];
    if (down)
        _webView->mouseDown(float(p.x), float(p.y), button, int(event.clickCount), modifiersOf(event));
    else
        _webView->mouseUp(float(p.x), float(p.y), button, int(event.clickCount), modifiersOf(event));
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
    if (!_webView)
        return;
    const NSPoint p = [self pointOf:event];
    CGFloat dx = -event.scrollingDeltaX, dy = -event.scrollingDeltaY;
    if (!event.hasPreciseScrollingDeltas) {
        dx *= 16;
        dy *= 16;
    }
    _webView->scrollWheel(float(p.x), float(p.y), float(dx), float(dy), modifiersOf(event));
}

- (void)keyDown:(NSEvent*)event
{
    if (_webView)
        _webView->keyDown(keyInfo(event));
}

- (void)keyUp:(NSEvent*)event
{
    if (_webView)
        _webView->keyUp(keyInfo(event));
}

- (BOOL)performKeyEquivalent:(NSEvent*)event
{
    // Command keys go to the menu (copy:, paste:, ...), except where a page asks for them in a field.
    return [super performKeyEquivalent:event];
}

- (void)copy:(id)sender
{
    if (_webView)
        _webView->copy();
}

- (void)cut:(id)sender
{
    if (_webView)
        _webView->cut();
}

- (void)paste:(id)sender
{
    if (_webView)
        _webView->paste();
}

- (void)selectAll:(id)sender
{
    if (_webView)
        _webView->selectAll();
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

void WebView::releaseNativeView()
{
    if (!nativeView_)
        return;
    WebKitView* view = (__bridge_transfer WebKitView*)nativeView_;
    nativeView_ = nullptr;
    [view detach];
}

}  // namespace webkit
