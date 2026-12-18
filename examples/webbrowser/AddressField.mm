// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#import "AddressField.h"

#import <QuartzCore/QuartzCore.h>

#import "Browser.h"

// ---------------------------------------------------------------------------------------- suggestions ---

/// The rows of the list below the field. A row is a dictionary: title, detail (optional), symbol, and the text
/// to open (url).
@interface SuggestionRows : NSView
@property(nonatomic, copy) NSArray<NSDictionary*>* rows;
@property(nonatomic) NSInteger selected;  ///< -1: none
@property(nonatomic, copy) void (^choose)(NSDictionary* row);
@end

static const CGFloat kRowHeight = 30;
static const CGFloat kListPadding = 6;

@implementation SuggestionRows {
    NSTrackingArea* _tracking;
}

- (BOOL)isFlipped { return YES; }

- (void)setRows:(NSArray<NSDictionary*>*)rows
{
    _rows = [rows copy];
    self.needsDisplay = YES;
}

- (void)setSelected:(NSInteger)selected
{
    _selected = selected;
    self.needsDisplay = YES;
}

- (void)updateTrackingAreas
{
    if (_tracking)
        [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
    [super updateTrackingAreas];
}

- (NSInteger)rowAt:(NSEvent*)event
{
    const NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    const NSInteger row = NSInteger(std::floor((p.y - kListPadding) / kRowHeight));
    return row >= 0 && row < NSInteger(_rows.count) ? row : -1;
}

- (void)mouseMoved:(NSEvent*)event
{
    const NSInteger row = [self rowAt:event];
    if (row >= 0 && row != _selected)
        self.selected = row;
}

- (void)mouseDown:(NSEvent*)event
{
    const NSInteger row = [self rowAt:event];
    if (row >= 0 && _choose)
        _choose(_rows[NSUInteger(row)]);
}

- (void)drawRect:(NSRect)dirty
{
    for (NSUInteger i = 0; i < _rows.count; ++i) {
        NSDictionary* row = _rows[i];
        const NSRect r = NSMakeRect(kListPadding, kListPadding + CGFloat(i) * kRowHeight, NSWidth(self.bounds) - 2 * kListPadding, kRowHeight);
        const BOOL on = NSInteger(i) == _selected;
        if (on) {
            [NSColor.selectedContentBackgroundColor setFill];
            [[NSBezierPath bezierPathWithRoundedRect:r xRadius:7 yRadius:7] fill];
        }
        NSColor* primary = on ? NSColor.alternateSelectedControlTextColor : NSColor.labelColor;
        NSColor* secondary = on ? [NSColor.alternateSelectedControlTextColor colorWithAlphaComponent:0.75] : NSColor.secondaryLabelColor;
        NSImage* symbol = [NSImage imageWithSystemSymbolName:row[@"symbol"] accessibilityDescription:nil];
        symbol = [symbol imageWithSymbolConfiguration:[[NSImageSymbolConfiguration configurationWithPointSize:13 weight:NSFontWeightRegular]
                                                          configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:secondary]]];
        NSSize s = symbol.size;
        if (NSImage* icon = row[@"icon"]) {
            symbol = icon;
            s = NSMakeSize(16, 16);
        }
        [symbol drawInRect:NSMakeRect(NSMinX(r) + 10 + (16 - s.width) / 2, NSMidY(r) - s.height / 2, s.width, s.height)
                  fromRect:NSZeroRect
                 operation:NSCompositingOperationSourceOver
                  fraction:1
            respectFlipped:YES
                     hints:nil];
        NSMutableParagraphStyle* style = [[NSMutableParagraphStyle alloc] init];
        style.lineBreakMode = NSLineBreakByTruncatingTail;
        NSMutableAttributedString* text = [[NSMutableAttributedString alloc]
            initWithString:row[@"title"]
                attributes:@{NSFontAttributeName : [NSFont systemFontOfSize:13], NSForegroundColorAttributeName : primary}];
        if ([row[@"detail"] length])
            [text appendAttributedString:[[NSAttributedString alloc]
                                             initWithString:[@" — " stringByAppendingString:row[@"detail"]]
                                                 attributes:@{NSFontAttributeName : [NSFont systemFontOfSize:13], NSForegroundColorAttributeName : secondary}]];
        [text addAttribute:NSParagraphStyleAttributeName value:style range:NSMakeRange(0, text.length)];
        const CGFloat h = text.size.height;
        [text drawInRect:NSMakeRect(NSMinX(r) + 36, NSMidY(r) - h / 2, NSWidth(r) - 46, h)];
    }
}

