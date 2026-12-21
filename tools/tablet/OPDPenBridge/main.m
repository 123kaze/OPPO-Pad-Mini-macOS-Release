// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDPenBridge.app: Native CoreBluetooth + Liquid Glass Fluid Cloud HUD companion for OPPO Pencil 3 on OPD2515 macOS.
//
// Features:
//   1. Liquid Glass top-center floating pill HUD (attach/detach, pairing, charging ring, full, low battery)
//   2. Auto-dismiss macOS KeyboardSetupAssistant triggered by OPPO Pencil 3's F21 HOGP double-tap descriptor (VID 0x00d2 / PID 0x0580)
//   3. BLE Battery Service (0x180F / 0x2A19) -> sysctl kern.opd2515_penchg_soc (100% full-stop & 80% recharge hysteresis)
//   4. GT9966 27-byte uplink TLV (sysctl kern.opd2515_pen_uplink) -> BLE char 0783b03e-...-5cbb
//   5. BLE notify 0783b03e-...-5cbb / -5cbc (downlink cmds & pressure) -> sysctl kern.opd2515_pen_ctrl
#import <Cocoa/Cocoa.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>
#import "PenHUD.h"
#include "PenPressure.h"
#include <sys/sysctl.h>

static NSString *const kLogPath = @"/tmp/opd-pen-bridge.log";

static void plog(NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    NSDateFormatter *df = [NSDateFormatter new];
    df.dateFormat = @"HH:mm:ss.SSS";
    NSString *line = [NSString stringWithFormat:@"[%@] %@\n", [df stringFromDate:[NSDate date]], msg];
    printf("%s", line.UTF8String);
    fflush(stdout);
    NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:kLogPath];
    if (!fh) {
        [line writeToFile:kLogPath atomically:NO encoding:NSUTF8StringEncoding error:nil];
    } else {
        [fh seekToEndOfFile];
        [fh writeData:[line dataUsingEncoding:NSUTF8StringEncoding]];
        [fh closeFile];
    }
}

static NSString *hexStr(NSData *d) {
    const uint8_t *b = (const uint8_t *)d.bytes;
    NSMutableString *s = [NSMutableString stringWithCapacity:d.length * 3];
    for (NSUInteger i = 0; i < d.length; i++) [s appendFormat:@"%02x ", b[i]];
    return s;
}

static NSData *parseHex(NSString *s) {
    NSMutableData *d = [NSMutableData data];
    for (NSUInteger i = 0; i + 1 < s.length; i += 2) {
        unsigned v = 0;
        [[NSScanner scannerWithString:[s substringWithRange:NSMakeRange(i, 2)]] scanHexInt:&v];
        uint8_t byte = (uint8_t)v;
        [d appendBytes:&byte length:1];
    }
    return d;
}

static int setSysctlStr(const char *name, const char *val) {
    return sysctlbyname(name, NULL, NULL, (void *)val, strlen(val));
}

static NSString *getSysctlStr(const char *name) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0) return nil;
    buf[len] = '\0';
    return [NSString stringWithUTF8String:buf];
}

static void killKeyboardSetupAssistant(NSString *reason) {
    NSArray<NSRunningApplication *> *apps =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.KeyboardSetupAssistant"];
    for (NSRunningApplication *app in apps) {
        [app forceTerminate];
        plog(@"dismissed KeyboardSetupAssistant (%@, pid=%d)", reason, app.processIdentifier);
    }
}

// Convert GT9966 raw uplink (data[0]=5..7, payload, csum16) to Oplus 0xAA BLE payload
// matching hbp5-service touchPenBtUplinkPackage @ 0x6ebb4:
//   up_cmd=0 (0x05) -> AA 02 01 <len> <payload...>
//   up_cmd=1 (0x06) -> AA 02 02 <len> <payload...>
//   up_cmd=2 (0x07) -> AA 01 02 00
static NSData *convertUplinkToBle(NSData *raw) {
    if (raw.length < 4) return nil;
    const uint8_t *b = (const uint8_t *)raw.bytes;
    uint8_t plen = (uint8_t)(raw.length - 3);
    if (b[0] == 0x05) {
        NSMutableData *out = [NSMutableData dataWithCapacity:4 + plen];
        const uint8_t hdr[4] = {0xaa, 0x02, 0x01, plen};
        [out appendBytes:hdr length:4];
        [out appendBytes:b + 1 length:plen];
        return out;
    } else if (b[0] == 0x06) {
        NSMutableData *out = [NSMutableData dataWithCapacity:4 + plen];
        const uint8_t hdr[4] = {0xaa, 0x02, 0x02, plen};
        [out appendBytes:hdr length:4];
        [out appendBytes:b + 1 length:plen];
        return out;
    } else if (b[0] == 0x07) {
        const uint8_t pkt[4] = {0xaa, 0x01, 0x02, 0x00};
        return [NSData dataWithBytes:pkt length:4];
    }
    return nil;
}

