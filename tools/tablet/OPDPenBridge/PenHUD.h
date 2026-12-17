// SPDX-License-Identifier: BSD-2-Clause-Patent
// Liquid Glass / Fluid Cloud floating pill HUD for OPPO Pencil 3 on OPD2515 macOS.
#import <Cocoa/Cocoa.h>

typedef NS_ENUM(NSInteger, OPDPenHUDState) {
    OPDPenHUDStateConnecting = 0,
    OPDPenHUDStateConnected  = 1,
    OPDPenHUDStateCharging   = 2,
    OPDPenHUDStateFull       = 3,
    OPDPenHUDStateDetached   = 4,
    OPDPenHUDStateLowBattery = 5,
};

@interface OPDPenHUD : NSObject
+ (instancetype)shared;
- (void)showState:(OPDPenHUDState)state
            title:(NSString *)title
         subtitle:(NSString *)subtitle
          battery:(NSInteger)batteryPct // -1 if unknown
         duration:(NSTimeInterval)duration; // 0 = stay until next update
- (void)hide;
@end