@end

// --------------------------------------------------------------------------------------------- field ---

/// The text field: it gives its container the click that starts the editing.
@interface AddressTextField : NSTextField
@end

@implementation AddressTextField
- (BOOL)mouseDownCanMoveWindow { return NO; }
@end

@interface AddressField () <NSTextFieldDelegate>
@end

@implementation AddressField {
    AddressTextField* _text;
    NSImageView* _icon;
    NSButton* _reload;
    NSView* _barHost;
    CALayer* _bar;
    NSPanel* _panel;
    SuggestionRows* _rows;
    BOOL _deleting;
    NSString* _typed;  // what the user typed, without the completion
    BOOL _rowByKey;    // the selected row was chosen with the arrow keys
}

- (instancetype)initWithFrame:(NSRect)frame
{
    self = [super initWithFrame:frame];
    if (!self)
        return nil;
    _url = @"";

    _barHost = [[NSView alloc] initWithFrame:self.bounds];
    _barHost.wantsLayer = YES;
    _barHost.layer.masksToBounds = YES;
    _bar = [CALayer layer];
    _bar.anchorPoint = CGPointZero;
    _bar.opacity = 0;
    [_barHost.layer addSublayer:_bar];
    [self addSubview:_barHost];

    _icon = [[NSImageView alloc] initWithFrame:NSZeroRect];
    _icon.image = [NSImage imageWithSystemSymbolName:@"magnifyingglass" accessibilityDescription:nil];
    _icon.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:12 weight:NSFontWeightMedium];
    _icon.contentTintColor = NSColor.secondaryLabelColor;
    [self addSubview:_icon];

    _text = [[AddressTextField alloc] initWithFrame:NSZeroRect];
    _text.bordered = NO;
    _text.drawsBackground = NO;
    _text.focusRingType = NSFocusRingTypeNone;
    _text.font = [NSFont systemFontOfSize:13];
    _text.placeholderString = @"Search or enter website name";
    _text.lineBreakMode = NSLineBreakByTruncatingTail;
    _text.cell.scrollable = YES;
    _text.cell.usesSingleLineMode = YES;
    _text.delegate = self;
    // The field has its own completion: the system offers none (its suggestion window takes the Return key).
    _text.automaticTextCompletionEnabled = NO;
    _text.contentType = NSTextContentTypeURL;
    // Return also sends the action: it is the second way to "entered:" when the system does not ask the delegate.
    _text.target = self;
    _text.action = @selector(entered:);
    _text.cell.sendsActionOnEndEditing = NO;
    [self addSubview:_text];

    _reload = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"arrow.clockwise" accessibilityDescription:@"Reload"]
                                 target:self
                                 action:@selector(reloadOrStop:)];
    _reload.bordered = NO;
    _reload.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:12 weight:NSFontWeightMedium];
    _reload.contentTintColor = NSColor.secondaryLabelColor;
    _reload.toolTip = @"Reload this page";
    [self addSubview:_reload];

    [self showAtRest];
    return self;
}

- (NSSize)intrinsicContentSize { return NSMakeSize(NSViewNoIntrinsicMetric, 34); }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)editing { return _text.currentEditor != nil; }

- (void)layout
{
    [super layout];
    const NSRect b = self.bounds;
    const CGFloat side = 30;
    _barHost.frame = b;
    _barHost.layer.cornerRadius = NSHeight(b) / 2;
    _icon.frame = NSMakeRect(9, (NSHeight(b) - 16) / 2, 16, 16);
    _reload.frame = NSMakeRect(NSWidth(b) - side + 2, (NSHeight(b) - 20) / 2, 20, 20);
    const CGFloat h = std::ceil(_text.intrinsicContentSize.height);
    _text.frame = NSMakeRect(side, std::floor((NSHeight(b) - h) / 2), NSWidth(b) - 2 * side, h);
    [self layoutBar:NO];
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    self.needsDisplay = YES;
}

