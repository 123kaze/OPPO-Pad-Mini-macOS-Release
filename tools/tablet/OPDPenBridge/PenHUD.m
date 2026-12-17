// SPDX-License-Identifier: BSD-2-Clause-Patent
// Liquid Glass / Fluid Cloud floating pill HUD for OPPO Pencil 3 on OPD2515 macOS.
#import "PenHUD.h"
#import <QuartzCore/QuartzCore.h>

static const CGFloat kPillHeight = 52.0;
static const CGFloat kPillTopGap = 14.0;

@interface OPDPenBatteryRingView : NSView
@property (nonatomic, assign) NSInteger batteryPct;
@property (nonatomic, assign) BOOL charging;
@property (nonatomic, assign) BOOL full;
@property (nonatomic, assign) BOOL connecting;
@property (nonatomic, strong) CAShapeLayer *trackLayer;
@property (nonatomic, strong) CAShapeLayer *progressLayer;
@property (nonatomic, strong) NSTextField *pctLabel;
@property (nonatomic, strong) NSImageView *boltView;
@end

@implementation OPDPenBatteryRingView
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    self.wantsLayer = YES;
    self.batteryPct = -1;

    CGFloat s = MIN(frame.size.width, frame.size.height);
    CGFloat r = (s - 6.0) * 0.5;
    CGPoint c = CGPointMake(frame.size.width * 0.5, frame.size.height * 0.5);
    CGMutablePathRef path = CGPathCreateMutable();
    // Start at 12 o'clock (pi/2) going clockwise (in macOS unflipped coords: clockwise=true)
    CGPathAddArc(path, NULL, c.x, c.y, r, M_PI_2, M_PI_2 - 2.0 * M_PI, true);

    self.trackLayer = [CAShapeLayer layer];
    self.trackLayer.path = path;
    self.trackLayer.fillColor = [NSColor clearColor].CGColor;
    self.trackLayer.strokeColor = [[NSColor whiteColor] colorWithAlphaComponent:0.18].CGColor;
    self.trackLayer.lineWidth = 3.2;
    [self.layer addSublayer:self.trackLayer];

    self.progressLayer = [CAShapeLayer layer];
    self.progressLayer.path = path;
    self.progressLayer.fillColor = [NSColor clearColor].CGColor;
    self.progressLayer.strokeColor = [NSColor colorWithSRGBRed:0.20 green:0.84 blue:0.39 alpha:1.0].CGColor;
    self.progressLayer.lineWidth = 3.2;
    self.progressLayer.lineCap = kCALineCapRound;
    self.progressLayer.strokeStart = 0.0;
    self.progressLayer.strokeEnd = 0.0;
    [self.layer addSublayer:self.progressLayer];
    CGPathRelease(path);

    self.pctLabel = [NSTextField labelWithString:@"--"];
    self.pctLabel.font = [NSFont monospacedDigitSystemFontOfSize:11.0 weight:NSFontWeightBold];
    self.pctLabel.textColor = [NSColor whiteColor];
    self.pctLabel.alignment = NSTextAlignmentCenter;
    self.pctLabel.frame = NSMakeRect(0, (s - 14.0) * 0.5, s, 14.0);
    [self addSubview:self.pctLabel];

    if (@available(macOS 11.0, *)) {
        NSImage *bolt = [NSImage imageWithSystemSymbolName:@"bolt.fill" accessibilityDescription:nil];
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:9.0 weight:NSFontWeightBold];
        self.boltView = [NSImageView imageViewWithImage:[bolt imageWithSymbolConfiguration:cfg]];
        self.boltView.contentTintColor = [NSColor colorWithSRGBRed:0.25 green:0.90 blue:0.44 alpha:1.0];
        self.boltView.frame = NSMakeRect((s - 10.0) * 0.5, 4.0, 10.0, 10.0);
        self.boltView.hidden = YES;
        [self addSubview:self.boltView];
    }
    return self;
}

