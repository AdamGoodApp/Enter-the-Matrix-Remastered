// iOS: an on-screen controller with the console pad's controls, merged into port 0 (input::SetTouchPad). Each touch
// belongs to the control it began on; the d-pad and the face buttons follow a rolling thumb.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#include "app/app.h"
#include "app/launcher_api.h"
#include "core/input.h"
#include "platform/apple/touch_ios.h"

namespace {

static app::launcher::RegisterRow g_row("Controls",
                                        app::launcher::Choice("Touch controls", &app::Get().touch_controls,
                                                              {"Auto", "Always", "Off"},
                                                              "On-screen controller. Auto hides it while a controller "
                                                              "is connected."));

// input::Pad's buttons and analog slots
enum : uint16_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kStart = 16, kBack = 32, kL3 = 64, kR3 = 128 };
enum { kA = 0, kB, kX, kY, kBlack, kWhite, kLt, kRt };

enum class Kind { Stick, Circle, Rect, Dpad, Face };

struct Control {
    Kind kind;
    const char* label;
    uint16_t bit = 0;   // buttons
    int analog = -1;    // analog slot
    bool menu = false;  // opens the launcher over the game
    CGPoint centre{};   // circles, sticks, d-pad, face diamond
    CGFloat radius = 0; // circles and sticks; the d-pad's arm length; the face buttons' own radius
    CGFloat arm = 0;    // the d-pad's arm width; the face buttons' distance from the diamond's centre
    CGRect rect{};      // rounded rects
};

enum Id { kLeftStick, kL3Button, kDpad, kFace, kRightStick, kR3Button, kLtButton, kWhiteButton, kBlackButton,
          kRtButton, kBackButton, kMenuButton, kStartButton, kControls };

// A below, B right, X left, Y above
constexpr std::array<CGPoint, 4> kFaceAt = {{{0, 1}, {1, 0}, {-1, 0}, {0, -1}}};
const char* const kFaceLabel[4] = {"A", "B", "X", "Y"};
const uint32_t kFaceColour[4] = {0x46F078, 0xF0463C, 0x3C8CF0, 0xF0C83C};

UIColor* Rgb(uint32_t c, CGFloat alpha = 1) {
    return [UIColor colorWithRed:((c >> 16) & 255) / 255.0 green:((c >> 8) & 255) / 255.0 blue:(c & 255) / 255.0
                           alpha:alpha];
}

CGFloat Dist(CGPoint a, CGPoint b) { return std::hypot(a.x - b.x, a.y - b.y); }

int16_t Axis(CGFloat v) { return int16_t(std::lround(std::clamp(v, CGFloat(-1), CGFloat(1)) * 32767)); }

}  // namespace

@implementation EtmTouchView {
    std::array<Control, kControls> _controls;
    std::vector<std::pair<UITouch*, int>> _owner;  // each touch with the control it began on
    std::array<CAShapeLayer*, kControls + 4> _shapes;  // the face buttons have their own four after the controls
    std::array<CALayer*, kControls + 4> _labels;
    CAShapeLayer* _knob[2];  // the sticks' thumbs
    input::Pad _pad;
    BOOL _shown;
    uint32_t _pressed;  // controls drawn filled, by Id; face buttons from bit kControls
}

- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.multipleTouchEnabled = YES;
    self.userInteractionEnabled = YES;
    _shown = NO;
    self.hidden = YES;
    for (size_t i = 0; i < _shapes.size(); i++) {
        _shapes[i] = [CAShapeLayer layer];
        _shapes[i].lineWidth = 2;
        _shapes[i].strokeColor = UIColor.whiteColor.CGColor;
        _shapes[i].fillColor = UIColor.clearColor.CGColor;
        [self.layer addSublayer:_shapes[i]];
        CATextLayer* t = [CATextLayer layer];
        t.alignmentMode = kCAAlignmentCenter;
        t.foregroundColor = UIColor.whiteColor.CGColor;
        t.contentsScale = UIScreen.mainScreen.scale;
        _labels[i] = t;
        [self.layer addSublayer:t];
    }
    for (int i = 0; i < 2; i++) {
        _knob[i] = [CAShapeLayer layer];
        _knob[i].fillColor = [UIColor colorWithWhite:1 alpha:0.45].CGColor;
        [self.layer addSublayer:_knob[i]];
    }
    return self;
}

