#pragma once
// iOS: the on-screen controller (touch_controls_ios.mm), placed by the layout (layout_ios.mm)
#import <UIKit/UIKit.h>

@interface EtmTouchView : UIView
// split: the controller has the screen below the picture to itself (opaque); else it lies over the picture
@property(nonatomic) BOOL split;
// shown per the touch_controls setting, the connected controllers and the launcher; it feeds input::SetTouchPad
- (void)refreshWithLauncher:(BOOL)launcher_open;
@end