- (void)updateAppearance {
    [self.progressLayer removeAnimationForKey:@"spin"];
    NSColor *ringColor = [NSColor colorWithSRGBRed:0.20 green:0.84 blue:0.39 alpha:1.0]; // green
    if (self.connecting) {
        ringColor = [NSColor colorWithSRGBRed:0.24 green:0.62 blue:1.0 alpha:1.0]; // blue
        self.progressLayer.strokeColor = ringColor.CGColor;
        self.progressLayer.strokeStart = 0.0;
        self.progressLayer.strokeEnd = 0.28;
        self.pctLabel.stringValue = @"";
        self.boltView.hidden = YES;
        CABasicAnimation *spin = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
        spin.fromValue = @(0);
        spin.toValue = @(-2.0 * M_PI);
        spin.duration = 1.0;
        spin.repeatCount = HUGE_VALF;
        self.progressLayer.anchorPoint = CGPointMake(0.5, 0.5);
        self.progressLayer.position = CGPointMake(self.bounds.size.width * 0.5, self.bounds.size.height * 0.5);
        self.progressLayer.bounds = self.bounds;
        [self.progressLayer addAnimation:spin forKey:@"spin"];
        return;
    }
    if (self.batteryPct >= 0 && self.batteryPct <= 10 && !self.charging) {
        ringColor = [NSColor colorWithSRGBRed:1.0 green:0.27 blue:0.23 alpha:1.0];
    } else if (self.batteryPct >= 0 && self.batteryPct <= 20 && !self.charging) {
        ringColor = [NSColor colorWithSRGBRed:1.0 green:0.62 blue:0.04 alpha:1.0];
    }
    self.progressLayer.strokeColor = ringColor.CGColor;
    CGFloat frac = (self.batteryPct < 0) ? 0.0 : MIN(1.0, MAX(0.0, self.batteryPct / 100.0));
    [CATransaction begin];
    [CATransaction setAnimationDuration:0.35];
    self.progressLayer.strokeEnd = frac;
    [CATransaction commit];

    self.pctLabel.stringValue = (self.batteryPct < 0) ? @"--" : [NSString stringWithFormat:@"%ld", (long)self.batteryPct];
    self.pctLabel.textColor = (self.batteryPct >= 0 && self.batteryPct <= 15 && !self.charging) ? ringColor : [NSColor whiteColor];
    CGFloat s = self.bounds.size.height;
    if (self.charging && !self.full) {
        self.pctLabel.frame = NSMakeRect(0, (s - 12.0) * 0.5 + 3.5, s, 13.0);
        self.pctLabel.font = [NSFont monospacedDigitSystemFontOfSize:9.5 weight:NSFontWeightBold];
        self.boltView.hidden = NO;
    } else {
        self.pctLabel.frame = NSMakeRect(0, (s - 14.0) * 0.5, s, 14.0);
        self.pctLabel.font = [NSFont monospacedDigitSystemFontOfSize:11.0 weight:NSFontWeightBold];
        self.boltView.hidden = YES;
    }
}
@end

@interface OPDPenHUD ()
@property (nonatomic, strong) NSPanel *panel;
@property (nonatomic, strong) NSVisualEffectView *pillView;
@property (nonatomic, strong) NSView *iconBg;
@property (nonatomic, strong) NSImageView *iconView;
@property (nonatomic, strong) NSTextField *titleLabel;
@property (nonatomic, strong) NSTextField *subtitleLabel;
@property (nonatomic, strong) OPDPenBatteryRingView *ringView;
@property (nonatomic, strong) NSTimer *hideTimer;
@property (nonatomic, assign) BOOL visible;
@end

@implementation OPDPenHUD
+ (instancetype)shared {
    static OPDPenHUD *inst;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ inst = [OPDPenHUD new]; });
    return inst;
}