- (void)drawRect:(NSRect)dirty
{
    const NSRect b = self.bounds;
    const CGFloat radius = NSHeight(b) / 2;
    const bool dark = isDark(self.effectiveAppearance);
    NSBezierPath* capsule = [NSBezierPath bezierPathWithRoundedRect:b xRadius:radius yRadius:radius];
    if (self.editing) {
        [NSColor.textBackgroundColor setFill];
        [capsule fill];
        NSBezierPath* ring = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(b, 1.25, 1.25) xRadius:radius - 1.25 yRadius:radius - 1.25];
        ring.lineWidth = 2.5;
        [[NSColor.controlAccentColor colorWithAlphaComponent:0.7] setStroke];
        [ring stroke];
    } else {
        // From macOS 26 the toolbar puts the field on glass; before that, the field draws its own background.
        BOOL glass = NO;
        if (@available(macOS 26.0, *))
            glass = YES;
        if (_privateBrowsing)
            [[NSColor colorWithWhite:0 alpha:dark ? 0.45 : 0.55] setFill];
        else if (glass)
            [NSColor.clearColor setFill];
        else
            [[NSColor colorWithWhite:dark ? 1 : 0 alpha:dark ? 0.10 : 0.06] setFill];
        [capsule fill];
    }
}

// The whole field takes the click at rest, so that the click starts the editing with the address selected.
- (NSView*)hitTest:(NSPoint)point
{
    NSView* hit = [super hitTest:point];
    if (hit && !self.editing && hit != _reload)
        return self;
    return hit;
}

- (void)mouseDown:(NSEvent*)event { [self beginEditing]; }

- (void)resetCursorRects { [self addCursorRect:_text.frame cursor:NSCursor.IBeamCursor]; }

// ----------------------------------------------------------------------------------------- the states ---

- (NSColor*)restColor
{
    return _privateBrowsing && !isDark(self.effectiveAppearance) ? NSColor.whiteColor : NSColor.labelColor;
}

/// At rest: the site in the center.
- (void)showAtRest
{
    NSString* host = displayHost(_url);
    _text.alignment = NSTextAlignmentCenter;
    _text.textColor = [self restColor];
    const BOOL insecure = [_url hasPrefix:@"http:"];
    if (host.length && (insecure || _siteIcon)) {
        NSMutableAttributedString* s = [[NSMutableAttributedString alloc] init];
        if (_siteIcon) {
            // The icon of the site, 16 pt, on the line of the text.
            NSTextAttachment* icon = [[NSTextAttachment alloc] init];
            icon.image = _siteIcon;
            icon.bounds = NSMakeRect(0, std::round(_text.font.descender), 16, 16);
            [s appendAttributedString:[NSAttributedString attributedStringWithAttachment:icon]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"  " attributes:@{NSFontAttributeName : _text.font}]];
        }
        if (insecure)
            [s appendAttributedString:[[NSAttributedString alloc]
                                          initWithString:@"Not Secure — "
                                              attributes:@{NSForegroundColorAttributeName : NSColor.secondaryLabelColor, NSFontAttributeName : _text.font}]];
        [s appendAttributedString:[[NSAttributedString alloc] initWithString:host
                                                                  attributes:@{NSForegroundColorAttributeName : [self restColor], NSFontAttributeName : _text.font}]];
        NSMutableParagraphStyle* style = [[NSMutableParagraphStyle alloc] init];
        style.alignment = NSTextAlignmentCenter;
        style.lineBreakMode = NSLineBreakByTruncatingTail;
        [s addAttribute:NSParagraphStyleAttributeName value:style range:NSMakeRange(0, s.length)];
        _text.attributedStringValue = s;
    } else {
        _text.stringValue = host.length ? host : _url;
    }
    _icon.hidden = _url.length != 0;
    _reload.hidden = _url.length == 0;
    self.needsDisplay = YES;
}

- (void)beginEditing
{
    if (self.editing) {
        [_text selectText:nil];
        return;
    }
    _text.alignment = NSTextAlignmentLeft;
    _text.textColor = NSColor.labelColor;
    _text.stringValue = _url;
    _icon.hidden = NO;
    _reload.hidden = YES;
    _typed = nil;
    [self.window makeFirstResponder:_text];
    if (NSTextView* editor = (NSTextView*)_text.currentEditor; [editor isKindOfClass:NSTextView.class]) {
        editor.automaticTextCompletionEnabled = NO;
        editor.automaticSpellingCorrectionEnabled = NO;
        editor.continuousSpellCheckingEnabled = NO;
        editor.automaticTextReplacementEnabled = NO;
        if (@available(macOS 14.0, *))
            editor.inlinePredictionType = NSTextInputTraitTypeNo;
    }
    self.needsDisplay = YES;
}