// Forward downlink cmd from 5cbb BLE notify to GT9966 via kern.opd2515_pen_ctrl
// Exact format from hbp5-service touchPenSetCmdMap @ 0x6f238:
//   AA <rw> <bt_cmd> <len> <payload[len]> (no trailing checksum)
static void handleDownlinkBle(NSData *d, bool isPro, uint32_t *pressLogCnt) {
    if (d.length < 4) return;
    const uint8_t *b = (const uint8_t *)d.bytes;
    if (b[0] != 0xaa) return;
    uint8_t rw = b[1];
    uint8_t btCmd = b[2];
    uint8_t plen = b[3];
    if ((NSUInteger)(4 + plen) > d.length) return;
    const uint8_t *payload = b + 4;

    if (rw == 0x01 && btCmd == 0x01 && plen >= 2) {
        uint16_t rawP = (uint16_t)(payload[0] | (payload[1] << 8));
        uint32_t scaled = opdPenScalePressure(rawP, isPro);
        char s[32];
        snprintf(s, sizeof(s), "press %u", scaled);
        setSysctlStr("kern.opd2515_pen_ctrl", s);
        if (pressLogCnt && (*pressLogCnt < 6 || (rawP > 0 && (*pressLogCnt % 60) == 0))) {
            plog(@"PRESSURE raw=%u scaled=%u", rawP, scaled);
        }
        if (pressLogCnt) (*pressLogCnt)++;
        return;
    }
    if (rw == 0x01 && btCmd == 0x07 && plen >= 1) {
        plog(@"pen status notify: %s", payload[0] ? "ATTACHED/IDLE" : "DETACHED/ACTIVE");
        return;
    }
    uint8_t gtCmd = 0;
    BOOL hasCmd = YES;
    if (rw == 0x01) {
        switch (btCmd) {
            case 0x00: gtCmd = 0x6a; break;
            case 0x02: gtCmd = 0x6b; break;
            case 0x03: gtCmd = 0x6e; break;
            case 0x04: gtCmd = 0x6c; break;
            case 0x05:
            case 0x06: gtCmd = 0x69; break; // set pen type (3 = Pencil 3)
            default: hasCmd = NO; break;
        }
    } else if (rw == 0x02 && (btCmd == 0x01 || btCmd == 0x02)) {
        gtCmd = 0x6d;
    } else {
        hasCmd = NO;
    }
    if (!hasCmd) return;
    uint8_t out[16];
    uint32_t olen = 0;
    out[olen++] = gtCmd;
    for (uint8_t i = 0; i < plen && olen < 16; i++) {
        uint8_t v = payload[i];
        if (i == 0 && rw == 0x02 && btCmd == 0x01) v = (uint8_t)((v << 6) | 1);
        else if (i == 0 && rw == 0x02 && btCmd == 0x02) v = (uint8_t)((v << 6) | 2);
        out[olen++] = v;
    }
    NSMutableString *s = [NSMutableString stringWithString:@"cmd"];
    for (uint32_t i = 0; i < olen; i++) [s appendFormat:@" %02x", out[i]];
    int rc = setSysctlStr("kern.opd2515_pen_ctrl", s.UTF8String);
    plog(@"downlink rw=%u cmd=%u -> '%@' rc=%d", rw, btCmd, s, rc);
}

@interface PenBridge : NSObject <NSApplicationDelegate, CBCentralManagerDelegate, CBPeripheralDelegate>
@property (strong) CBCentralManager *cm;
@property (strong) CBPeripheral *pen;
@property (copy) NSString *discoveredPenName;
@property (strong) CBCharacteristic *pressChar;
@property (assign) uint32_t lastUplinkSeq;
@property (assign) uint32_t pressLogCnt;
@property (strong) NSTimer *uplinkTimer;
@property (strong) NSTimer *chgTimer;
@property (assign) NSInteger lastBattery;
@property (assign) BOOL bleConnected;
@property (assign) BOOL penAttached;
@property (assign) BOOL penCharging;
@property (assign) BOOL penFull;
@property (assign) BOOL chgStateInited;
@property (assign) BOOL announcedConnect;
@property (assign) BOOL lowBatWarned;
@property (assign) NSTimeInterval lastConnectTs;
@end

