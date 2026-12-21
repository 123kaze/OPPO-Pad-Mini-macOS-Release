// SPDX-License-Identifier: BSD-2-Clause-Patent
// ObjC++ telemetry bridge wrapping `hw.opd2515.*` sysctls, per-core CPU load,
// `en0` Wi-Fi throughput, `.ips` delta count, and demand-driven ring history.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface OPDSubsysKv : NSObject
@property (nonatomic, copy) NSString *key;
@property (nonatomic, copy) NSString *val;
@property (nonatomic, copy) NSString *unit;
@end

@interface OPDSubsysEntry : NSObject
@property (nonatomic, copy) NSString *subsysId;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, assign) uint8_t category;       // 0..7
@property (nonatomic, assign) uint8_t health;         // 0=OK,1=WARN,2=FAULT,3=SLEEP,4=OFF
@property (nonatomic, assign) int8_t smmuCb;          // -1 if none
@property (nonatomic, assign) uint32_t smmuFsr;
@property (nonatomic, assign) uint64_t faultUptimeMs;
@property (nonatomic, copy) NSString *summary;
@property (nonatomic, copy) NSArray<OPDSubsysKv *> *kv;
@end

@interface OPDCoreTelemetrySample : NSObject
@property (nonatomic, assign) BOOL kernelAvailable;
@property (nonatomic, assign) uint64_t uptimeMs;
@property (nonatomic, assign) uint32_t flags;

@property (nonatomic, assign) uint32_t cpuPerfMhz;
@property (nonatomic, assign) uint32_t cpuPrimeMhz;
@property (nonatomic, assign) BOOL freqGovOn;
@property (nonatomic, assign) uint8_t thermalPressure;
@property (nonatomic, assign) uint8_t tsensHotIdx;
@property (nonatomic, assign) uint8_t tsensValidCount;
@property (nonatomic, assign) double tsensMaxC;
@property (nonatomic, copy) NSArray<NSNumber *> *tsensSensorsC; // 49 entries (NaN or -100 if invalid)

@property (nonatomic, assign) uint32_t idleMode;
@property (nonatomic, assign) uint32_t idleFailCnt;
@property (nonatomic, assign) uint8_t wfiPct;
@property (nonatomic, assign) uint8_t c4Pct;
@property (nonatomic, assign) uint8_t cl5Pct;
@property (nonatomic, assign) uint8_t ss3Pct;

@property (nonatomic, assign) BOOL gpuUp;
@property (nonatomic, assign) BOOL gpuGxOn;
@property (nonatomic, assign) uint32_t gpuMhz;
@property (nonatomic, assign) uint8_t gpuOppIdx;
@property (nonatomic, assign) uint8_t gpuBusyPct;
@property (nonatomic, assign) BOOL gpuDcvsOn;
@property (nonatomic, assign) BOOL gpuIfpcOn;
@property (nonatomic, assign) uint8_t gpuIfpcPct;
@property (nonatomic, assign) uint32_t gpuCb0Fsr;

@property (nonatomic, assign) BOOL dpuDirectLive;
@property (nonatomic, assign) uint8_t dpuRefreshHz;
@property (nonatomic, assign) uint8_t blPct;
@property (nonatomic, assign) BOOL alsAutoOn;
@property (nonatomic, assign) int32_t alsLux;
@property (nonatomic, assign) uint16_t displayRotDeg;
@property (nonatomic, assign) uint32_t intfFrame;
@property (nonatomic, assign) BOOL fbPerfActive;
@property (nonatomic, assign) BOOL fbPerfFull;
@property (nonatomic, assign) double fps;
@property (nonatomic, assign) double distinctFps;
@property (nonatomic, assign) double frameP50Ms;
@property (nonatomic, assign) double frameP99Ms;
@property (nonatomic, assign) double in2photonP95Ms;
@property (nonatomic, assign) uint32_t scanOvl;
@property (nonatomic, assign) uint32_t dpuCb3Fsr;

@property (nonatomic, assign) BOOL batValid;
@property (nonatomic, assign) uint8_t socPct;
@property (nonatomic, assign) BOOL dischg;
@property (nonatomic, assign) BOOL usbOnline;
@property (nonatomic, assign) BOOL chgSusp;
@property (nonatomic, assign) BOOL chgLimitOn;
@property (nonatomic, assign) uint8_t chgLimitPct;
@property (nonatomic, assign) BOOL chgLimitPaused;
@property (nonatomic, assign) int32_t vbatMv;
@property (nonatomic, assign) int32_t ibatMa;
@property (nonatomic, assign) int32_t powerMw;
@property (nonatomic, assign) double batTempC;
@property (nonatomic, assign) int32_t vbusMv;
@property (nonatomic, assign) int32_t ibusMa;

@property (nonatomic, assign) int32_t accelX;
@property (nonatomic, assign) int32_t accelY;
@property (nonatomic, assign) int32_t accelZ;
@property (nonatomic, assign) int8_t imuOrient;
@property (nonatomic, assign) BOOL hallClosed;
@property (nonatomic, assign) BOOL hallEnable;
@property (nonatomic, assign) BOOL rtcValid;

