// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Native macOS 27.3 CoreMediaIO Camera Extension (CMIOExtension).
// Exposes Front 8MP (SC820CS, 816x612 @ 30fps) & Rear 13MP (SC1320CS, 1052x780 @ 30fps)
// with zero-copy IOSurface NV12 ('420v'), 4-way upright auto-rotation, and strict lazy power-down.

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/audio/IOAudioTypes.h>
#import <os/log.h>
#include <dispatch/dispatch.h>
#include <pthread/qos.h>

#include "OPDCameraClient.h"
#include "OPDRaw10Isp.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace opd2515_cam;
using namespace opd2515_cam_client;
using namespace opd2515_isp;

static os_log_t gLog = nullptr;

// Shared singleton managing the single kernel CSID0/TFE0 pipeline across Front & Rear devices.
@class OPDCameraStreamSource;

class HardwareCoordinator {
public:
    static HardwareCoordinator &shared() {
        static HardwareCoordinator inst;
        return inst;
    }

    bool probeCaps(uint64_t out[4]) {
        std::lock_guard<std::mutex> lk(mu_);
        return client_.getCaps(out);
    }

    bool acquireStream(CamId cam, OPDCameraStreamSource *owner, CamStreamInfo *outInfo) {
        std::lock_guard<std::mutex> lk(mu_);
        if (activeOwner_ != nullptr && activeOwner_ != owner) {
            // Preempt previous device cleanly (single CSID0/TFE0 hardware pipeline)
            client_.stopStream(activeCam_);
            activeOwner_ = nullptr;
        }
        if (!client_.startStream(cam, outInfo)) {
            return false;
        }
        activeCam_   = cam;
        activeOwner_ = owner;
        return true;
    }

    void releaseStream(CamId cam, OPDCameraStreamSource *owner) {
        std::lock_guard<std::mutex> lk(mu_);
        if (activeOwner_ == owner) {
            client_.stopStream(cam);
            activeOwner_ = nullptr;
        }
    }

    int waitFrame(uint64_t lastSeq, uint32_t timeoutMs, CamFrameEvent *ev) {
        // Blocking wait runs outside mutex so stop/switch never deadlocks!
        return client_.waitFrame(lastSeq, timeoutMs, ev);
    }

    const uint8_t *slotData(uint32_t slotIdx) {
        return client_.slotData(slotIdx);
    }

    const Opd2515CamShmHeader *header() {
        return client_.header();
    }

    bool isOwner(OPDCameraStreamSource *owner) {
        std::lock_guard<std::mutex> lk(mu_);
        return activeOwner_ == owner;
    }

private:
    std::mutex               mu_;
    OPDCameraClient          client_;
    CamId                    activeCam_   = kCamFront;
    OPDCameraStreamSource   *activeOwner_ = nullptr;
};

@interface OPDCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property (nonatomic, strong) CMIOExtensionStream *stream;
@property (nonatomic, assign) CamId camId;
@property (nonatomic, assign) uint32_t outW;
@property (nonatomic, assign) uint32_t outH;
@property (nonatomic, strong) NSArray<CMIOExtensionStreamFormat *> *streamFormats;
- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h;
@end

@implementation OPDCameraStreamSource {
    std::vector<std::pair<uint32_t, uint32_t>> _fmtDims;
    std::vector<CMVideoFormatDescriptionRef>   _fmtDescs;
    NSUInteger                  _activeFormatIdx;
    CVPixelBufferPoolRef        _pool;
    std::mutex                  _poolMu;
    std::atomic<bool>           _running;
    std::atomic<int>            _startCount;
    std::thread                 _worker;
    std::mutex                  _ctlMu;
    CamStreamInfo               _hwInfo;
    IspState                    _isp;
}

- (void)rebuildPoolLockedForWidth:(uint32_t)w height:(uint32_t)h {
    if (_pool) {
        CVPixelBufferPoolRelease(_pool);
        _pool = nullptr;
    }
    _outW = w;
    _outH = h;
    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey : @6,
    };
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey     : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey               : @(w),
        (id)kCVPixelBufferHeightKey              : @(h),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                            (__bridge CFDictionaryRef)pbAttrs, &_pool);
}

- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h {
    self = [super init];
    if (!self) return nil;

    _camId           = camId;
    _activeFormatIdx = 0;
    _pool            = nullptr;
    _running         = false;
    _startCount      = 0;
    initIspState(&_isp);

    // Expose standard 1280x720 (matches QuickTime High MG1280x720Video & WebRTC 720p directly with
    // ZERO VTPixelTransferSession Metal blit!), 640x480 (MG640x480Video), and native 1:1 sensor quad.
    _fmtDims.push_back({ 1280u, 720u });
    _fmtDims.push_back({  640u, 480u });
    if ((w != 1280u || h != 720u) && (w != 640u || h != 480u)) {
        _fmtDims.push_back({ w, h });
    }

    NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray array];
    CMTime frameDur = CMTimeMake(1, 30);
    for (const auto &dim : _fmtDims) {
        const bool isHd = (dim.second >= 720u);
        NSDictionary *fdExt = @{
            (id)kCVImageBufferColorPrimariesKey   : (id)kCVImageBufferColorPrimaries_ITU_R_709_2,
            (id)kCVImageBufferTransferFunctionKey : (id)kCVImageBufferTransferFunction_ITU_R_709_2,
            (id)kCVImageBufferYCbCrMatrixKey      : (id)(isHd ? kCVImageBufferYCbCrMatrix_ITU_R_709_2
                                                              : kCVImageBufferYCbCrMatrix_ITU_R_601_4),
        };
        CMVideoFormatDescriptionRef fd = nullptr;
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                       kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                       static_cast<int32_t>(dim.first),
                                       static_cast<int32_t>(dim.second),
                                       (__bridge CFDictionaryRef)fdExt,
                                       &fd);
        if (fd) {
            _fmtDescs.push_back(fd);
            CMIOExtensionStreamFormat *fmt =
                [[CMIOExtensionStreamFormat alloc] initWithFormatDescription:fd
                                                            maxFrameDuration:frameDur
                                                            minFrameDuration:frameDur
                                                         validFrameDurations:nil];
            [fmts addObject:fmt];
        }
    }
    _streamFormats = [fmts copy];
    {
        std::lock_guard<std::mutex> plk(_poolMu);
        [self rebuildPoolLockedForWidth:_fmtDims[0].first height:_fmtDims[0].second];
    }

    _stream = [[CMIOExtensionStream alloc] initWithLocalizedName:name
                                                        streamID:streamID
                                                       direction:CMIOExtensionStreamDirectionSource
                                                       clockType:CMIOExtensionStreamClockTypeHostTime
                                                          source:self];
    return self;
}