@implementation PenBridge
- (instancetype)init {
    self = [super init];
    if (self) {
        _lastBattery = -1;
    }
    return self;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [[NSFileManager defaultManager] removeItemAtPath:kLogPath error:nil];
    plog(@"OPDPenBridge starting (HUD + KSA guard + BLE sync)...");

    // Suppress macOS KeyboardSetupAssistant whenever OPPO Pencil 3 connects/attaches
    [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserver:self
           selector:@selector(onAppLaunched:)
               name:NSWorkspaceDidLaunchApplicationNotification
             object:nil];

    // Allow external verification/demo via distributed notification
    [[NSDistributedNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(onHudNotification:)
               name:@"org.unixnu.opd-pen-bridge.hud"
             object:nil];

    if ([[[NSProcessInfo processInfo] arguments] containsObject:@"--demo"]) {
        [self runDemoSequence];
        return;
    }

    self.cm = [[CBCentralManager alloc] initWithDelegate:self queue:dispatch_get_main_queue()];
    self.chgTimer = [NSTimer scheduledTimerWithTimeInterval:0.35 target:self
                                                   selector:@selector(pollChargerStatus)
                                                   userInfo:nil repeats:YES];
    [self pollChargerStatus];
}

- (void)onAppLaunched:(NSNotification *)note {
    NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
    if (![app.bundleIdentifier isEqualToString:@"com.apple.KeyboardSetupAssistant"]) return;
    NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    if (self.bleConnected || self.penAttached || (now - self.lastConnectTs) < 20.0) {
        [app forceTerminate];
        plog(@"auto-dismissed KeyboardSetupAssistant on launch (pid=%d)", app.processIdentifier);
    }
}

- (void)onHudNotification:(NSNotification *)note {
    NSString *mode = note.userInfo[@"mode"] ?: @"charging";
    if ([mode isEqualToString:@"connecting"]) {
        [[OPDPenHUD shared] showState:OPDPenHUDStateConnecting title:@"OPPO Pencil 3" subtitle:@"正在连接…" battery:-1 duration:3.0];
    } else if ([mode isEqualToString:@"full"]) {
        [[OPDPenHUD shared] showState:OPDPenHUDStateFull title:@"OPPO Pencil 3" subtitle:@"已充满" battery:100 duration:3.0];
    } else if ([mode isEqualToString:@"detached"]) {
        [[OPDPenHUD shared] showState:OPDPenHUDStateDetached title:@"OPPO Pencil 3" subtitle:@"已取下" battery:(self.lastBattery >= 0 ? self.lastBattery : 96) duration:2.5];
    } else if ([mode isEqualToString:@"low"]) {
        [[OPDPenHUD shared] showState:OPDPenHUDStateLowBattery title:@"OPPO Pencil 3" subtitle:@"电量低，请磁吸充电" battery:12 duration:3.5];
    } else {
        NSInteger bat = note.userInfo[@"battery"] ? [note.userInfo[@"battery"] integerValue] : (self.lastBattery >= 0 ? self.lastBattery : 78);
        [[OPDPenHUD shared] showState:OPDPenHUDStateCharging title:@"OPPO Pencil 3" subtitle:@"正在充电" battery:bat duration:3.5];
    }
}

- (void)runDemoSequence {
    [[OPDPenHUD shared] showState:OPDPenHUDStateConnecting title:@"OPPO Pencil 3" subtitle:@"正在连接…" battery:-1 duration:0];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [[OPDPenHUD shared] showState:OPDPenHUDStateCharging title:@"OPPO Pencil 3" subtitle:@"正在充电" battery:78 duration:0];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [[OPDPenHUD shared] showState:OPDPenHUDStateFull title:@"OPPO Pencil 3" subtitle:@"已充满" battery:100 duration:0];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5.4 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [[OPDPenHUD shared] showState:OPDPenHUDStateDetached title:@"OPPO Pencil 3" subtitle:@"已取下" battery:100 duration:2.0];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(7.8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [NSApp terminate:nil];
    });
}