// the control table: positions from the panel's edges in units of u
- (void)layoutSubviews {
    [super layoutSubviews];
    const CGRect b = self.bounds;
    const CGFloat u = std::min(b.size.height, b.size.width / 1.5);
    const CGFloat L = 0, R = b.size.width, T = 0, Bm = b.size.height, C = b.size.width / 2;
    auto circle = [&](Kind k, const char* label, CGFloat x, CGFloat y, CGFloat r) {
        Control c{k, label};
        c.centre = CGPointMake(x, y);
        c.radius = r;
        return c;
    };
    auto rect = [&](const char* label, CGFloat x, CGFloat y, CGFloat w, CGFloat h) {
        Control c{Kind::Rect, label};
        c.rect = CGRectMake(x, y, w, h);
        return c;
    };
    _controls[kLeftStick] = circle(Kind::Stick, "", L + 0.20 * u, Bm - 0.30 * u, 0.16 * u);
    _controls[kL3Button] = circle(Kind::Circle, "L3", L + 0.20 * u, Bm - 0.53 * u, 0.05 * u);
    _controls[kL3Button].bit = kL3;
    _controls[kDpad] = circle(Kind::Dpad, "", L + 0.50 * u, Bm - 0.17 * u, 0.13 * u);
    _controls[kDpad].arm = 0.085 * u;
    _controls[kFace] = circle(Kind::Face, "", R - 0.20 * u, Bm - 0.32 * u, 0.075 * u);
    _controls[kFace].arm = 0.11 * u;
    _controls[kRightStick] = circle(Kind::Stick, "", R - 0.50 * u, Bm - 0.17 * u, 0.13 * u);
    _controls[kR3Button] = circle(Kind::Circle, "R3", R - 0.50 * u, Bm - 0.39 * u, 0.05 * u);
    _controls[kR3Button].bit = kR3;
    _controls[kLtButton] = rect("LT", L + 0.03 * u, T + 0.04 * u, 0.24 * u, 0.12 * u);
    _controls[kLtButton].analog = kLt;
    _controls[kWhiteButton] = rect("WHT", L + 0.30 * u, T + 0.04 * u, 0.20 * u, 0.12 * u);
    _controls[kWhiteButton].analog = kWhite;
    _controls[kBlackButton] = rect("BLK", R - 0.50 * u, T + 0.04 * u, 0.20 * u, 0.12 * u);
    _controls[kBlackButton].analog = kBlack;
    _controls[kRtButton] = rect("RT", R - 0.27 * u, T + 0.04 * u, 0.24 * u, 0.12 * u);
    _controls[kRtButton].analog = kRt;
    _controls[kBackButton] = rect("BACK", C - 0.22 * u, T + 0.04 * u, 0.14 * u, 0.09 * u);
    _controls[kBackButton].bit = kBack;
    _controls[kMenuButton] = rect("\u2261", C - 0.07 * u, T + 0.04 * u, 0.14 * u, 0.09 * u);
    _controls[kMenuButton].menu = true;
    _controls[kStartButton] = rect("START", C + 0.08 * u, T + 0.04 * u, 0.14 * u, 0.09 * u);
    _controls[kStartButton].bit = kStart;
    [self drawControls:u];
}

- (void)setLabel:(size_t)i text:(const char*)text frame:(CGRect)f size:(CGFloat)size {
    CATextLayer* t = (CATextLayer*)_labels[i];
    t.string = [NSString stringWithUTF8String:text];
    t.fontSize = size;
    t.frame = CGRectMake(f.origin.x, CGRectGetMidY(f) - size * 0.62, f.size.width, size * 1.3);
}