- (void)ensurePanel {
    if (self.panel) return;
    NSRect frame = NSMakeRect(0, 0, 260, kPillHeight);
    self.panel = [[NSPanel alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    self.panel.opaque = NO;
    self.panel.backgroundColor = [NSColor clearColor];
    self.panel.hasShadow = YES;
    self.panel.ignoresMouseEvents = YES;
    self.panel.level = NSStatusWindowLevel + 2;
    self.panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary |
                                    NSWindowCollectionBehaviorStationary |
                                    NSWindowCollectionBehaviorIgnoresCycle;
    self.panel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];

    NSView *root = [[NSView alloc] initWithFrame:frame];
    root.wantsLayer = YES;
    self.panel.contentView = root;

    self.pillView = [[NSVisualEffectView alloc] initWithFrame:frame];
    self.pillView.material = NSVisualEffectMaterialHUDWindow;
    self.pillView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    self.pillView.state = NSVisualEffectStateActive;
    self.pillView.wantsLayer = YES;
    self.pillView.layer.cornerRadius = kPillHeight * 0.5;
    self.pillView.layer.masksToBounds = YES;
    self.pillView.layer.borderWidth = 0.8;
    self.pillView.layer.borderColor = [[NSColor whiteColor] colorWithAlphaComponent:0.24].CGColor;
    self.pillView.layer.backgroundColor = [[NSColor colorWithSRGBRed:0.07 green:0.08 blue:0.10 alpha:0.62] CGColor];
    [root addSubview:self.pillView];

    self.iconBg = [[NSView alloc] initWithFrame:NSMakeRect(9, 9, 34, 34)];
    self.iconBg.wantsLayer = YES;
    self.iconBg.layer.cornerRadius = 17.0;
    self.iconBg.layer.backgroundColor = [[NSColor whiteColor] colorWithAlphaComponent:0.12].CGColor;
    [self.pillView addSubview:self.iconBg];

    self.iconView = [[NSImageView alloc] initWithFrame:NSMakeRect(7, 7, 20, 20)];
    [self.iconBg addSubview:self.iconView];

    self.titleLabel = [NSTextField labelWithString:@"OPPO Pencil 3"];
    self.titleLabel.font = [NSFont systemFontOfSize:13.5 weight:NSFontWeightSemibold];
    self.titleLabel.textColor = [NSColor whiteColor];
    self.titleLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.pillView addSubview:self.titleLabel];

    self.subtitleLabel = [NSTextField labelWithString:@""];
    self.subtitleLabel.font = [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium];
    self.subtitleLabel.textColor = [[NSColor whiteColor] colorWithAlphaComponent:0.72];
    self.subtitleLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.pillView addSubview:self.subtitleLabel];

    self.ringView = [[OPDPenBatteryRingView alloc] initWithFrame:NSMakeRect(216, 8, 36, 36)];
    [self.pillView addSubview:self.ringView];
}