- (void)pollChargerStatus {
    NSString *st = getSysctlStr("kern.opd2515_penchg_status");
    if (!st.length) return;
    int att = 0, chg = 0, soc = -1;
    BOOL isFull = [st containsString:@"stop=soc_full"];
    NSScanner *sc;
    NSRange r;
    if ((r = [st rangeOfString:@"att="]).location != NSNotFound) {
        sc = [NSScanner scannerWithString:[st substringFromIndex:NSMaxRange(r)]];
        [sc scanInt:&att];
    }
    if ((r = [st rangeOfString:@"chg="]).location != NSNotFound) {
        sc = [NSScanner scannerWithString:[st substringFromIndex:NSMaxRange(r)]];
        [sc scanInt:&chg];
    }
    if ((r = [st rangeOfString:@"soc="]).location != NSNotFound) {
        sc = [NSScanner scannerWithString:[st substringFromIndex:NSMaxRange(r)]];
        [sc scanInt:&soc];
    }
    if (soc > 0 && self.lastBattery < 0) self.lastBattery = soc;
    if (self.lastBattery == 100 && att) isFull = YES;

    BOOL prevAtt = self.penAttached;
    BOOL prevChg = self.penCharging;
    BOOL prevFull = self.penFull;
    self.penAttached = (att != 0);
    self.penCharging = (chg != 0);
    self.penFull = isFull;

    if (!self.chgStateInited) {
        self.chgStateInited = YES;
        plog(@"initial charger state: att=%d chg=%d full=%d soc=%d", att, chg, isFull, soc);
        return;
    }

    if (!prevAtt && self.penAttached) {
        plog(@"magnetic ATTACH detected (chg=%d full=%d bat=%ld)", chg, isFull, (long)self.lastBattery);
        self.lowBatWarned = NO;
        // Stop active stylus scanning while docked to save power & avoid BLE uplink churn
        (void)setSysctlStr("kern.opd2515_pen_ctrl", "off");
        if (self.lastBattery >= 0) {
            int32_t v = (int32_t)self.lastBattery;
            (void)sysctlbyname("kern.opd2515_penchg_soc", NULL, NULL, &v, sizeof(v));
        }
        if (isFull) {
            [[OPDPenHUD shared] showState:OPDPenHUDStateFull title:@"OPPO Pencil 3" subtitle:@"已充满" battery:100 duration:3.2];
        } else {
            [[OPDPenHUD shared] showState:OPDPenHUDStateCharging title:@"OPPO Pencil 3" subtitle:@"磁吸充电中" battery:self.lastBattery duration:3.6];
        }
        // Re-scan if not connected yet
        if (!self.bleConnected && self.cm.state == CBManagerStatePoweredOn) {
            [self findAndConnect];
        }
    } else if (prevAtt && !self.penAttached) {
        plog(@"magnetic DETACH detected (bat=%ld)", (long)self.lastBattery);
        [[OPDPenHUD shared] showState:OPDPenHUDStateDetached title:@"OPPO Pencil 3"
                             subtitle:(self.bleConnected ? @"已取下 · 已连接" : @"已取下")
                              battery:self.lastBattery duration:2.2];
        // Re-enable GT9966 pen mode on detach so stylus frames flow immediately
        (void)setSysctlStr("kern.opd2515_pen_ctrl", "on");
    } else if (self.penAttached && !prevFull && self.penFull) {
        plog(@"battery FULL (100%%)");
        [[OPDPenHUD shared] showState:OPDPenHUDStateFull title:@"OPPO Pencil 3" subtitle:@"已充满" battery:100 duration:3.2];
    } else if (self.penAttached && !prevChg && self.penCharging && !self.penFull) {
        [[OPDPenHUD shared] showState:OPDPenHUDStateCharging title:@"OPPO Pencil 3" subtitle:@"正在充电" battery:self.lastBattery duration:3.0];
    }
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    plog(@"BLE state=%ld (5=PoweredOn, 3=Unauthorized)", (long)central.state);
    if (central.state != CBManagerStatePoweredOn) {
        self.bleConnected = NO;
        return;
    }
    [self findAndConnect];
}

