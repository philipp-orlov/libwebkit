// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The address field of the toolbar. At rest it shows the site of the page in its center; in use it holds the whole
// address, completes it from the history and lists the pages that match. A line at its bottom shows the progress.

#import <Cocoa/Cocoa.h>

@class AddressField;

@protocol AddressFieldDelegate <NSObject>
- (void)addressField:(AddressField*)field didEnter:(NSString*)text;
- (void)addressFieldDidCancel:(AddressField*)field;
- (void)addressFieldReloadOrStop:(AddressField*)field;
@end

@interface AddressField : NSView
@property(nonatomic, weak) id<AddressFieldDelegate> delegate;
@property(nonatomic, copy) NSString* url;  ///< the address of the page; empty for the start page
@property(nonatomic, strong) NSImage* siteIcon;  ///< the icon of the site, shown before the site at rest; nil: none
@property(nonatomic) BOOL loading;
@property(nonatomic) double progress;      ///< 0 to 1
@property(nonatomic) BOOL privateBrowsing;
@property(nonatomic, readonly) BOOL editing;
- (void)beginEditing;
@end