- (void)setUrl:(NSString*)url
{
    url = url ?: @"";
    if ([_url isEqualToString:url])
        return;
    _url = [url copy];
    if (!self.editing)
        [self showAtRest];
}

- (void)setSiteIcon:(NSImage*)siteIcon
{
    if (_siteIcon == siteIcon)
        return;
    _siteIcon = siteIcon;
    if (!self.editing)
        [self showAtRest];
}

- (void)setPrivateBrowsing:(BOOL)privateBrowsing
{
    _privateBrowsing = privateBrowsing;
    if (!self.editing)
        [self showAtRest];
}

// ------------------------------------------------------------------------------------------- progress ---

- (void)layoutBar:(BOOL)animated
{
    [CATransaction begin];
    [CATransaction setDisableActions:!animated];
    _bar.backgroundColor = NSColor.controlAccentColor.CGColor;
    _bar.frame = CGRectMake(0, 0, NSWidth(self.bounds) * std::max(0.05, _progress), 2.5);
    [CATransaction commit];
}

- (void)setProgress:(double)progress
{
    const BOOL forward = progress >= _progress;
    _progress = progress;
    [self layoutBar:forward && _loading];
}

- (void)setLoading:(BOOL)loading
{
    if (_loading == loading)
        return;
    _loading = loading;
    _reload.image = [NSImage imageWithSystemSymbolName:loading ? @"xmark" : @"arrow.clockwise"
                              accessibilityDescription:loading ? @"Stop" : @"Reload"];
    _reload.toolTip = loading ? @"Stop loading this page" : @"Reload this page";
    if (loading) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        _bar.opacity = 1;
        [CATransaction commit];
        [self layoutBar:NO];
    } else {
        // The line runs to the end, then fades.
        [CATransaction begin];
        [CATransaction setAnimationDuration:0.2];
        _bar.frame = CGRectMake(0, 0, NSWidth(self.bounds), 2.5);
        [CATransaction commit];
        [CATransaction begin];
        [CATransaction setAnimationDuration:0.5];
        _bar.opacity = 0;
        [CATransaction commit];
    }
}

// -------------------------------------------------------------------------------------------- editing ---

- (void)entered:(id)sender
{
    NSString* text = _text.stringValue;
    // (A row that only the pointer is over does not count: Return takes what the field shows.)
    if (_rowByKey && _rows.selected >= 0 && _rows.selected < NSInteger(_rows.rows.count) && _panel.visible)
        text = _rows.rows[NSUInteger(_rows.selected)][@"url"];
    [self hideSuggestions];
    if ([text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet].length)
        [_delegate addressField:self didEnter:text];
}

- (void)reloadOrStop:(id)sender { [_delegate addressFieldReloadOrStop:self]; }

- (void)controlTextDidEndEditing:(NSNotification*)notification
{
    [self hideSuggestions];
    // On the next turn: the field does not take a new alignment while its editing ends.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self.editing)
            [self showAtRest];
    });
}

- (void)controlTextDidChange:(NSNotification*)notification
{
    NSTextView* editor = (NSTextView*)_text.currentEditor;
    if (!editor || editor.hasMarkedText)
        return;
    NSString* typed = [editor.string copy];
    _typed = typed;
    if (!_deleting && typed.length) {
        NSString* completion = [BrowserData.shared completionFor:typed];
        if (completion.length > typed.length) {
            editor.string = [typed stringByAppendingString:[completion substringFromIndex:typed.length]];
            editor.selectedRange = NSMakeRange(typed.length, completion.length - typed.length);
        }
    }
    _deleting = NO;
    [self showSuggestionsFor:typed];
}