- (void)findAndConnect {
    if (self.pen && self.pen.state == CBPeripheralStateConnected) return;
    NSArray<CBUUID *> *svcs = @[
        [CBUUID UUIDWithString:@"0783b03e-8535-b5a0-7140-a304d2495cb7"],
        [CBUUID UUIDWithString:@"18092dbc-2a69-11ec-8d3d-0242ac130003"],
        [CBUUID UUIDWithString:@"180F"],
    ];
    for (CBPeripheral *p in [self.cm retrieveConnectedPeripheralsWithServices:svcs]) {
        if (p.name && [p.name containsString:@"Pencil"]) {
            plog(@"already-connected: '%@' (%@)", p.name, p.identifier.UUIDString);
            self.pen = p;
            self.discoveredPenName = p.name;
            p.delegate = self;
            [self.cm connectPeripheral:p options:nil];
            return;
        }
    }
    plog(@"scanning for OPPO Pencil...");
    [self.cm scanForPeripheralsWithServices:nil options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @NO}];
}

- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)p
     advertisementData:(NSDictionary<NSString *, id> *)adv RSSI:(NSNumber *)rssi {
    NSString *name = p.name ?: adv[CBAdvertisementDataLocalNameKey];
    if (name && [name containsString:@"Pencil"]) {
        plog(@"found '%@' rssi=%@ id=%@", name, rssi, p.identifier.UUIDString);
        self.pen = p;
        self.discoveredPenName = name;
        p.delegate = self;
        [central stopScan];
        if (!self.penAttached) {
            [[OPDPenHUD shared] showState:OPDPenHUDStateConnecting title:name subtitle:@"正在连接…" battery:-1 duration:6.0];
        }
        [central connectPeripheral:p options:nil];
    }
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)p {
    plog(@"CONNECTED to '%@'", p.name);
    self.bleConnected = YES;
    self.announcedConnect = NO;
    self.lastConnectTs = [NSDate timeIntervalSinceReferenceDate];
    killKeyboardSetupAssistant(@"didConnect");
    [p discoverServices:nil];
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)p error:(NSError *)err {
    plog(@"DISCONNECTED: %@", err.localizedDescription);
    self.bleConnected = NO;
    self.pressChar = nil;
    [self.uplinkTimer invalidate];
    self.uplinkTimer = nil;
    NSTimeInterval delay = self.penAttached ? 5.0 : 2.0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [self findAndConnect];
    });
}

- (void)peripheral:(CBPeripheral *)p didDiscoverServices:(NSError *)err {
    if (err) { plog(@"discoverServices err=%@", err.localizedDescription); return; }
    for (CBService *s in p.services) {
        [p discoverCharacteristics:nil forService:s];
    }
}

- (void)peripheral:(CBPeripheral *)p didDiscoverCharacteristicsForService:(CBService *)s error:(NSError *)err {
    if (err) return;
    for (CBCharacteristic *c in s.characteristics) {
        NSString *u = c.UUID.UUIDString.lowercaseString;
        if ([u isEqualToString:@"2a19"]) {
            [p readValueForCharacteristic:c];
            [p setNotifyValue:YES forCharacteristic:c];
        } else if ([u isEqualToString:@"0783b03e-8535-b5a0-7140-a304d2495cbb"]) {
            plog(@"subscribing to 5cbb (props=0x%lx)", (unsigned long)c.properties);
            self.pressChar = c;
            [p setNotifyValue:YES forCharacteristic:c];
            if (!self.penAttached) {
                int rc = setSysctlStr("kern.opd2515_pen_ctrl", "on");
                plog(@"triggered kern.opd2515_pen_ctrl=on rc=%d", rc);
            } else {
                plog(@"pen attached on connect; deferring pen_ctrl=on until detach");
            }
            if (!self.uplinkTimer) {
                self.uplinkTimer = [NSTimer scheduledTimerWithTimeInterval:0.1 target:self
                                                                  selector:@selector(pollUplink)
                                                                  userInfo:nil repeats:YES];
            }
        } else if ([u isEqualToString:@"0783b03e-8535-b5a0-7140-a304d2495cbc"] ||
                   [u hasPrefix:@"1809"]) {
            if (c.properties & (CBCharacteristicPropertyNotify | CBCharacteristicPropertyIndicate)) {
                plog(@"subscribing to %@ (props=0x%lx)", u, (unsigned long)c.properties);
                [p setNotifyValue:YES forCharacteristic:c];
            }
        }
    }
}