- (void)showState:(OPDPenHUDState)state
            title:(NSString *)title
         subtitle:(NSString *)subtitle
          battery:(NSInteger)batteryPct
         duration:(NSTimeInterval)duration {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self ensurePanel];
        [self.hideTimer invalidate];
        self.hideTimer = nil;

        self.titleLabel.stringValue = title ?: @"OPPO Pencil 3";
        self.subtitleLabel.stringValue = subtitle ?: @"";

        NSString *sym = @"applepencil.gen2";
        NSColor *accent = [NSColor whiteColor];
        switch (state) {
            case OPDPenHUDStateConnecting:
                sym = @"pencil.and.outline";
                accent = [NSColor colorWithSRGBRed:0.35 green:0.72 blue:1.0 alpha:1.0];
                break;
            case OPDPenHUDStateCharging:
                sym = @"pencil.tip";
                accent = [NSColor colorWithSRGBRed:0.25 green:0.90 blue:0.44 alpha:1.0];
                break;
            case OPDPenHUDStateFull:
                sym = @"checkmark.circle.fill";
                accent = [NSColor colorWithSRGBRed:0.25 green:0.90 blue:0.44 alpha:1.0];
                break;
            case OPDPenHUDStateLowBattery:
                sym = @"battery.25percent";
                accent = [NSColor colorWithSRGBRed:1.0 green:0.42 blue:0.25 alpha:1.0];
                break;
            case OPDPenHUDStateConnected:
            case OPDPenHUDStateDetached:
            default:
                sym = @"pencil.tip";
                accent = [NSColor whiteColor];
                break;
        }
        if (@available(macOS 11.0, *)) {
            NSImage *img = [NSImage imageWithSystemSymbolName:sym accessibilityDescription:nil]
                        ?: [NSImage imageWithSystemSymbolName:@"pencil" accessibilityDescription:nil];
            NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:16.0 weight:NSFontWeightSemibold];
            self.iconView.image = [img imageWithSymbolConfiguration:cfg];
            self.iconView.contentTintColor = accent;
        }
        self.iconBg.layer.backgroundColor = [accent colorWithAlphaComponent:(state == OPDPenHUDStateCharging || state == OPDPenHUDStateFull || state == OPDPenHUDStateLowBattery || state == OPDPenHUDStateConnecting) ? 0.18 : 0.12].CGColor;
        self.subtitleLabel.textColor = (state == OPDPenHUDStateCharging || state == OPDPenHUDStateFull)
            ? [NSColor colorWithSRGBRed:0.45 green:0.95 blue:0.58 alpha:0.95]
            : (state == OPDPenHUDStateLowBattery
                ? [NSColor colorWithSRGBRed:1.0 green:0.56 blue:0.38 alpha:0.95]
                : [[NSColor whiteColor] colorWithAlphaComponent:0.72]);

        self.ringView.batteryPct = batteryPct;
        self.ringView.charging = (state == OPDPenHUDStateCharging);
        self.ringView.full = (state == OPDPenHUDStateFull);
        self.ringView.connecting = (state == OPDPenHUDStateConnecting);
        [self.ringView updateAppearance];

        // Dynamic pill width based on text
        [self.titleLabel sizeToFit];
        [self.subtitleLabel sizeToFit];
        CGFloat textW = MAX(self.titleLabel.frame.size.width, self.subtitleLabel.frame.size.width);
        CGFloat pillW = MAX(228.0, MIN(340.0, 54.0 + textW + 18.0 + 36.0 + 10.0));

        NSScreen *scr = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
        NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1000, 700);
        CGFloat x = round(NSMidX(vf) - pillW * 0.5);
        CGFloat y = round(NSMaxY(vf) - kPillHeight - kPillTopGap);
        NSRect target = NSMakeRect(x, y, pillW, kPillHeight);

        self.titleLabel.frame = NSMakeRect(53.0, 26.0, textW + 4.0, 17.0);
        self.subtitleLabel.frame = NSMakeRect(53.0, 10.0, textW + 4.0, 15.0);
        self.ringView.frame = NSMakeRect(pillW - 44.0, 8.0, 36.0, 36.0);

        if (!self.visible) {
            self.visible = YES;
            self.panel.alphaValue = 0.0;
            [self.panel setFrame:NSOffsetRect(target, 0, 18.0) display:YES];
            self.pillView.frame = NSMakeRect(0, 0, pillW, kPillHeight);
            [self.panel orderFrontRegardless];

            [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
                ctx.duration = 0.34;
                ctx.timingFunction = [CAMediaTimingFunction functionWithControlPoints:0.22 :1.0 :0.36 :1.0];
                [self.panel.animator setFrame:target display:YES];
                self.panel.animator.alphaValue = 1.0;
            }];
            CASpringAnimation *pop = [CASpringAnimation animationWithKeyPath:@"transform.scale"];
            pop.fromValue = @(0.88);
            pop.toValue = @(1.0);
            pop.damping = 14.0;
            pop.stiffness = 260.0;
            pop.mass = 0.85;
            pop.duration = pop.settlingDuration;
            [self.pillView.layer addAnimation:pop forKey:@"pop"];
        } else {
            [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
                ctx.duration = 0.24;
                ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
                [self.panel.animator setFrame:target display:YES];
                self.pillView.animator.frame = NSMakeRect(0, 0, pillW, kPillHeight);
            }];
        }

        if (duration > 0.0) {
            self.hideTimer = [NSTimer scheduledTimerWithTimeInterval:duration target:self
                                                            selector:@selector(hide)
                                                            userInfo:nil repeats:NO];
        }
    });
}

- (void)hide {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.hideTimer invalidate];
        self.hideTimer = nil;
        if (!self.visible || !self.panel) return;
        self.visible = NO;
        NSRect up = NSOffsetRect(self.panel.frame, 0, 14.0);
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
            ctx.duration = 0.22;
            ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseIn];
            [self.panel.animator setFrame:up display:YES];
            self.panel.animator.alphaValue = 0.0;
        } completionHandler:^{
            if (!self.visible) [self.panel orderOut:nil];
        }];
    });
}
@end
