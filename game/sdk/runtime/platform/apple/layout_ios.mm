// iOS: where the game's picture, the launcher and the on-screen controller go. Held upright (and on a foldable opened
// with its fold across), the picture has the top and the controller the screen below it; held sideways the picture has
// the whole screen and the controller lies over it.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

#include "app/app.h"
#include "platform/apple/app_apple.h"
#include "platform/apple/touch_ios.h"

@interface EtmRootView : UIView
@property(nonatomic, strong) EtmTouchView* touch;
@property(nonatomic, weak) UIView* launcher;  // the launcher's view while it is open
@property(nonatomic) CGRect game;             // the picture's rectangle, points
@end

@implementation EtmRootView {
    NSTimer* _timer;
}

- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.backgroundColor = UIColor.clearColor;
    self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _touch = [[EtmTouchView alloc] initWithFrame:CGRectZero];
    [self addSubview:_touch];
    __weak EtmRootView* weak = self;
    // controllers come and go and the launcher opens and closes without telling this view: a look four times a second
    _timer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer*) {
        EtmRootView* view = weak;
        if (!view) return;
        [view setNeedsLayout];
        [view refresh];
    }];
    return self;
}

- (void)dealloc {
    [_timer invalidate];
}

// only the controller takes touches; elsewhere they go to the views below (the launcher)
- (UIView*)hitTest:(CGPoint)point withEvent:(UIEvent*)event {
    UIView* hit = [super hitTest:point withEvent:event];
    return hit == self ? nil : hit;
}

- (BOOL)launcherOpen {
    return app::LauncherOverGame() || (self.launcher && self.launcher.superview);
}

- (void)refresh {
    [self.touch refreshWithLauncher:[self launcherOpen]];
}

// the fold of an open foldable held with it across the screen, CGRectNull for none
// (older SDKs lack the reserved-region API: portrait then always splits by the screen's shape)
- (CGRect)fold {
#if defined(__IPHONE_27_1) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_1
    if (@available(iOS 27.1, *)) {
        const CGFloat width = self.bounds.size.width;
        for (UIViewReservedRegion* r in [self reservedRegionsOfKind:UIViewReservedRegionKind.divisionRegionKind]) {
            if (r.active && r.frame.size.width >= 0.9 * width) return r.frame;
        }
    }
#endif
    return CGRectNull;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    const CGRect b = self.bounds;
    const UIEdgeInsets s = self.safeAreaInsets;
    const CGFloat w = b.size.width, h = b.size.height;
    CGRect game, panel;
    BOOL split = YES;
    const CGRect fold = [self fold];
    if (!CGRectIsNull(fold)) {
        game = CGRectMake(0, s.top, w, CGRectGetMinY(fold) - s.top);
        panel = CGRectMake(0, CGRectGetMaxY(fold), w, h - CGRectGetMaxY(fold) - s.bottom);
    } else if (h > w) {
        const CGFloat gh = std::min(w * 3 / 4, (h - s.top - s.bottom) / 2);
        game = CGRectMake(0, s.top, w, gh);
        panel = CGRectMake(0, s.top + gh, w, h - s.bottom - s.top - gh);
    } else {
        split = NO;
        game = b;
        panel = UIEdgeInsetsInsetRect(b, s);
    }
    self.game = game;
    self.touch.split = split;
    self.touch.frame = panel;
    if (UIView* l = self.launcher) l.frame = game;
    // the renderer's rectangle in the drawable's pixels
    CGFloat scale = self.traitCollection.displayScale;
    if (auto* layer = (__bridge CAMetalLayer*)app::NativeLayer()) scale = layer.contentsScale;
    app::apple::SetPresentRect({int32_t(std::lround(game.origin.x * scale)), int32_t(std::lround(game.origin.y * scale)),
                                uint32_t(std::lround(game.size.width * scale)),
                                uint32_t(std::lround(game.size.height * scale))});
    [self refresh];
}

@end

namespace {
EtmRootView* g_root = nil;
}

// right after the window: over the SDL view, filling it
void EtmInstallLayout(SDL_Window* window) {
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    UIWindow* host = (__bridge UIWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
    UIView* parent = host.rootViewController.view;
    if (!parent) return;
    g_root = [[EtmRootView alloc] initWithFrame:parent.bounds];
    [parent addSubview:g_root];
    [g_root layoutIfNeeded];
}

// the launcher's view over the picture's rectangle, under the controller
void EtmPlaceLauncherView(UIView* view) {
    if (!g_root) return;
    g_root.launcher = view;
    view.frame = g_root.game;
    [view.superview bringSubviewToFront:g_root];
    [g_root refresh];
}
