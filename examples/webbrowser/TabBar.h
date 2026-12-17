// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The tab bar below the toolbar: tabs of one width that fill the bar, each with the icon and the title of its page
// and a close button under the pointer. A drag moves a tab.

#import <Cocoa/Cocoa.h>

@protocol TabBarDelegate <NSObject>
- (void)tabBarSelect:(NSInteger)index;
- (void)tabBarClose:(NSInteger)index;
- (void)tabBarCloseOthers:(NSInteger)index;
- (void)tabBarMove:(NSInteger)from to:(NSInteger)to;
@end

@interface TabBarView : NSView
@property(nonatomic, weak) id<TabBarDelegate> delegate;
/// `icons` has NSNull for a tab without one.
- (void)setTitles:(NSArray<NSString*>*)titles icons:(NSArray*)icons selected:(NSInteger)selected;
@end