- (void)drawControls:(CGFloat)u {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (size_t i = 0; i < kControls; i++) {
        const Control& c = _controls[i];
        UIBezierPath* p = nil;
        CGRect box = CGRectZero;
        switch (c.kind) {
            case Kind::Stick:
            case Kind::Circle:
                box = CGRectMake(c.centre.x - c.radius, c.centre.y - c.radius, 2 * c.radius, 2 * c.radius);
                p = [UIBezierPath bezierPathWithOvalInRect:box];
                break;
            case Kind::Rect:
                box = c.rect;
                p = [UIBezierPath bezierPathWithRoundedRect:box cornerRadius:box.size.height * 0.3];
                break;
            case Kind::Dpad: {
                const CGFloat w = c.arm / 2, l = c.radius;
                const CGPoint o = c.centre;
                p = [UIBezierPath bezierPath];
                const CGPoint pts[12] = {{o.x - w, o.y - l}, {o.x + w, o.y - l}, {o.x + w, o.y - w}, {o.x + l, o.y - w},
                                         {o.x + l, o.y + w}, {o.x + w, o.y + w}, {o.x + w, o.y + l}, {o.x - w, o.y + l},
                                         {o.x - w, o.y + w}, {o.x - l, o.y + w}, {o.x - l, o.y - w}, {o.x - w, o.y - w}};
                [p moveToPoint:pts[0]];
                for (int k = 1; k < 12; k++) [p addLineToPoint:pts[k]];
                [p closePath];
                break;
            }
            case Kind::Face:
                p = nil;  // its four buttons below
                break;
        }
        _shapes[i].path = p.CGPath;
        // the label inside its control: about 0.7 em a capital
        const CGFloat fit = box.size.width * 0.75 / (0.7 * std::max<size_t>(std::strlen(c.label), 1));
        [self setLabel:i text:c.label frame:box size:std::max(CGFloat(8), std::min(u * 0.045, fit))];
    }
    const Control& f = _controls[kFace];
    for (int k = 0; k < 4; k++) {
        const CGPoint at = CGPointMake(f.centre.x + kFaceAt[k].x * f.arm, f.centre.y + kFaceAt[k].y * f.arm);
        const CGRect box = CGRectMake(at.x - f.radius, at.y - f.radius, 2 * f.radius, 2 * f.radius);
        _shapes[kControls + k].path = [UIBezierPath bezierPathWithOvalInRect:box].CGPath;
        _shapes[kControls + k].strokeColor = Rgb(kFaceColour[k]).CGColor;
        [self setLabel:kControls + k text:kFaceLabel[k] frame:box size:std::max(CGFloat(10), u * 0.06)];
        ((CATextLayer*)_labels[kControls + k]).foregroundColor = Rgb(kFaceColour[k]).CGColor;
    }
    [CATransaction commit];
    [self drawState];
}

// the pressed controls filled, the thumbs where the sticks point
- (void)drawState {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    UIColor* pressed = [UIColor colorWithWhite:1 alpha:0.45];
    for (size_t i = 0; i < _shapes.size(); i++)
        _shapes[i].fillColor = (_pressed >> i) & 1 ? pressed.CGColor : UIColor.clearColor.CGColor;
    const int sticks[2] = {kLeftStick, kRightStick};
    const int16_t xs[2] = {_pad.lx, _pad.rx}, ys[2] = {_pad.ly, _pad.ry};
    for (int s = 0; s < 2; s++) {
        const Control& c = _controls[size_t(sticks[s])];
        const CGFloat r = c.radius * 0.45;
        const CGPoint at = CGPointMake(c.centre.x + xs[s] / 32767.0 * c.radius, c.centre.y - ys[s] / 32767.0 * c.radius);
        _knob[s].path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(at.x - r, at.y - r, 2 * r, 2 * r)].CGPath;
    }
    [CATransaction commit];
}

// the control a touch at p begins on, -1 for none
- (int)controlAt:(CGPoint)p {
    for (int i = 0; i < kControls; i++) {
        const Control& c = _controls[size_t(i)];
        switch (c.kind) {
            case Kind::Stick:
            case Kind::Circle:
                if (Dist(p, c.centre) <= c.radius * 1.25) return i;
                break;
            case Kind::Rect:
                if (CGRectContainsPoint(CGRectInset(c.rect, -c.rect.size.height * 0.15, -c.rect.size.height * 0.15), p))
                    return i;
                break;
            case Kind::Dpad:
                if (std::abs(p.x - c.centre.x) <= c.radius * 1.2 && std::abs(p.y - c.centre.y) <= c.radius * 1.2) return i;
                break;
            case Kind::Face:
                if (Dist(p, c.centre) <= c.arm + c.radius * 1.4) return i;
                break;
        }
    }
    return -1;
}