- (void)pollUplink {
    if (!self.pen || !self.pressChar || self.penAttached) return;
    NSString *s = getSysctlStr("kern.opd2515_pen_uplink");
    if (!s) return;
    unsigned seq = 0, len = 0;
    char hexBuf[128] = {};
    if (sscanf(s.UTF8String, "seq=%u len=%u hex=%127s", &seq, &len, hexBuf) == 3 &&
        seq != self.lastUplinkSeq && len >= 4) {
        self.lastUplinkSeq = seq;
        NSData *raw = parseHex([NSString stringWithUTF8String:hexBuf]);
        NSData *ble = convertUplinkToBle(raw);
        plog(@"uplink #%u raw(%u B) -> ble(%lu B)=%@", seq, len, (unsigned long)ble.length, hexStr(ble));
        if (ble) {
            [self.pen writeValue:ble forCharacteristic:self.pressChar type:CBCharacteristicWriteWithResponse];
        }
    }
}

- (void)peripheral:(CBPeripheral *)p didUpdateValueForCharacteristic:(CBCharacteristic * )c error:(NSError *)err {
    if (err || !c.value) return;
    NSString *u = c.UUID.UUIDString.lowercaseString;
    if ([u isEqualToString:@"2a19"] && c.value.length >= 1) {
        uint8_t soc = ((const uint8_t *)c.value.bytes)[0];
        BOOL changed = (self.lastBattery != soc);
        self.lastBattery = soc;
        int32_t v = soc;
        int rc = sysctlbyname("kern.opd2515_penchg_soc", NULL, NULL, &v, sizeof(v));
        if (changed) plog(@"BATTERY=%u%% -> sysctl rc=%d", soc, rc);

        if (!self.announcedConnect) {
            self.announcedConnect = YES;
            if (self.penAttached) {
                if (soc == 100 || self.penFull) {
                    [[OPDPenHUD shared] showState:OPDPenHUDStateFull title:@"OPPO Pencil 3" subtitle:@"已充满" battery:100 duration:3.0];
                } else {
                    [[OPDPenHUD shared] showState:OPDPenHUDStateCharging title:@"OPPO Pencil 3" subtitle:@"磁吸充电中" battery:soc duration:3.4];
                }
            } else {
                [[OPDPenHUD shared] showState:OPDPenHUDStateConnected title:@"OPPO Pencil 3" subtitle:@"已连接" battery:soc duration:2.4];
            }
        } else if (!self.penAttached && soc <= 15 && !self.lowBatWarned) {
            self.lowBatWarned = YES;
            [[OPDPenHUD shared] showState:OPDPenHUDStateLowBattery title:@"OPPO Pencil 3" subtitle:@"电量低，请磁吸充电" battery:soc duration:4.0];
        }
    } else if ([u isEqualToString:@"0783b03e-8535-b5a0-7140-a304d2495cbb"]) {
        const uint8_t *b = (const uint8_t *)c.value.bytes;
        BOOL isPress = (c.value.length >= 6 && b[0] == 0xaa && b[1] == 0x01 && b[2] == 0x01);
        if (!isPress) plog(@"notify 5cbb (%lu B): %@", (unsigned long)c.value.length, hexStr(c.value));
        uint32_t cnt = self.pressLogCnt;
        NSString *name = p.name ?: (p == self.pen ? self.discoveredPenName : nil);
        bool isPro = [name isEqualToString:@"OPPO Pencil 3 Pro"];
        handleDownlinkBle(c.value, isPro, &cnt);
        self.pressLogCnt = cnt;
    } else if (c.value.length > 0) {
        plog(@"notify %@ (%lu B): %@", [u substringToIndex:MIN(u.length, 8)], (unsigned long)c.value.length, hexStr(c.value));
    }
}

- (void)peripheral:(CBPeripheral *)p didWriteValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)err {
    if (err) plog(@"write %@ err: %@", [c.UUID.UUIDString substringToIndex:MIN(c.UUID.UUIDString.length, 8)], err.localizedDescription);
}
@end

int main(int argc, const char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        // Single-instance guard (unless --demo)
        BOOL isDemo = [[[NSProcessInfo processInfo] arguments] containsObject:@"--demo"];
        if (!isDemo) {
            NSString *bid = [[NSBundle mainBundle] bundleIdentifier] ?: @"org.unixnu.opd-pen-bridge";
            pid_t myPid = getpid();
            for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:bid]) {
                if (app.processIdentifier != myPid) [app forceTerminate];
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        PenBridge *delegate = [PenBridge new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