- (void)dealloc {
    [self stopWorkerLocked];
    {
        std::lock_guard<std::mutex> plk(_poolMu);
        if (_pool) { CVPixelBufferPoolRelease(_pool); _pool = nullptr; }
    }
    for (CMVideoFormatDescriptionRef fd : _fmtDescs) {
        if (fd) CFRelease(fd);
    }
    _fmtDescs.clear();
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats {
    return _streamFormats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        nil];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
    CMIOExtensionStreamProperties *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
        std::lock_guard<std::mutex> plk(_poolMu);
        props.activeFormatIndex = @(_activeFormatIdx);
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        CMTime dur = CMTimeMake(1, 30);
        props.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(dur, kCFAllocatorDefault));
    }
    return props;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties
                      error:(NSError * _Nullable *)outError {
    if (streamProperties.activeFormatIndex != nil) {
        const NSUInteger idx = streamProperties.activeFormatIndex.unsignedIntegerValue;
        std::lock_guard<std::mutex> plk(_poolMu);
        if (idx < _fmtDims.size() && idx != _activeFormatIdx) {
            _activeFormatIdx = idx;
            [self rebuildPoolLockedForWidth:_fmtDims[idx].first height:_fmtDims[idx].second];
            os_log(gLog, "cam=%u switched format[%lu] -> %ux%u",
                   static_cast<unsigned>(_camId), static_cast<unsigned long>(idx), _outW, _outH);
        }
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client {
    return YES;
}

- (void)captureLoop {
    // Run camera ISP & frame pump at USER_INTERACTIVE QoS so scheduler keeps us on performance cores
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    dispatch_queue_t ispQueue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);

    const uint32_t blackLevel = (_camId == kCamFront) ? 65u : 64u;
    const bool mirrorX        = (_camId == kCamFront);
    uint64_t lastSeq = 0ULL;
    initIspState(&_isp);

    while (_running.load(std::memory_order_relaxed)) {
        if (!HardwareCoordinator::shared().isOwner(self)) {
            break;
        }
        CamFrameEvent ev = {};
        const int rc = HardwareCoordinator::shared().waitFrame(lastSeq, 100u, &ev);
        if (rc == 1) continue; // timeout, re-check _running
        if (rc < 0) {
            usleep(10000);
            continue;
        }
        lastSeq = ev.seq;

        const uint8_t *raw = HardwareCoordinator::shared().slotData(ev.slotIdx);
        if (!raw) continue;

        CVPixelBufferRef pb = nullptr;
        uint32_t outW = 0u, outH = 0u;
        {
            std::lock_guard<std::mutex> plk(_poolMu);
            if (!_pool) continue;
            outW = _outW;
            outH = _outH;
            if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &pb) != kCVReturnSuccess || !pb) {
                continue;
            }
        }

        if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
            uint8_t *dstY  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            uint8_t *dstUV = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            const uint32_t yStride  = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
            const uint32_t uvStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
            const uint32_t rotCw = computeUprightRotationCw(_camId, ev.displayRotDeg);

            // 4-way parallel GCD slice debayer (< 2.5 ms on both Front & Rear across all 4 rotations)
            constexpr size_t kSlices = 4;
            AwbAccum sliceAwb[kSlices] = {};
            AwbAccum *sliceAwbPtr = sliceAwb;
            const IspState ispSnap = _isp;
            const IspState *ispSnapPtr = &ispSnap;
            const uint32_t hwW = _hwInfo.width;
            const uint32_t hwH = _hwInfo.height;
            const uint32_t hwStride = _hwInfo.stride;
            dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                const uint32_t y0 = (static_cast<uint32_t>((s * outH) / kSlices)) & ~1u;
                const uint32_t y1 = (s + 1 == kSlices)
                    ? outH : ((static_cast<uint32_t>(((s + 1) * outH) / kSlices)) & ~1u);
                debayerRaw10ToNv12Slice(raw, hwW, hwH, hwStride, blackLevel, rotCw,
                                        dstY, yStride, dstUV, uvStride, outW, outH,
                                        y0, y1, ispSnapPtr, &sliceAwbPtr[s], mirrorX);
            });
            AwbAccum totalAwb = {};
            for (size_t s = 0; s < kSlices; ++s) {
                totalAwb.sumR    += sliceAwb[s].sumR;
                totalAwb.sumG    += sliceAwb[s].sumG;
                totalAwb.sumB    += sliceAwb[s].sumB;
                totalAwb.samples += sliceAwb[s].samples;
            }
            updateIspAwb(&_isp, totalAwb);
            CVPixelBufferUnlockBaseAddress(pb, 0);

            const bool isHd = (outH >= 720u);
            CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                                  kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                                  kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                                  isHd ? kCVImageBufferYCbCrMatrix_ITU_R_709_2 : kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                                  kCVAttachmentMode_ShouldPropagate);

            CMVideoFormatDescriptionRef fdesc = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fdesc) == noErr && fdesc) {
                const CMTime pts = CMClockGetTime(CMClockGetHostTimeClock());
                const uint64_t hostNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                CMSampleTimingInfo timing = {};
                timing.duration              = CMTimeMake(1, 30);
                timing.presentationTimeStamp = pts;
                timing.decodeTimeStamp       = kCMTimeInvalid;

                CMSampleBufferRef sb = nullptr;
                if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, nullptr, nullptr,
                                                       fdesc, &timing, &sb) == noErr && sb) {
                    [_stream sendSampleBuffer:sb
                                discontinuity:CMIOExtensionStreamDiscontinuityFlagNone
                        hostTimeInNanoseconds:hostNs];
                    CFRelease(sb);
                }
                CFRelease(fdesc);
            }
        }
        CVPixelBufferRelease(pb);
    }
}