// every owned touch into one report
- (void)rebuild {
    input::Pad p;
    p.connected = true;
    uint32_t pressed = 0;
    for (const auto& [touch, id] : _owner) {
        const Control& c = _controls[size_t(id)];
        const CGPoint at = [touch locationInView:self];
        switch (c.kind) {
            case Kind::Stick: {
                CGFloat x = (at.x - c.centre.x) / c.radius, y = (c.centre.y - at.y) / c.radius;
                const CGFloat len = std::hypot(x, y);
                if (len > 1) {
                    x /= len;
                    y /= len;
                }
                (id == kLeftStick ? p.lx : p.rx) = Axis(x);
                (id == kLeftStick ? p.ly : p.ry) = Axis(y);
                break;
            }
            case Kind::Circle:
                if (Dist(at, c.centre) <= c.radius * 1.5) {
                    p.buttons |= c.bit;
                    pressed |= 1u << id;
                }
                break;
            case Kind::Rect: {
                const CGRect keep = CGRectInset(c.rect, -c.rect.size.width / 2, -c.rect.size.height / 2);
                if (!CGRectContainsPoint(keep, at)) break;
                pressed |= 1u << id;
                if (c.bit) p.buttons |= c.bit;
                if (c.analog >= 0) p.analog[c.analog] = 0xFF;
                break;
            }
            case Kind::Dpad: {
                const CGFloat dx = at.x - c.centre.x, dy = at.y - c.centre.y, t = c.arm / 2;
                if (std::hypot(dx, dy) > c.radius * 1.6) break;
                uint16_t d = 0;
                if (dy < -t) d |= kUp;
                if (dy > t) d |= kDown;
                if (dx < -t) d |= kLeft;
                if (dx > t) d |= kRight;
                p.buttons |= d;
                if (d) pressed |= 1u << id;
                break;
            }
            case Kind::Face: {
                int best = -1;
                CGFloat best_d = c.radius * 1.6;
                for (int k = 0; k < 4; k++) {
                    const CGPoint b = CGPointMake(c.centre.x + kFaceAt[size_t(k)].x * c.arm,
                                                  c.centre.y + kFaceAt[size_t(k)].y * c.arm);
                    const CGFloat d = Dist(at, b);
                    if (d < best_d) {
                        best_d = d;
                        best = k;
                    }
                }
                if (best >= 0) {
                    p.analog[best] = 0xFF;  // A B X Y are analog slots 0 to 3
                    pressed |= 1u << (kControls + best);
                }
                break;
            }
        }
    }
    _pad = p;
    _pressed = pressed;
    input::SetTouchPad(_pad, true);
    [self drawState];
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    for (UITouch* t in touches) {
        const int id = [self controlAt:[t locationInView:self]];
        if (id < 0) continue;
        if (_controls[size_t(id)].menu) {
            app::OpenLauncherOverGame();
            _pressed |= 1u << id;
            [self drawState];
            continue;
        }
        _owner.emplace_back(t, id);
    }
    [self rebuild];
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self rebuild];
}

- (void)endTouches:(NSSet<UITouch*>*)touches {
    for (UITouch* t in touches)
        std::erase_if(_owner, [&](const std::pair<UITouch*, int>& o) { return o.first == t; });
    [self rebuild];
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self endTouches:touches];
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self endTouches:touches];
}

- (void)refreshWithLauncher:(BOOL)launcher_open {
    const uint32_t setting = app::Get().touch_controls;
    BOOL show;
    if (self.split) {
        show = setting != 2;
    } else {
        show = !launcher_open && (setting == 1 || (setting == 0 && input::PhysicalPads() == 0));
    }
    self.alpha = self.split ? 1.0 : 0.35;
    self.backgroundColor = self.split ? UIColor.blackColor : UIColor.clearColor;
    if (show == _shown) return;
    _shown = show;
    self.hidden = !show;
    if (!show) {
        _owner.clear();
        _pad = {};
        _pressed = 0;
        [self drawState];
    }
    input::SetTouchPad(input::Pad{.connected = true}, show);
}

@end
