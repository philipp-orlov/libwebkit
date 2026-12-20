// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native view of the engine for a page that another process draws (makeNativeView and ViewPage): its size and its
// input go to the page, and it shows the pixels of the page's last frame.

#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct FakePage final : ViewPage
{
    std::vector<std::string> log;
    std::vector<std::uint8_t> pixels;  // (BGRA)
    std::size_t width = 0, height = 0;
    std::string linkName = "A link";

    void add(const std::string& line) { log.push_back(line); }
    void setFrame(float w, float h) override { add("frame " + std::to_string(int(w)) + "x" + std::to_string(int(h))); }
    void setDeviceScale(float scale) override { add("scale " + std::to_string(int(scale))); }
    void setPrefersDarkColorScheme(bool dark) override { add(dark ? "dark" : "light"); }
    void setFocused(bool focused) override { add(focused ? "focus" : "blur"); }
    void mouseMove(float x, float y, int) override { add("move " + std::to_string(int(x)) + "," + std::to_string(int(y))); }
    void mouseDown(float x, float y, MouseButton button, int clicks, int) override
    {
        add("down " + std::to_string(int(x)) + "," + std::to_string(int(y)) + " " + std::to_string(int(button)) + " " + std::to_string(clicks));
    }
    void mouseUp(float x, float y, MouseButton, int, int) override { add("up " + std::to_string(int(x)) + "," + std::to_string(int(y))); }
    void mouseExit() override { add("exit"); }
    void scrollWheel(float, float, float dx, float dy, int) override { add("wheel " + std::to_string(int(dx)) + "," + std::to_string(int(dy))); }
    void keyDown(const KeyEventInfo& key) override { add("key " + key.key + " " + key.text); }
    void keyUp(const KeyEventInfo& key) override { add("keyup " + key.key); }
    void copy() override { add("copy"); }
    void cut() override { add("cut"); }
    void paste() override { add("paste"); }
    void selectAll() override { add("selectAll"); }
    AccessibilityNode accessibilityTree() override
    {
        AccessibilityNode page;
        page.role = AccessibilityNode::Role::Page;
        page.name = "Remote page";
        AccessibilityNode link;
        link.role = AccessibilityNode::Role::Link;
        link.name = linkName;
        link.id = 7;
        link.w = link.h = 10;
        page.children.push_back(link);
        return page;
    }
    bool accessibilityPress(std::uint64_t id) override
    {
        add("press " + std::to_string(id));
        return true;
    }
    bool accessibilityFocus(std::uint64_t id) override { return false; }
    bool frame(const std::function<void(const std::uint8_t*, std::size_t, std::size_t, std::size_t)>& copy) override
    {
        if (pixels.empty())
            return false;
        add("frame copied");
        copy(pixels.data(), width * 4, width, height);
        return true;
    }
    bool has(const std::string& line) const { return std::find(log.begin(), log.end(), line) != log.end(); }
};

NSEvent* mouse(NSEventType type, NSWindow* window, NSPoint at, NSInteger clicks = 1)
{
    return [NSEvent mouseEventWithType:type location:at modifierFlags:0 timestamp:0 windowNumber:window.windowNumber context:nil
                           eventNumber:0 clickCount:clicks pressure:1];
}