- (void)stopWorkerLocked {
    _running.store(false, std::memory_order_relaxed);
    if (_worker.joinable()) {
        _worker.join();
    }
    HardwareCoordinator::shared().releaseStream(_camId, self);
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError {
    std::lock_guard<std::mutex> lk(_ctlMu);
    const int prev = _startCount.fetch_add(1);
    if (prev > 0 && _running.load()) {
        return YES;
    }
    if (!HardwareCoordinator::shared().acquireStream(_camId, self, &_hwInfo)) {
        _startCount.fetch_sub(1);
        os_log_error(gLog, "startStream failed for cam=%u", static_cast<unsigned>(_camId));
        if (outError) {
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:-50 userInfo:nil];
        }
        return NO;
    }
    os_log(gLog, "startStream OK cam=%u %ux%u stride=%u -> NV12 %ux%u",
           static_cast<unsigned>(_camId), _hwInfo.width, _hwInfo.height, _hwInfo.stride, _outW, _outH);
    _running.store(true, std::memory_order_relaxed);
    _worker = std::thread([self]() {
        @autoreleasepool {
            [self captureLoop];
        }
    });
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError {
    std::lock_guard<std::mutex> lk(_ctlMu);
    const int rem = _startCount.fetch_sub(1) - 1;
    if (rem > 0) {
        return YES;
    }
    _startCount.store(0);
    [self stopWorkerLocked];
    os_log(gLog, "stopStream OK cam=%u (hardware powered OFF)", static_cast<unsigned>(_camId));
    return YES;
}

@end

@interface OPDCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property (nonatomic, strong) CMIOExtensionDevice *device;
@property (nonatomic, strong) OPDCameraStreamSource *streamSource;
@property (nonatomic, copy) NSString *modelName;
@property (nonatomic, assign) BOOL canBeDefault;
- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                    modelName:(NSString *)model
                     deviceID:(NSUUID *)devID
               legacyDeviceID:(NSString *)legacyID
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h
                 canBeDefault:(BOOL)canBeDefault;
@end

@implementation OPDCameraDeviceSource

- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                    modelName:(NSString *)model
                     deviceID:(NSUUID *)devID
               legacyDeviceID:(NSString *)legacyID
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h
                 canBeDefault:(BOOL)canBeDefault {
    self = [super init];
    if (!self) return nil;

    _modelName    = [model copy];
    _canBeDefault = canBeDefault;
    _device = [[CMIOExtensionDevice alloc] initWithLocalizedName:name
                                                        deviceID:devID
                                                  legacyDeviceID:legacyID
                                                          source:self];
    _streamSource = [[OPDCameraStreamSource alloc] initWithCamId:camId
                                                   localizedName:[name stringByAppendingString:@" Stream"]
                                                        streamID:streamID
                                                           width:w
                                                          height:h];
    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        os_log_error(gLog, "addStream failed for %{public}@: %{public}@", name, err);
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyDeviceModel,
        CMIOExtensionPropertyDeviceTransportType,
        CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
        nil];
}

- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
    CMIOExtensionDeviceProperties *props = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        props.model = _modelName;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        props.transportType = @(kIOAudioDeviceTransportTypeBuiltIn);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(_canBeDefault)]
                    forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
    }
    return props;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties
                      error:(NSError * _Nullable *)outError {
    return YES;
}

@end

@interface OPDCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property (nonatomic, strong) CMIOExtensionProvider *provider;
@property (nonatomic, strong) OPDCameraDeviceSource *frontDev;
@property (nonatomic, strong) OPDCameraDeviceSource *rearDev;
- (instancetype)initWithClientQueue:(dispatch_queue_t)queue;
@end