@property (nonatomic, assign) uint32_t smmuErrCount;
@property (nonatomic, assign) uint32_t subsysCount;
@property (nonatomic, assign) uint32_t subsysFaultMask;
@property (nonatomic, copy) NSArray<NSNumber *> *smmuCbFsr; // 7 values (CB0,3,7,8,9,78,79)

// Userspace-derived metrics
@property (nonatomic, copy) NSArray<NSNumber *> *cpuCoreUsage; // 0.0..1.0 per core
@property (nonatomic, assign) double cpuTotalUsage;            // 0.0..1.0
@property (nonatomic, assign) double wifiRxBps;
@property (nonatomic, assign) double wifiTxBps;
@property (nonatomic, assign) NSInteger newIpsCount;
@property (nonatomic, assign) NSInteger totalIpsCount;
@end

@interface OPDTelemetryHistoryPoint : NSObject
@property (nonatomic, assign) double timestamp;
@property (nonatomic, assign) double powerW;
@property (nonatomic, assign) double tsensMaxC;
@property (nonatomic, assign) double cpuUsagePct;
@property (nonatomic, assign) double gpuBusyPct;
@property (nonatomic, assign) double frameP99Ms;
@property (nonatomic, assign) double fps;
@property (nonatomic, assign) double wifiRxKBps;
@property (nonatomic, assign) double wifiTxKBps;
@property (nonatomic, assign) double socPct;
@property (nonatomic, assign) double cpuPerfMhz;
@property (nonatomic, assign) double cpuPrimeMhz;
@property (nonatomic, assign) double gpuMhz;
@end

@interface OPDTelemetryBridge : NSObject

@property (nonatomic, readonly, nullable) OPDCoreTelemetrySample *latestSample;
@property (nonatomic, readonly) NSArray<OPDSubsysEntry *> *latestSubsystems;
@property (nonatomic, readonly) BOOL isPolling;
@property (nonatomic, copy, nullable) void (^onSampleUpdated)(OPDCoreTelemetrySample *sample,
                                                              NSArray<OPDSubsysEntry *> *subsystems);

- (void)sampleNowIncludeSubsystems:(BOOL)includeSubsystems;
- (void)startPollingWithInterval:(NSTimeInterval)interval includeSubsystems:(BOOL)includeSubsystems;
- (void)stopPolling;
- (NSArray<OPDTelemetryHistoryPoint *> *)historyForWindowSeconds:(NSInteger)seconds;

// Safe sysctl control switches
- (BOOL)readAlsEnable;
- (BOOL)setAlsEnable:(BOOL)enable;
- (int32_t)readChargeLimit;
- (BOOL)setChargeLimit:(int32_t)value; // 0=off, 60..95=on
- (BOOL)readHallEnable;
- (BOOL)setHallEnable:(BOOL)enable;
- (int32_t)readFbPerfMode;            // -1 unavailable, 0=off, 1=light, 2=full
- (BOOL)setFbPerfMode:(int32_t)mode;
- (int32_t)readUsbOtgMode;            // -1 unavailable, 0=off, 1=USB 2.0, 2=USB 3.x exp
- (BOOL)setUsbOtgMode:(int32_t)mode;
- (int32_t)readUsbIdleTimeoutSec;     // -1 unavailable, 0=off, 30..3600
- (BOOL)setUsbIdleTimeoutSec:(int32_t)sec;
- (int32_t)readUsbVbusMa;             // -1 unavailable, 100..1500
- (BOOL)setUsbVbusMa:(int32_t)ma;
- (nullable NSString *)readUsbStatusString;
- (int32_t)readTorchLevel;            // -1 unavailable, 0=off, 1..4=50/100/150/200 mA
- (BOOL)setTorchLevel:(int32_t)level;
- (int32_t)readTorchMa;
- (nullable NSString *)readTorchStatusString;

// Export sanitized desktop report (.json + .md), returns base path or nil on error.
- (nullable NSString *)exportSanitizedReportWithError:(NSError *_Nullable *_Nullable)error;

// Kernel log ring (kern.opd2515.klog*) & diagnostic sysctl helpers (non-root safe).
- (uint64_t)readKlogHead;
- (uint32_t)readKlogRingSize;
- (nullable NSData *)readKlogTailBytes:(NSUInteger)maxBytes;
- (nullable NSString *)readSysctlString:(NSString *)name maxBytes:(NSUInteger)maxBytes;
- (NSArray<NSString *> *)recentIpsPathsWithLimit:(NSUInteger)limit;
- (NSArray<NSString *> *)recentHangDiagPathsWithLimit:(NSUInteger)limit;
- (NSDictionary<NSString *, id> *)buildSanitizedSnapshotDictionary;
- (NSString *)buildSanitizedSnapshotMarkdown;
- (uint64_t)readBootTimeEpochSec;

+ (BOOL)smmuFsrIsFault:(uint32_t)fsr forCb:(int32_t)cb;
+ (BOOL)smmuFsrIsPresent:(uint32_t)fsr;
+ (NSString *)tsensSensorNameAtIndex:(NSInteger)index;

@end

NS_ASSUME_NONNULL_END
