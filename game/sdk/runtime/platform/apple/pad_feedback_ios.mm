// iOS: the DualSense's adaptive right trigger through Game Controller (no raw HID output there)
#import <GameController/GameController.h>

namespace platform {

// a weapon's click on every connected DualSense's right trigger, the effect AdaptiveTriggers sends on macOS
void DualSenseWeaponTrigger() {
    @autoreleasepool {
        for (GCController* c in GCController.controllers) {
            if (![c.physicalInputProfile isKindOfClass:GCDualSenseGamepad.class]) continue;
            GCDualSenseGamepad* pad = (GCDualSenseGamepad*)c.physicalInputProfile;
            [pad.rightTrigger setModeWeaponWithStartPosition:0.44f endPosition:0.67f resistiveStrength:0.6f];
        }
    }
}

}  // namespace platform