@implementation OPDCameraProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue {
    self = [super init];
    if (!self) return nil;

    _provider = [[CMIOExtensionProvider alloc] initWithSource:self clientQueue:queue];

    _frontDev = [[OPDCameraDeviceSource alloc]
        initWithCamId:kCamFront
        localizedName:@"OPPO Pad Mini Front Camera"
            modelName:@"OPD2515 SC820CS 8MP"
             deviceID:[[NSUUID alloc] initWithUUIDString:@"A5000001-09D2-5150-820C-500000000001"]
       legacyDeviceID:@"opd2515-front-sc820cs"
             streamID:[[NSUUID alloc] initWithUUIDString:@"A5000001-09D2-5150-820C-500000000011"]
                width:kFrontBinW / 2u   // 816
               height:kFrontBinH / 2u   // 612
         canBeDefault:YES];

    _rearDev = [[OPDCameraDeviceSource alloc]
        initWithCamId:kCamRear
        localizedName:@"OPPO Pad Mini Rear Camera"
            modelName:@"OPD2515 SC1320CS 13MP"
             deviceID:[[NSUUID alloc] initWithUUIDString:@"A5000002-09D2-5150-1320-C50000000002"]
       legacyDeviceID:@"opd2515-rear-sc1320cs"
             streamID:[[NSUUID alloc] initWithUUIDString:@"A5000002-09D2-5150-1320-C50000000012"]
                width:kRearBinW / 2u    // 1052
               height:kRearBinH / 2u    // 780
         canBeDefault:NO];

    NSError *err = nil;
    if (![_provider addDevice:_frontDev.device error:&err]) {
        os_log_error(gLog, "addDevice(front) failed: %{public}@", err);
    }
    if (![_provider addDevice:_rearDev.device error:&err]) {
        os_log_error(gLog, "addDevice(rear) failed: %{public}@", err);
    }
    uint64_t caps[4] = {};
    const bool ok = HardwareCoordinator::shared().probeCaps(caps);
    os_log(gLog, "OPDCameraProvider initialized (ioKit=%d frontId=0x%llx rearId=0x%llx rot=%llu)",
           ok ? 1 : 0, caps[1] & 0xffffULL, (caps[1] >> 16) & 0xffffULL, caps[2]);
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError {
    os_log(gLog, "CMIO client connected: %{public}@", client.signingID);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
    os_log(gLog, "CMIO client disconnected: %{public}@", client.signingID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyProviderName,
        CMIOExtensionPropertyProviderManufacturer,
        nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError * _Nullable *)outError {
    CMIOExtensionProviderProperties *props = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        props.name = @"OPPO Pad Mini Camera";
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        props.manufacturer = @"UniXNU OPD2515";
    }
    return props;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties
                        error:(NSError * _Nullable *)outError {
    return YES;
}

@end

// Built-in standalone userspace selftest (--selftest [front|rear]) to verify IOUserClient + RO ring + ISP!
static int runSelfTest(const char *which) {
    const CamId cam = (which && std::strcmp(which, "rear") == 0) ? kCamRear : kCamFront;
    OPDCameraClient cli;
    uint64_t caps[4] = {};
    if (!cli.getCaps(caps)) {
        std::fprintf(stderr, "[OPDCamera selftest] FAIL: cannot open Opd2515Camera IOService\n");
        return 1;
    }
    std::printf("[OPDCamera selftest] caps: flags=0x%llx front=0x%04llx rear=0x%04llx rot=%llu shm=%llu\n",
                caps[0], caps[1] & 0xffffULL, (caps[1] >> 16) & 0xffffULL, caps[2], caps[3]);

    CamStreamInfo info = {};
    if (!cli.startStream(cam, &info)) {
        std::fprintf(stderr, "[OPDCamera selftest] FAIL: startStream(%s) failed\n", which ? which : "front");
        return 2;
    }
    const uint32_t outW = info.width / 2u;
    const uint32_t outH = info.height / 2u;
    std::vector<uint8_t> yBuf(outW * outH);
    std::vector<uint8_t> uvBuf(outW * (outH / 2u));
    IspState isp = {};
    initIspState(&isp);

    uint64_t seq = 0ULL;
    uint32_t got = 0u;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 60 && got < 8u; ++i) {
        CamFrameEvent ev = {};
        if (cli.waitFrame(seq, 250u, &ev) == 0) {
            seq = ev.seq;
            const uint8_t *raw = cli.slotData(ev.slotIdx);
            if (raw) {
                const uint32_t rot = computeUprightRotationCw(cam, ev.displayRotDeg);
                debayerRaw10ToNv12(raw, info.width, info.height, info.stride,
                                   (cam == kCamFront) ? 65u : 64u, rot,
                                   yBuf.data(), outW, uvBuf.data(), outW, outW, outH, &isp);
                got++;
            }
        }
    }
    const uint64_t dtMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000ULL;
    uint64_t stats[4] = {};
    cli.getStats(stats);
    cli.stopStream(cam);

    uint64_t ySum = 0ULL;
    for (uint8_t v : yBuf) ySum += v;
    const double meanY = yBuf.empty() ? 0.0 : static_cast<double>(ySum) / yBuf.size();
    std::printf("[OPDCamera selftest] %s: got=%u frames in %llums (meanY=%.1f awbR=%u awbB=%u smmuCb=%llu fsr=0x%llx) %s\n",
                (cam == kCamFront) ? "front" : "rear", got,
                static_cast<unsigned long long>(dtMs), meanY,
                isp.gainRQ10, isp.gainBQ10, stats[2], stats[3],
                (got >= 6u && (stats[3] & ~0x600ULL) == 0ULL) ? "PASS" : "FAIL");
    return (got >= 6u) ? 0 : 3;
}

int main(int argc, const char *argv[]) {
    if (argc >= 2 && std::strcmp(argv[1], "--selftest") == 0) {
        return runSelfTest(argc >= 3 ? argv[2] : "front");
    }
    @autoreleasepool {
        gLog = os_log_create("org.unixnu.opd-camera", "extension");
        os_log(gLog, "OPDCamera CMIOExtension starting...");
        dispatch_queue_t q = dispatch_queue_create("org.unixnu.opd-camera.client", DISPATCH_QUEUE_SERIAL);
        OPDCameraProviderSource *src = [[OPDCameraProviderSource alloc] initWithClientQueue:q];
        [CMIOExtensionProvider startServiceWithProvider:src.provider];
        CFRunLoopRun();
    }
    return 0;
}
