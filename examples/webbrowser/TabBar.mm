// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#import "TabBar.h"

#import "Browser.h"

static const CGFloat kMargin = 8;
static const CGFloat kGap = 2;
static const CGFloat kTop = 1;
static const CGFloat kBottom = 6;

@implementation TabBarView {
    NSArray<NSString*>* _titles;
    NSArray* _icons;
    NSInteger _selected;
    NSInteger _hover;       // the tab under the pointer; -1: none
    BOOL _hoverClose;       // the pointer is over its close button
    NSInteger _pressed;     // the tab of the mouse press; -1: none
    BOOL _pressedClose;
    BOOL _dragging;
    CGFloat _pressX;
    NSTrackingArea* _tracking;
}

- (instancetype)initWithFrame:(NSRect)frame
{
    self = [super initWithFrame:frame];
    if (self) {
        _titles = @[];
        _icons = @[];
        _hover = _pressed = -1;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }

- (void)setTitles:(NSArray<NSString*>*)titles icons:(NSArray*)icons selected:(NSInteger)selected
{
    _titles = [titles copy];
    _icons = [icons copy];
    _selected = selected;
    if (_hover >= NSInteger(_titles.count))
        _hover = -1;
    self.needsDisplay = YES;
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    self.needsDisplay = YES;
}

// ------------------------------------------------------------------------------------------ geometry ---

- (NSRect)tabRect:(NSInteger)index
{
    const CGFloat n = CGFloat(std::max<NSUInteger>(1, _titles.count));
    const CGFloat width = (NSWidth(self.bounds) - 2 * kMargin - kGap * (n - 1)) / n;
    return NSMakeRect(kMargin + CGFloat(index) * (width + kGap), kTop, width, NSHeight(self.bounds) - kTop - kBottom);
}

- (NSRect)closeRect:(NSInteger)index
{
    const NSRect r = [self tabRect:index];
    return NSMakeRect(NSMinX(r) + 6, NSMidY(r) - 8, 16, 16);
}

- (NSInteger)tabAt:(NSPoint)p
{
    for (NSInteger i = 0; i < NSInteger(_titles.count); ++i)
        if (NSPointInRect(p, NSInsetRect([self tabRect:i], -kGap / 2, 0)))
            return i;
    return -1;
}

// ------------------------------------------------------------------------------------------- drawing ---

- (void)drawRect:(NSRect)dirty
{
    const bool dark = isDark(self.effectiveAppearance);
    const BOOL key = self.window.isKeyWindow || self.window.isMainWindow;
    NSColor* ink = dark ? NSColor.whiteColor : NSColor.blackColor;
    for (NSInteger i = 0; i < NSInteger(_titles.count); ++i) {
        const NSRect r = [self tabRect:i];
        const BOOL on = i == _selected;
        const BOOL hover = i == _hover;
        const CGFloat radius = NSHeight(r) / 2;
        if (on || hover) {
            [[ink colorWithAlphaComponent:on ? (dark ? 0.16 : 0.09) : (dark ? 0.07 : 0.04)] setFill];
            [[NSBezierPath bezierPathWithRoundedRect:r xRadius:radius yRadius:radius] fill];
        }
        // A line between two tabs at rest.
        if (i > 0 && !on && !hover && i - 1 != _selected && i - 1 != _hover) {
            [[ink colorWithAlphaComponent:0.12] setFill];
            NSRectFillUsingOperation(NSMakeRect(NSMinX(r) - kGap / 2 - 0.5, NSMidY(r) - 7, 1, 14), NSCompositingOperationSourceOver);
        }

        NSColor* color = on ? NSColor.labelColor : NSColor.secondaryLabelColor;
        if (!key)
            color = [color colorWithAlphaComponent:0.6];
        NSMutableParagraphStyle* style = [[NSMutableParagraphStyle alloc] init];
        style.lineBreakMode = NSLineBreakByTruncatingTail;
        NSDictionary* attributes = @{
            NSFontAttributeName : [NSFont systemFontOfSize:12 weight:on ? NSFontWeightMedium : NSFontWeightRegular],
            NSForegroundColorAttributeName : color,
            NSParagraphStyleAttributeName : style
        };
        NSString* title = _titles[NSUInteger(i)];
        NSImage* icon = [_icons[NSUInteger(i)] isKindOfClass:NSImage.class] ? _icons[NSUInteger(i)] : nil;
        const CGFloat iconWidth = icon ? 16 + 6 : 0;
        const CGFloat room = std::max<CGFloat>(0, NSWidth(r) - 2 * 28 - iconWidth);
        const NSSize size = [title sizeWithAttributes:attributes];
        const CGFloat textWidth = std::min(room, std::ceil(size.width));
        CGFloat x = std::floor(NSMidX(r) - (iconWidth + textWidth) / 2);
        if (icon) {
            [icon drawInRect:NSMakeRect(x, NSMidY(r) - 8, 16, 16)
                    fromRect:NSZeroRect
                   operation:NSCompositingOperationSourceOver
                    fraction:key ? 1 : 0.6
              respectFlipped:YES
                       hints:@{NSImageHintInterpolation : @(NSImageInterpolationHigh)}];
            x += iconWidth;
        }
        if (textWidth > 8)
            [title drawInRect:NSMakeRect(x, std::floor(NSMidY(r) - size.height / 2), textWidth, size.height) withAttributes:attributes];

        if (hover && _titles.count > 1) {
            const NSRect c = [self closeRect:i];
            if (_hoverClose) {
                [[ink colorWithAlphaComponent:0.14] setFill];
                [[NSBezierPath bezierPathWithRoundedRect:c xRadius:5 yRadius:5] fill];
            }
            NSImage* x = [NSImage imageWithSystemSymbolName:@"xmark" accessibilityDescription:@"Close Tab"];
            x = [x imageWithSymbolConfiguration:[[NSImageSymbolConfiguration configurationWithPointSize:9 weight:NSFontWeightBold]
                                                    configurationByApplyingConfiguration:[NSImageSymbolConfiguration
                                                                                             configurationWithHierarchicalColor:NSColor.secondaryLabelColor]]];
            const NSSize s = x.size;
            [x drawInRect:NSMakeRect(NSMidX(c) - s.width / 2, NSMidY(c) - s.height / 2, s.width, s.height)
                 fromRect:NSZeroRect
                operation:NSCompositingOperationSourceOver
                 fraction:1
           respectFlipped:YES
                    hints:nil];
        }
    }
}

// --------------------------------------------------------------------------------------------- mouse ---

- (void)updateTrackingAreas
{
    if (_tracking)
        [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways |
                                                     NSTrackingInVisibleRect
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
    [super updateTrackingAreas];
}

- (void)hoverAt:(NSEvent*)event
{
    const NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    const NSInteger hover = [self tabAt:p];
    const BOOL close = hover >= 0 && NSPointInRect(p, [self closeRect:hover]);
    if (hover != _hover || close != _hoverClose) {
        _hover = hover;
        _hoverClose = close;
        self.needsDisplay = YES;
    }
}

- (void)mouseMoved:(NSEvent*)event { [self hoverAt:event]; }
- (void)mouseEntered:(NSEvent*)event { [self hoverAt:event]; }

- (void)mouseExited:(NSEvent*)event
{
    _hover = -1;
    _hoverClose = NO;
    self.needsDisplay = YES;
}

- (void)mouseDown:(NSEvent*)event
{
    [self hoverAt:event];
    _pressed = _hover;
    _pressedClose = _hoverClose && _titles.count > 1;
    _dragging = NO;
    _pressX = [self convertPoint:event.locationInWindow fromView:nil].x;
    if (_pressed >= 0 && !_pressedClose)
        [_delegate tabBarSelect:_pressed];
}

- (void)mouseDragged:(NSEvent*)event
{
    if (_pressed < 0 || _pressedClose)
        return;
    const NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    if (!_dragging && std::abs(p.x - _pressX) < 6)
        return;
    _dragging = YES;
    const NSInteger over = [self tabAt:NSMakePoint(p.x, NSMidY(self.bounds))];
    if (over >= 0 && over != _pressed) {
        [_delegate tabBarMove:_pressed to:over];
        _pressed = _hover = over;
    }
}

- (void)mouseUp:(NSEvent*)event
{
    [self hoverAt:event];
    if (_pressedClose && _hoverClose && _hover == _pressed)
        [_delegate tabBarClose:_pressed];
    _pressed = -1;
    _dragging = NO;
}

- (void)otherMouseUp:(NSEvent*)event
{
    [self hoverAt:event];
    if (_hover >= 0)
        [_delegate tabBarClose:_hover];
}

- (NSMenu*)menuForEvent:(NSEvent*)event
{
    [self hoverAt:event];
    if (_hover < 0)
        return nil;
    NSMenu* menu = [[NSMenu alloc] init];
    NSMenuItem* close = [menu addItemWithTitle:@"Close Tab" action:@selector(menuClose:) keyEquivalent:@""];
    NSMenuItem* others = [menu addItemWithTitle:@"Close Other Tabs" action:@selector(menuCloseOthers:) keyEquivalent:@""];
    close.target = others.target = self;
    close.tag = others.tag = _hover;
    if (_titles.count < 2)
        others.action = nil;
    return menu;
}

- (void)menuClose:(NSMenuItem*)item { [_delegate tabBarClose:item.tag]; }
- (void)menuCloseOthers:(NSMenuItem*)item { [_delegate tabBarCloseOthers:item.tag]; }

@end