NSEvent* key(NSEventType type, NSWindow* window, NSString* text, unsigned short code)
{
    return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:window.windowNumber context:nil
                          characters:text charactersIgnoringModifiers:text isARepeat:NO keyCode:code];
}

}  // namespace

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        FakePage page;
        NSView* view = (__bridge NSView*)makeNativeView(page, 200, 100);
        CHECK(view != nil);
        CHECK(view.frame.size.width == 200 && view.frame.size.height == 100);
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100) styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.contentView = view;
        CHECK(page.has("frame 200x100"));
        CHECK(page.has("scale " + std::to_string(int(window.backingScaleFactor))));
        CHECK(page.has("light") || page.has("dark"));
        [view setFrameSize:NSMakeSize(300, 150)];
        CHECK(page.has("frame 300x150"));
        [view setFrameSize:NSMakeSize(200, 100)];

        // The input, in the coordinates of the view (y down).
        [view mouseMoved:mouse(NSEventTypeMouseMoved, window, NSMakePoint(10, 90))];
        CHECK(page.has("move 10,10"));
        [view mouseDown:mouse(NSEventTypeLeftMouseDown, window, NSMakePoint(20, 70), 2)];
        [view mouseUp:mouse(NSEventTypeLeftMouseUp, window, NSMakePoint(20, 70), 2)];
        CHECK(page.has("down 20,30 0 2") && page.has("up 20,30"));
        CHECK(page.has("focus"));  // (a click gives the view the focus)
        [view keyDown:key(NSEventTypeKeyDown, window, @"a", 0)];
        [view keyUp:key(NSEventTypeKeyUp, window, @"a", 0)];
        CHECK(page.has("key a a") && page.has("keyup a"));
        [view mouseExited:mouse(NSEventTypeMouseMoved, window, NSMakePoint(0, 0))];  // (the view does not read it)
        CHECK(page.has("exit"));
        [(id)view copy:nil];
        [(id)view paste:nil];
        [(id)view selectAll:nil];
        CHECK(page.has("copy") && page.has("paste") && page.has("selectAll"));

        // Accessibility: the items of the page's tree, and the press of one.
        NSArray* children = view.accessibilityChildren;
        CHECK(children.count == 1);
        CHECK([view.accessibilityLabel isEqualToString:@"Remote page"]);
        if (children.count == 1) {
            CHECK([[children[0] accessibilityLabel] isEqualToString:@"A link"]);
            CHECK([children[0] accessibilityPerformPress]);
            CHECK(page.has("press 7"));
        }
        // A new tree: the view keeps its items for 0.3 s; viewAccessibilityChanged drops them at once.
        page.linkName = "Another link";
        CHECK([[view.accessibilityChildren.firstObject accessibilityLabel] isEqualToString:@"A link"]);
        viewAccessibilityChanged((__bridge void*)view);
        CHECK([[view.accessibilityChildren.firstObject accessibilityLabel] isEqualToString:@"Another link"]);
        // A subview (the notices of Motor over a page) comes after the items of the page.
        NSButton* button = [NSButton buttonWithTitle:@"Reload" target:nil action:nil];
        [view addSubview:button];
        viewAccessibilityChanged((__bridge void*)view);
        children = view.accessibilityChildren;
        // (AppKit gives the cell of the button as its accessibility element.)
        CHECK(children.count == 2 && [[children.lastObject accessibilityTitle] isEqualToString:@"Reload"]);
        [button removeFromSuperview];
        viewAccessibilityChanged((__bridge void*)view);
        CHECK(view.accessibilityChildren.count == 1);

        // The picture: no frame yet, then the pixels of the page's frame.
        [view updateLayer];
        CHECK(!page.has("frame copied"));
        const std::size_t scale = std::size_t(window.backingScaleFactor);
        page.width = 200 * scale;
        page.height = 100 * scale;
        page.pixels.assign(page.width * page.height * 4, 0);
        for (std::size_t i = 0; i < page.pixels.size(); i += 4) {
            page.pixels[i] = 0x10;      // B
            page.pixels[i + 1] = 0x80;  // G
            page.pixels[i + 2] = 0xf0;  // R
            page.pixels[i + 3] = 0xff;  // A
        }
        page.pixels[(page.width * 3 + 5) * 4] = 0x55;  // (one other pixel: row 3, column 5)
        view.needsDisplay = NO;
        viewNeedsDisplay((__bridge void*)view);
        CHECK(view.needsDisplay);
        [view updateLayer];
        CHECK(page.has("frame copied"));
        id contents = view.layer.contents;
        CHECK(contents != nil && CFGetTypeID((__bridge CFTypeRef)contents) == IOSurfaceGetTypeID());
        if (contents && CFGetTypeID((__bridge CFTypeRef)contents) == IOSurfaceGetTypeID()) {
            IOSurfaceRef surface = (__bridge IOSurfaceRef)contents;
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
            const auto* p = static_cast<const std::uint8_t*>(IOSurfaceGetBaseAddress(surface));
            const std::size_t stride = IOSurfaceGetBytesPerRow(surface);
            CHECK(IOSurfaceGetWidth(surface) == page.width && IOSurfaceGetHeight(surface) == page.height);
            CHECK(p[0] == 0x10 && p[1] == 0x80 && p[2] == 0xf0 && p[3] == 0xff);
            CHECK(p[3 * stride + 5 * 4] == 0x55 && p[3 * stride + 6 * 4] == 0x10);
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        }

        // The cursor and the tool tip.
        setViewToolTip((__bridge void*)view, "tip");
        CHECK([view.toolTip isEqualToString:@"tip"]);
        setViewToolTip((__bridge void*)view, "");
        CHECK(view.toolTip == nil);
        setViewCursor((__bridge void*)view, CursorType::Pointer);

        // After the release, the view sends nothing more.
        window.contentView = nil;
        const std::size_t before = page.log.size();
        releaseNativeView((__bridge void*)view);
        [view setFrameSize:NSMakeSize(10, 10)];
        [view mouseMoved:mouse(NSEventTypeMouseMoved, window, NSMakePoint(1, 1))];
        [view updateLayer];
        CHECK(page.log.size() == before);
        [window close];
    }
    return check::finish("view");
}