- (BOOL)control:(NSControl*)control textView:(NSTextView*)textView doCommandBySelector:(SEL)selector
{
    if (selector == @selector(cancelOperation:)) {
        [self hideSuggestions];
        [_delegate addressFieldDidCancel:self];
        return YES;
    }
    // (not by the action of the field: it comes after the end of the editing, which puts the page's site back)
    if (selector == @selector(insertNewline:)) {
        [self entered:control];
        return YES;
    }
    if (selector == @selector(deleteBackward:) || selector == @selector(deleteForward:)) {
        _deleting = YES;
        return NO;
    }
    if ((selector == @selector(moveDown:) || selector == @selector(moveUp:)) && _panel.visible && _rows.rows.count) {
        const NSInteger n = NSInteger(_rows.rows.count);
        NSInteger row = _rows.selected + (selector == @selector(moveDown:) ? 1 : -1);
        row = row < -1 ? n - 1 : (row >= n ? -1 : row);
        _rows.selected = row;
        _rowByKey = row >= 0;
        NSString* shown = row < 0 ? (_typed ?: @"") : _rows.rows[NSUInteger(row)][@"url"];
        textView.string = shown;
        textView.selectedRange = NSMakeRange(shown.length, 0);
        return YES;
    }
    return NO;
}

- (void)showSuggestionsFor:(NSString*)typed
{
    NSString* query = [typed stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (!query.length) {
        [self hideSuggestions];
        return;
    }
    NSMutableArray<NSDictionary*>* rows = [NSMutableArray array];
    const BOOL address = [query rangeOfString:@" "].location == NSNotFound && [query rangeOfString:@"."].location != NSNotFound;
    NSDictionary* search = @{
        @"title" : query,
        @"detail" : [searchEngineName() stringByAppendingString:@" Search"],
        @"symbol" : @"magnifyingglass",
        @"url" : address ? [@"? " stringByAppendingString:query] : query
    };
    // A site first when the text is an address or starts one of the history; the search first for other text.
    const BOOL site = address || [BrowserData.shared completionFor:query] != nil;
    if (!site)
        [rows addObject:search];
    for (NSDictionary* match in [BrowserData.shared matchesFor:query limit:6]) {
        NSString* title = [match[@"title"] length] ? match[@"title"] : displayHost(match[@"url"]);
        NSMutableDictionary* row = [@{@"title" : title, @"detail" : displayHost(match[@"url"]) ?: @"", @"symbol" : @"globe", @"url" : match[@"url"]} mutableCopy];
        // The icon of the site, when the browser has it; else the globe.
        if (NSImage* icon = [Favicons cachedIconForHost:[NSURL URLWithString:match[@"url"]].host])
            row[@"icon"] = icon;
        [rows addObject:row];
    }
    if (site)
        [rows addObject:search];

    if (!_panel) {
        _panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 400, 100)
                                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered
                                                defer:YES];
        _panel.opaque = NO;
        _panel.backgroundColor = NSColor.clearColor;
        _panel.hasShadow = YES;
        _panel.releasedWhenClosed = NO;
        NSVisualEffectView* back = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 400, 100)];
        back.material = NSVisualEffectMaterialMenu;
        back.state = NSVisualEffectStateActive;
        back.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        back.wantsLayer = YES;
        back.layer.cornerRadius = 12;
        back.layer.masksToBounds = YES;
        _rows = [[SuggestionRows alloc] initWithFrame:back.bounds];
        _rows.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        __weak AddressField* weakSelf = self;
        _rows.choose = ^(NSDictionary* row) {
            AddressField* field = weakSelf;
            [field hideSuggestions];
            [field.delegate addressField:field didEnter:row[@"url"]];
        };
        [back addSubview:_rows];
        _panel.contentView = back;
    }
    _rows.rows = rows;
    _rows.selected = -1;
    _rowByKey = NO;
    const NSRect field = [self.window convertRectToScreen:[self convertRect:self.bounds toView:nil]];
    const CGFloat height = CGFloat(rows.count) * kRowHeight + 2 * kListPadding;
    [_panel setFrame:NSMakeRect(NSMinX(field), NSMinY(field) - 6 - height, NSWidth(field), height) display:YES];
    if (!_panel.visible) {
        [self.window addChildWindow:_panel ordered:NSWindowAbove];
        [_panel orderFront:nil];
    }
}

- (void)hideSuggestions
{
    if (!_panel.visible)
        return;
    [_panel.parentWindow removeChildWindow:_panel];
    [_panel orderOut:nil];
}

@end
