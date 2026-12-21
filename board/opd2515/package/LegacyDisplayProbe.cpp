// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): GOP framebuffer (IOMobileFramebufferLegacy) & late driver bring-up probe.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <libkern/OSKextLib.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include "Opd2515FbSnapProto.h"
#include "Opd2515PowerProto.h"

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" bool native_gop_gpu_offer(IOService *, void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);

extern "C" void opd2515_software_aes_probe(void);
extern "C" void native_keystore_probe(void);
extern "C" void opd2515_ufs_storage_probe(void);
extern "C" void opd2515_ethernet_probe(void);
extern "C" void opd2515_gpu_probe(void);
extern "C" void opd2515_touch_probe(void);
extern "C" void opd2515_dpu_probe_init(void);
extern "C" void opd2515_dpout_start(void);
extern "C" void opd2515_backlight_attach(IOService *);
extern "C" void opd2515_dpu_get_telemetry(Opd2515DpuTelemetry *out);
extern "C" volatile uint32_t native_legacy_scan_return[3];
extern "C" volatile uint32_t native_legacy_frame_lag[8];
extern "C" volatile uint32_t native_legacy_swap_timeouts;
extern "C" volatile uint32_t native_legacy_swap_rejected_count;
extern "C" volatile uint32_t opd2515_fb_perf_active;
extern "C" volatile uint64_t opd2515_last_hid_inject_us;
extern "C" void opd2515_fb_perf_on_latch(uint64_t latchUs, uint32_t fenceWaitUs, uint32_t latchUsDur,
                                         uint64_t contentHash, bool pendingTimeout, bool readErr);
extern "C" void opd2515_crash_dump_init(void);
extern "C" void opd2515_hw_survey_init(void);
extern "C" void opd2515_buttons_init(void);
extern "C" void opd2515_rproc_init(void);
extern "C" void opd2515_audio_init(void);
extern "C" void opd2515_kbd_send_wake(void);
extern "C" int opd2515_buttons_is_screen_off(void);
extern "C" int opd2515_dump_ws_crash(int force);
extern "C" volatile int opd2515_ethernet_state;
extern "C" uint32_t cs_text_fixup_parsed;
extern "C" uint32_t cs_text_fixup_applied;
extern "C" volatile uint32_t native_legacy_formats[10];
extern "C" volatile uint32_t native_legacy_swapstat[16];
extern "C" volatile uint32_t native_legacy_direct[14];
extern "C" void native_legacy_direct_snapshot(void);
extern "C" void sm8845_usbcon_register_fb_status(void (*fn)(void));
extern "C" void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
extern "C" void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern "C" void sm8845_usbcon_write_atomic(const char *buf, uint32_t len);
extern "C" uint32_t sm8845_usbcon_ring_pending(void);

static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter;
static IOService *activeGOPNub;
static IOService *gpuHandoffPresenter;
static IOService *activeLegacyDisplay;
static IOService *activeDpOutDisplay;
static IOService *activeDpOutNub;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded;
static bool unitRotationAdded;

static void finishUnitScalePolicy(bool keep) {
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded) unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded) unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added) {
    OSObject *previous = entry->getProperty(key);
    if (previous) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result;
volatile uint32_t native_legacy_start_result;
volatile uint32_t native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match;
volatile uint32_t native_legacy_object_size;
volatile uint32_t native_legacy_released;
volatile uint64_t native_legacy_object;
volatile uint64_t native_legacy_nub;
volatile uint64_t native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object;
volatile uint64_t native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base;
volatile uint64_t native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map;
volatile uint64_t native_legacy_gop_virtual;
volatile uint64_t native_legacy_gop_physical;
volatile uint64_t native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width;
volatile uint32_t native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls;
volatile uint32_t native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls;
volatile uint32_t native_legacy_chosen_scale;
volatile uint32_t native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage;
volatile uint32_t native_legacy_pm_calls;
volatile uint32_t native_legacy_pm_callbacks;
volatile uint32_t native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls;
volatile uint32_t native_legacy_swap_validation_result;
volatile uint32_t native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request;
volatile uint64_t native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes;
volatile uint64_t native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls;
volatile uint32_t native_legacy_retired_generation;
volatile uint32_t native_legacy_presented_generation;
volatile uint32_t native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current;
volatile uint64_t native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls;
volatile uint32_t native_legacy_client_type;
volatile int native_legacy_client_pid;
volatile int native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task;
volatile uint64_t native_legacy_client_object;
char native_legacy_client_class[64];
volatile uint32_t native_legacy_gpu_fallbacks;
volatile uint32_t native_legacy_gpu_last_status;
volatile uint32_t native_legacy_prepare_calls;
volatile uint32_t native_legacy_prepare_reason;
volatile uint32_t native_legacy_prepare_attempts;
volatile uint32_t native_legacy_frame_count;
volatile uint64_t native_legacy_copy_n;
volatile uint64_t native_legacy_copy_last;
volatile uint64_t native_legacy_copy_max;
volatile uint64_t native_legacy_copy_sum;
volatile uint64_t native_legacy_copy_bytes_last;
volatile uint64_t native_legacy_copy_bytes_sum;
volatile uint32_t native_legacy_swap_accepted_count;
volatile uint32_t native_legacy_swap_rejected_count;
volatile uint32_t native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surface[7];
volatile uint32_t native_legacy_rej_geom[13];
uint64_t *native_legacy_vsync_ring;
volatile uint32_t native_legacy_vsync_count;

// Stage 5C live-tunable display & anti-blank controls (toggled via USB-C serial `fb ...`).
volatile uint32_t opd2515_fb_cpu_fence_wait   = 1;
volatile uint32_t opd2515_fb_noblank          = 1;
volatile uint32_t opd2515_fb_auto_wake        = 1;
volatile uint32_t opd2515_fb_diff_mode        = 0;
volatile uint32_t opd2515_fb_direct_enable    = 1;
volatile uint32_t opd2515_fb_fence_waits      = 0;
volatile uint32_t opd2515_fb_fence_timeouts   = 0;
volatile uint32_t opd2515_fb_blank_suppressed = 0;

static uint64_t opd2515_last_wake_abs = 0;

void opd2515_fb_notify_blank_suppressed(void) {
    if (!opd2515_fb_auto_wake || opd2515_buttons_is_screen_off()) return;
    uint64_t now = mach_absolute_time();
    uint64_t dt_ns = 0;
    if (opd2515_last_wake_abs && now > opd2515_last_wake_abs) {
        absolutetime_to_nanoseconds(now - opd2515_last_wake_abs, &dt_ns);
        if (dt_ns < 15000000000ULL) return; // debounce: at most once per 15s
    }
    opd2515_last_wake_abs = now;
    opd2515_kbd_send_wake();
}

bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls = native_legacy_prepare_calls + 1;
    native_legacy_prepare_reason = 0;
    native_legacy_prepare_attempts = 1;
    return true;
}

__attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
    if (native_legacy_stage == 10) {
        IOLog("OPD2515-FB: NativeLegacyDisplay published (GOP 0x%llx %ux%u bytes=0x%llx scale=%u dt=%u reg=%u)\n",
              (unsigned long long)native_legacy_gop_physical,
              native_legacy_gop_width,
              native_legacy_gop_height,
              (unsigned long long)native_legacy_gop_bytes,
              native_legacy_chosen_scale,
              native_legacy_dt_attached,
              native_legacy_registration_calls);
        return;
    }
    IOLog("OPD2515-FB: NativeLegacyDisplay not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n",
          native_legacy_stage, native_legacy_meta_status, native_legacy_init_result,
          native_legacy_surface_status, native_legacy_surface_found, native_legacy_probe_match,
          native_legacy_start_result, native_legacy_dt_attached, native_legacy_unit_scale_status);
}

__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void native_legacy_client_checkpoint(void) { __asm__ volatile("" ::: "memory"); }

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    native_legacy_pm_stage = stage;
    native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    native_legacy_pm_calls = native_legacy_pm_calls + 1;
    if (stage == 3) native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
}

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format, uint32_t planes,
                                    uint64_t stride, uint64_t allocation, uint64_t bytes) {
    native_legacy_rej_surface[0] = width;
    native_legacy_rej_surface[1] = height;
    native_legacy_rej_surface[2] = format;
    native_legacy_rej_surface[3] = planes;
    native_legacy_rej_surface[4] = stride;
    native_legacy_rej_surface[5] = allocation;
    native_legacy_rej_surface[6] = bytes;
}

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    uint32_t n = native_legacy_frame_count;
    native_legacy_frame_count = n + 1;
    if (n < 16) {
        IOLog("OPD2515-FB: frame %u kind %u: %llu lit pixels (%llu,%llu)-(%llu,%llu)\n",
              n, kind, (unsigned long long)count,
              (unsigned long long)minx, (unsigned long long)miny,
              (unsigned long long)maxx, (unsigned long long)maxy);
    }
}

void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other) {
    (void)colors; (void)counts; (void)other;
}

void native_legacy_swap_stage(unsigned stage) { (void)stage; }

volatile uint32_t native_legacy_vsync_events[6];
volatile uint32_t native_legacy_vsync_hz;
volatile uint32_t native_legacy_v_display;
volatile uint64_t opd2515_ui_swap_abs;
volatile uint64_t opd2515_ui_fast_swap_abs;
extern "C" volatile uint32_t opd2515_ui_swap_mask  = 0u; // 0=decoupled (E3 verified), 1=fastSwap sets ui_until C4 mask
extern "C" volatile uint32_t opd2515_ui_swap_boost = 0u; // 0=touch/HID only (E3 verified), 1=fastSwap sets CPU/GPU floors
extern "C" volatile uint32_t opd2515_fb_idle_fps   = 0u; // 0=off (native 120Hz always, product default); 24..90=experiment-only pacing
extern "C" volatile uint32_t opd2515_ui_vrr_en     = 0u; // 0=obey vsync-fixed, 1=expose 24..hz VRR range
extern "C" volatile uint64_t opd2515_ui_touch_abs;
extern "C" volatile uint64_t opd2515_ui_hid_abs;
extern "C" void opd2515_video_get_hwmon(uint8_t *outReady, uint8_t *outPowered, uint8_t *outSuspended,
                                        uint32_t *outDecSessions, uint32_t *outEncSessions,
                                        uint64_t *outFramesOut, uint64_t *outErrors, uint32_t *outCbFsr);

extern "C" uint32_t opd2515_disp_idle_pace_ns(uint64_t nowAbs) {
    uint32_t fps = __atomic_load_n(&opd2515_fb_idle_fps, __ATOMIC_RELAXED);
    if (fps < 15u || fps >= 120u) return 0u;
    const uint64_t touchAbs = __atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE);
    const uint64_t hidAbs   = __atomic_load_n(&opd2515_ui_hid_abs, __ATOMIC_ACQUIRE);
    auto recent = [&](uint64_t t, uint64_t ms) -> bool {
        if (t == 0ULL || nowAbs <= t) return false;
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(nowAbs - t, &ns);
        return ns < ms * NSEC_PER_MSEC;
    };
    if (recent(touchAbs, 800ULL) || recent(hidAbs, 800ULL)) return 0u;
    uint32_t dec = 0u, enc = 0u;
    opd2515_video_get_hwmon(nullptr, nullptr, nullptr, &dec, &enc, nullptr, nullptr, nullptr);
    if ((dec > 0u || enc > 0u) && fps < 60u) fps = 60u;
    const uint32_t periodNs = 1000000000u / fps;
    // Wake ~4.17 ms (half a 120 Hz TE) before target so DPU latches cleanly on the exact harmonic TE.
    return (periodNs > 5000000u) ? (periodNs - 4166667u) : 0u;
}
extern "C" void opd2515_psci_idle_set_ui_until(uint64_t abs_deadline);

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    if (event < 6) native_legacy_vsync_events[event] = native_legacy_vsync_events[event] + 1;
    native_legacy_vsync_hz = hz;
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface) {
    if (accepted) {
        native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
        // Keep swap accounting below, but never signal UI activity while asleep.
        if (!opd2515_buttons_is_screen_off()) {
            const uint64_t nowAbs = mach_absolute_time();
            __atomic_store_n(&opd2515_ui_swap_abs, nowAbs, __ATOMIC_RELEASE);
            // Only mark fast-swap / suppress PSCI C4 on sustained high-cadence swaps (>= ~55 Hz, e.g. scrolling/120Hz bench),
            // so low-rate background animations (4-30 Hz Electron/cursor) never mask all 8 cores' C4 residency.
            static uint64_t sPrevSwapAbs = 0ULL;
            static uint32_t sFastSwapStreak = 0u;
            uint64_t deltaNs = 0ULL;
            if (sPrevSwapAbs != 0ULL && nowAbs > sPrevSwapAbs) {
                absolutetime_to_nanoseconds(nowAbs - sPrevSwapAbs, &deltaNs);
            }
            sPrevSwapAbs = nowAbs;
            if (deltaNs > 0ULL && deltaNs <= 18ULL * NSEC_PER_MSEC) {
                if (sFastSwapStreak < 16u) sFastSwapStreak++;
                if (sFastSwapStreak >= 3u) {
                    __atomic_store_n(&opd2515_ui_fast_swap_abs, nowAbs, __ATOMIC_RELEASE);
                    if (__atomic_load_n(&opd2515_ui_swap_mask, __ATOMIC_ACQUIRE) != 0u) {
                        uint64_t uiHold = 0ULL;
                        nanoseconds_to_absolutetime(20ULL * NSEC_PER_MSEC, &uiHold);
                        opd2515_psci_idle_set_ui_until(nowAbs + uiHold);
                    }
                }
            } else {
                sFastSwapStreak = 0u;
            }
        }
    } else {
        native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
        native_legacy_rej_reason = reason;
    }
    uint32_t call = native_legacy_swap_validation_calls;
    native_legacy_swap_validation_calls = call + 1;
    native_legacy_swap_validation_result = accepted;
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
    if (accepted && native_legacy_swap_accepted_count <= 4) {
        IOLog("OPD2515-FB: swap accepted #%u reason=%u surf=%p\n",
              native_legacy_swap_accepted_count, reason, surface);
    } else if (!accepted && native_legacy_swap_rejected_count <= 8) {
        IOLog("OPD2515-FB: swap REJECTED #%u reason=%u surf=%p (%llux%llu fmt=0x%llx planes=%llu stride=%llu alloc=%llu len=%llu)\n",
              native_legacy_swap_rejected_count, reason, surface,
              (unsigned long long)native_legacy_rej_surface[0],
              (unsigned long long)native_legacy_rej_surface[1],
              (unsigned long long)native_legacy_rej_surface[2],
              (unsigned long long)native_legacy_rej_surface[3],
              (unsigned long long)native_legacy_rej_surface[4],
              (unsigned long long)native_legacy_rej_surface[5],
              (unsigned long long)native_legacy_rej_surface[6]);
    }
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    native_legacy_copy_bytes_last = bytes;
    native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_last = ticks;
    native_legacy_copy_sum = native_legacy_copy_sum + ticks;
    if (ticks > native_legacy_copy_max) native_legacy_copy_max = ticks;
}

void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    uint32_t call = native_legacy_transfer_calls;
    native_legacy_transfer_calls = call + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (call < 4 || status != kIOReturnSuccess) {
        if (call < 12) {
            IOLog("OPD2515-FB: transfer #%u status=0x%x bytes=%llu\n",
                  call + 1, (unsigned)status, (unsigned long long)bytes);
        }
    }
}

bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
}

void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status = (uint32_t)status;
    native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
}

void native_legacy_retirement_observed(IOService *display) {
    (void)display;
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}

void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
    OSSerialize *xml = OSSerialize::withCapacity(2048);
    if (xml && display->serializeProperties(xml)) {
        unsigned size = xml->getLength();
        if (size >= sizeof(native_legacy_properties)) size = sizeof(native_legacy_properties) - 1;
        memcpy(native_legacy_properties, xml->text(), size);
        native_legacy_properties[size] = 0;
        native_legacy_properties_length = size;
    }
    OSSafeReleaseNULL(xml);
}

void native_legacy_client_enter(task_t task, uint32_t type) {
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (client) strlcpy(native_legacy_client_class, client->getMetaClass()->getClassName(), sizeof(native_legacy_client_class));
    if (native_legacy_client_calls <= 8) {
        IOLog("OPD2515-FB: client #%u pid=%d type=%u class=%s status=0x%x\n",
              native_legacy_client_calls, native_legacy_client_pid, native_legacy_client_type,
              client ? native_legacy_client_class : "(null)", (unsigned)status);
    }
    native_legacy_client_checkpoint();
}

static uint64_t ticksToUs(uint64_t ticks) {
    // cntpct_el0 runs at 19.2 MHz on SM8845P -> us = ticks * 10 / 192
    return (ticks * 10ULL) / 192ULL;
}

namespace {

struct FbSnapReq {
    bool     isSnap;
    uint32_t scale;
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
};

struct FbSnapScratch {
    uint16_t row565[opd2515_fbsnap::kMaxRowPixels];
    uint8_t  rleRow[opd2515_fbsnap::kMaxRowPixels * 2u + 32u];
    uint8_t  chunk[opd2515_fbsnap::kChunkRawMax];
    char     b64[256];
    char     line[320];
};

static volatile uint32_t gFbSnapBusy = 0u;
static FbSnapReq gFbSnapReq = {};

static uint32_t parseUintArgs(const char *s, uint32_t *out, uint32_t maxN) {
    uint32_t n = 0u;
    while (*s && n < maxN) {
        while (*s == ' ' || *s == '\t' || *s == ',') ++s;
        if (*s < '0' || *s > '9') break;
        uint32_t v = 0u;
        while (*s >= '0' && *s <= '9') {
            v = v * 10u + static_cast<uint32_t>(*s - '0');
            ++s;
        }
        out[n++] = v;
    }
    return n;
}

static bool waitUsbconBackpressure() {
    for (uint32_t waited = 0u; waited < 2000u; ++waited) {
        if (sm8845_usbcon_ring_pending() <= 65536u) return true;
        IOSleep(5);
    }
    return false;
}

static void emitSnapChunk(FbSnapScratch *sc, uint32_t seq, uint32_t chunkLen) {
    waitUsbconBackpressure();
    opd2515_fbsnap::base64Encode(sc->chunk, chunkLen, sc->b64, sizeof(sc->b64));
    int len = snprintf(sc->line, sizeof(sc->line), "[fb-snap] D %u %s\r\n", seq, sc->b64);
    if (len > 0 && static_cast<size_t>(len) < sizeof(sc->line)) {
        sm8845_usbcon_write_atomic(sc->line, static_cast<uint32_t>(len));
    }
}

static void fbSnapWorker(void *, wait_result_t) {
    const FbSnapReq req = gFbSnapReq;
    const uint64_t t0 = mach_absolute_time();

    // Safely snapshot live DPU13 direct-scanout surface into bootMapping (no-op in CPU GOP mode).
    native_legacy_direct_snapshot();

    const uint8_t *fb = reinterpret_cast<const uint8_t *>(native_legacy_gop_virtual);
    const uint32_t fbW = native_legacy_gop_width;
    const uint32_t fbH = native_legacy_gop_height;
    const uint64_t fbBytes = native_legacy_gop_bytes;
    uint32_t stride = fbW * 4u;
    PE_Video video = {};
    if (!PE_current_console(&video) && video.v_rowBytes >= stride) {
        stride = static_cast<uint32_t>(video.v_rowBytes);
    }
    const uint32_t flips = native_legacy_direct[0] + native_legacy_transfer_calls;

    if (!fb || !fbW || !fbH || fbBytes < static_cast<uint64_t>(stride) * fbH) {
        sm8845_usbcon_printf("\r\n[%s] ERR framebuffer not mapped (va=%p %ux%u bytes=%llu)\r\n",
                             req.isSnap ? "fb-snap" : "fb-hash", fb, fbW, fbH,
                             (unsigned long long)fbBytes);
        __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    if (!req.isSnap) {
        uint32_t rx = req.x, ry = req.y, rw = req.w, rh = req.h;
        if (!rw || !rh) { rx = 0u; ry = 0u; rw = fbW; rh = fbH; }
        if (rx < fbW && ry < fbH) {
            if (rw > fbW - rx) rw = fbW - rx;
            if (rh > fbH - ry) rh = fbH - ry;
        }
        const opd2515_fbsnap::HashResult hr =
            opd2515_fbsnap::computeRoiHash(fb, stride, fbW, fbH, rx, ry, rw, rh);
        const uint64_t ms = ticksToUs(mach_absolute_time() - t0) / 1000ULL;
        sm8845_usbcon_printf(
            "\r\n[fb-hash] roi=%u,%u,%u,%u hash=0x%016llx luma=%u samples=%u step=%u flip=%u ms=%llu\r\n",
            rx, ry, rw, rh, (unsigned long long)hr.hash, hr.luma, hr.samples, hr.step, flips,
            (unsigned long long)ms);
        __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    opd2515_fbsnap::SnapGeom g = {};
    if (!opd2515_fbsnap::computeGeom(fbW, fbH, req.scale, req.x, req.y, req.w, req.h, g)) {
        sm8845_usbcon_printf("\r\n[fb-snap] ERR invalid geometry scale=%u roi=%u,%u,%u,%u (fb=%ux%u)\r\n",
                             req.scale, req.x, req.y, req.w, req.h, fbW, fbH);
        __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    FbSnapScratch *sc = static_cast<FbSnapScratch *>(IOMallocData(sizeof(FbSnapScratch)));
    if (!sc) {
        sm8845_usbcon_printf("\r\n[fb-snap] ERR no memory\r\n");
        __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    sm8845_usbcon_printf(
        "\r\n[fb-snap] BEGIN ver=%u fmt=rgb565_rle16 w=%u h=%u scale=%u roi=%u,%u,%u,%u flip=%u\r\n",
        opd2515_fbsnap::kProtoVersion, g.outW, g.outH, g.scale, g.x, g.y, g.w, g.h, flips);

    uint32_t crc = 0xffffffffu;
    uint32_t totalBytes = 0u;
    uint32_t seq = 0u;
    uint32_t chunkLen = 0u;
    bool ok = true;

    for (uint32_t oy = 0u; oy < g.outH; ++oy) {
        opd2515_fbsnap::sampleRowToRgb565(fb, stride, g, oy, sc->row565);
        const size_t rn = opd2515_fbsnap::encodeRle16Row(sc->row565, g.outW, sc->rleRow, sizeof(sc->rleRow));
        if (rn == 0u) { ok = false; break; }
        crc = opd2515_fbsnap::crc32Update(crc, sc->rleRow, rn);
        totalBytes += static_cast<uint32_t>(rn);
        size_t off = 0u;
        while (off < rn) {
            const size_t space = opd2515_fbsnap::kChunkRawMax - chunkLen;
            const size_t take = (rn - off) < space ? (rn - off) : space;
            memcpy(sc->chunk + chunkLen, sc->rleRow + off, take);
            chunkLen += static_cast<uint32_t>(take);
            off += take;
            if (chunkLen == opd2515_fbsnap::kChunkRawMax) {
                emitSnapChunk(sc, seq++, chunkLen);
                chunkLen = 0u;
            }
        }
    }
    if (ok && chunkLen > 0u) {
        emitSnapChunk(sc, seq++, chunkLen);
    }

    const uint64_t ms = ticksToUs(mach_absolute_time() - t0) / 1000ULL;
    waitUsbconBackpressure();
    if (ok) {
        sm8845_usbcon_printf("[fb-snap] END seqs=%u bytes=%u crc32=%08x ms=%llu\r\n",
                             seq, totalBytes, opd2515_fbsnap::crc32Final(crc), (unsigned long long)ms);
    } else {
        sm8845_usbcon_printf("[fb-snap] ERR encode failed\r\n");
    }

    IOFreeData(sc, sizeof(FbSnapScratch));
    __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static void launchFbSnapJob(bool isSnap, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gFbSnapBusy, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("\r\n[%s] BUSY\r\n", isSnap ? "fb-snap" : "fb-hash");
        return;
    }
    gFbSnapReq = { isSnap, scale, x, y, w, h };
    thread_t th = nullptr;
    if (kernel_thread_start(fbSnapWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gFbSnapBusy, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[%s] ERR thread start failed\r\n", isSnap ? "fb-snap" : "fb-hash");
    }
}

}  // namespace

static void opd2515_fb_usbcon_report(void) {
    uint64_t cn = native_legacy_copy_n;
    uint64_t avgUs = cn ? ticksToUs(native_legacy_copy_sum / cn) : 0;
    uint64_t lastUs = ticksToUs(native_legacy_copy_last);
    uint64_t maxUs = ticksToUs(native_legacy_copy_max);
    sm8845_usbcon_printf(
          "\r\n[usbcon] fb: stage=%u vdisp=%u clients=%u(last pid=%d st=0x%x) vsync=%u/%u/%u/%u/%u(%uHz) swaps=%u/%u(rej=%u) xfer=%u(st=0x%x) retire=%u frames=%u eth=%d\r\n",
          native_legacy_stage, native_legacy_v_display,
          native_legacy_client_calls, native_legacy_client_pid,
          (unsigned)native_legacy_client_status,
          native_legacy_vsync_events[0], native_legacy_vsync_events[1],
          native_legacy_vsync_events[2], native_legacy_vsync_events[3],
          native_legacy_vsync_events[4], native_legacy_vsync_hz,
          native_legacy_swap_accepted_count, native_legacy_swap_rejected_count,
          native_legacy_rej_reason,
          native_legacy_transfer_calls, (unsigned)native_legacy_transfer_status,
          native_legacy_retirement_calls, native_legacy_frame_count,
          opd2515_ethernet_state);
    sm8845_usbcon_printf(
          "[usbcon] fb5c: copy(n=%llu last=%lluus avg=%lluus max=%lluus) fence(wait=%u to=%u dWait=%u dMax=%uus) blank(tot=%u sup=%u) fmt(bgra=%u dir=%u cpu=%u) cfg(dir=%u fence=%u noblank=%u wake=%u diff=%u)\r\n",
          (unsigned long long)cn, (unsigned long long)lastUs, (unsigned long long)avgUs, (unsigned long long)maxUs,
          opd2515_fb_fence_waits, opd2515_fb_fence_timeouts,
          native_legacy_direct[9], native_legacy_direct[11],
          native_legacy_swapstat[8], opd2515_fb_blank_suppressed,
          native_legacy_formats[0], native_legacy_formats[5], native_legacy_formats[8],
          opd2515_fb_direct_enable, opd2515_fb_cpu_fence_wait, opd2515_fb_noblank, opd2515_fb_auto_wake, opd2515_fb_diff_mode);
}

// 0 = off, 1 = light (FPS/P50/P99/scan_ovl, skips sampleSurfaceDigest), 2 = full (+distinct_fps/in2photon)
volatile uint32_t opd2515_fb_perf_active = 0;

namespace {

struct FbPerfState {
    uint64_t winStartUs;
    uint64_t lastLatchUs;
    uint64_t lastHash;
    uint32_t hasLastHash;
    uint32_t flips;
    uint32_t distinct;
    uint32_t idleGaps;
    uint32_t jank12ms;
    uint32_t jank16ms;
    uint32_t pendingTimeouts;
    uint32_t fenceMaxUs;
    uint32_t latchMaxUs;
    uint32_t baseIntfFrame;
    uint32_t baseScanOvl;
    uint32_t baseLagLate;
    uint32_t baseDrop;
    uint32_t dtHist[opd2515_power::kFbDtBins];
    uint32_t in2pHist[opd2515_power::kFbIn2pBins];
};

static FbPerfState gFbPerf = {};

static uint64_t fbPerfNowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static uint32_t fbReadLagLate() {
    return native_legacy_frame_lag[3] + native_legacy_frame_lag[4] +
           native_legacy_frame_lag[5] + native_legacy_frame_lag[6];
}

__attribute__((noinline))
static uint32_t fbPerfApplyMode(uint32_t mode) {
    if (mode > 2u) mode = 2u;
    __atomic_store_n(&opd2515_fb_perf_active, 0u, __ATOMIC_RELEASE);
    if (mode == 0u) {
        return 0u;
    }
    IODelay(50);
    memset(&gFbPerf, 0, sizeof(gFbPerf));
    Opd2515DpuTelemetry dt = {};
    opd2515_dpu_get_telemetry(&dt);
    gFbPerf.winStartUs    = fbPerfNowUs();
    gFbPerf.baseIntfFrame = dt.intfFrame;
    gFbPerf.baseScanOvl   = native_legacy_scan_return[2];
    gFbPerf.baseLagLate   = fbReadLagLate();
    gFbPerf.baseDrop      = native_legacy_swap_timeouts + native_legacy_swap_rejected_count;
    __atomic_store_n(&opd2515_fb_perf_active, mode, __ATOMIC_RELEASE);
    return dt.intfFrame;
}

__attribute__((noinline))
static void fbPerfReset(uint32_t mode = 2u) {
    const uint32_t intf = fbPerfApplyMode(mode);
    sm8845_usbcon_printf("\r\n[fb] perf: reset ok (intf=%u mode=%u)\r\n", intf, mode > 2u ? 2u : mode);
}

__attribute__((noinline))
static void fbPerfDump() {
    const uint64_t now = fbPerfNowUs();
    const uint64_t winMs = (gFbPerf.winStartUs && now > gFbPerf.winStartUs) ? ((now - gFbPerf.winStartUs) / 1000ULL) : 0ULL;
    Opd2515DpuTelemetry dt = {};
    opd2515_dpu_get_telemetry(&dt);
    const uint32_t intfDelta = dt.intfFrame - gFbPerf.baseIntfFrame;
    const uint32_t scanOvl   = native_legacy_scan_return[2] - gFbPerf.baseScanOvl;
    const uint32_t lagLate   = fbReadLagLate() - gFbPerf.baseLagLate;
    const uint32_t dropCnt   = (native_legacy_swap_timeouts + native_legacy_swap_rejected_count) - gFbPerf.baseDrop + gFbPerf.pendingTimeouts;
    const uint32_t p50Us     = opd2515_power::fbHistPercentileUs(gFbPerf.dtHist, opd2515_power::kFbDtBins, opd2515_power::kFbDtBucketUs, 50u);
    const uint32_t p95Us     = opd2515_power::fbHistPercentileUs(gFbPerf.dtHist, opd2515_power::kFbDtBins, opd2515_power::kFbDtBucketUs, 95u);
    const uint32_t p99Us     = opd2515_power::fbHistPercentileUs(gFbPerf.dtHist, opd2515_power::kFbDtBins, opd2515_power::kFbDtBucketUs, 99u);
    const uint32_t in2p95Us  = opd2515_power::fbHistPercentileUs(gFbPerf.in2pHist, opd2515_power::kFbIn2pBins, 1000u, 95u);
    const uint32_t fps10     = opd2515_power::fbFpsTenths(gFbPerf.flips, winMs);
    const uint32_t dfps10    = opd2515_power::fbFpsTenths(gFbPerf.distinct, winMs);
    sm8845_usbcon_printf(
        "\r\n[fb] perf: active=%u win=%llums flips=%u distinct=%u distinct_fps=%u.%u intf=%u fps=%u.%u "
        "frame_p50_ms=%u.%02u frame_p95_ms=%u.%02u fps_p99_ms=%u.%02u idle_gaps=%u jank12ms=%u jank16ms=%u "
        "lag_late=%u fence_max_us=%u latch_max_us=%u in2photon_p95_ms=%u.%02u scan_ovl=%u drop=%u cb3_fsr=0x%x\r\n",
        __atomic_load_n(&opd2515_fb_perf_active, __ATOMIC_RELAXED),
        (unsigned long long)winMs, gFbPerf.flips, gFbPerf.distinct, dfps10 / 10u, dfps10 % 10u,
        intfDelta, fps10 / 10u, fps10 % 10u,
        p50Us / 1000u, (p50Us % 1000u) / 10u,
        p95Us / 1000u, (p95Us % 1000u) / 10u,
        p99Us / 1000u, (p99Us % 1000u) / 10u,
        gFbPerf.idleGaps, gFbPerf.jank12ms, gFbPerf.jank16ms,
        lagLate, gFbPerf.fenceMaxUs, gFbPerf.latchMaxUs,
        in2p95Us / 1000u, (in2p95Us % 1000u) / 10u,
        scanOvl, dropCnt, dt.cb3Fsr);
}

} // namespace

extern "C" __attribute__((noinline))
uint32_t opd2515_fb_perf_get_snapshot(uint16_t *outFpsX10,
                                      uint16_t *outDistinctFpsX10,
                                      uint32_t *outP50Us,
                                      uint32_t *outP99Us,
                                      uint32_t *outIn2p95Us,
                                      uint32_t *outScanOvl) {
    const uint32_t active = __atomic_load_n(&opd2515_fb_perf_active, __ATOMIC_RELAXED);
    const uint64_t now = fbPerfNowUs();
    const uint64_t winMs = (gFbPerf.winStartUs && now > gFbPerf.winStartUs)
                               ? ((now - gFbPerf.winStartUs) / 1000ULL)
                               : 0ULL;
    const uint32_t scanOvl  = native_legacy_scan_return[2] - gFbPerf.baseScanOvl;
    const uint32_t p50Us    = opd2515_power::fbHistPercentileUs(gFbPerf.dtHist, opd2515_power::kFbDtBins, opd2515_power::kFbDtBucketUs, 50u);
    const uint32_t p99Us    = opd2515_power::fbHistPercentileUs(gFbPerf.dtHist, opd2515_power::kFbDtBins, opd2515_power::kFbDtBucketUs, 99u);
    const uint32_t in2p95Us = opd2515_power::fbHistPercentileUs(gFbPerf.in2pHist, opd2515_power::kFbIn2pBins, 1000u, 95u);
    uint32_t fps10  = opd2515_power::fbFpsTenths(gFbPerf.flips, winMs);
    uint32_t dfps10 = opd2515_power::fbFpsTenths(gFbPerf.distinct, winMs);
    if (fps10 > 65535u) fps10 = 65535u;
    if (dfps10 > 65535u) dfps10 = 65535u;
    if (outFpsX10)         *outFpsX10         = static_cast<uint16_t>(fps10);
    if (outDistinctFpsX10) *outDistinctFpsX10 = static_cast<uint16_t>(dfps10);
    if (outP50Us)          *outP50Us          = p50Us;
    if (outP99Us)          *outP99Us          = p99Us;
    if (outIn2p95Us)       *outIn2p95Us       = in2p95Us;
    if (outScanOvl)        *outScanOvl        = scanOvl;
    return active;
}

extern "C" uint32_t opd2515_fb_perf_get_mode(void) {
    return __atomic_load_n(&opd2515_fb_perf_active, __ATOMIC_RELAXED);
}

extern "C" void opd2515_fb_perf_set_mode(uint32_t mode) {
    (void)fbPerfApplyMode(mode);
}

extern "C" void opd2515_fb_perf_on_latch(uint64_t latchUs, uint32_t fenceWaitUs, uint32_t latchUsDur,
                                         uint64_t contentHash, bool pendingTimeout, bool readErr) {
    const uint32_t mode = __atomic_load_n(&opd2515_fb_perf_active, __ATOMIC_ACQUIRE);
    if (mode == 0u) return;
    if (pendingTimeout) {
        gFbPerf.pendingTimeouts++;
        gFbPerf.lastLatchUs = 0;
        return;
    }
    gFbPerf.flips++;
    if (fenceWaitUs > gFbPerf.fenceMaxUs) gFbPerf.fenceMaxUs = fenceWaitUs;
    if (latchUsDur > gFbPerf.latchMaxUs)  gFbPerf.latchMaxUs = latchUsDur;
    if (mode >= 2u && !readErr && (!gFbPerf.hasLastHash || contentHash != gFbPerf.lastHash)) {
        gFbPerf.distinct++;
        gFbPerf.lastHash = contentHash;
        gFbPerf.hasLastHash = 1u;
        // Record Input-to-Photon latency if a HID event was injected recently (< 64 ms)
        uint64_t injUs = __atomic_load_n(&opd2515_last_hid_inject_us, __ATOMIC_ACQUIRE);
        if (injUs != 0ULL && latchUs > injUs && (latchUs - injUs) < 64000ULL) {
            if (__atomic_compare_exchange_n(&opd2515_last_hid_inject_us, &injUs, 0ULL, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                gFbPerf.in2pHist[opd2515_power::fbIn2pToBin(static_cast<uint32_t>(latchUs - injUs))]++;
            }
        }
    }
    if (gFbPerf.lastLatchUs != 0 && latchUs > gFbPerf.lastLatchUs) {
        uint64_t dt = latchUs - gFbPerf.lastLatchUs;
        if (dt > opd2515_power::kFbIdleGapUs) {
            gFbPerf.idleGaps++;
        } else {
            uint32_t dt32 = static_cast<uint32_t>(dt);
            gFbPerf.dtHist[opd2515_power::fbDtToBin(dt32)]++;
            if (dt32 > 12000u) gFbPerf.jank12ms++;
            if (dt32 > 16667u) gFbPerf.jank16ms++;
        }
    }
    gFbPerf.lastLatchUs = latchUs;
}

static int opd2515FbUsbconCmd(const char *line) {
    if (strncmp(line, "fb ", 3) != 0) return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (strcmp(arg, "help") == 0) {
        sm8845_usbcon_printf(
            "\r\n[fb] commands:\r\n"
            "  fb               - print framebuffer, copy latency, GPU fence & anti-blank status\r\n"
            "  fb stats         - print detailed swapstat & format counters\r\n"
            "  fb direct <0|1>  - toggle DPU 13.0 zero-copy direct flips vs CPU copy (default 1)\r\n"
            "  fb fence <0|1>   - toggle GPU fence wait before CPU GOP copy (default 1)\r\n"
            "  fb noblank <0|1> - toggle suppressing macOS idle blank-to-black swaps (default 1)\r\n"
            "  fb wake <0|1>    - toggle auto HID wake pulse on suppressed blank swap (default 1)\r\n"
            "  fb diff <0|1>    - toggle differential CPU GOP copy (default 0)\r\n"
            "  fb hash [x y w h]          - fast <2ms 64-bit visual fingerprint & luma of full screen or ROI\r\n"
            "  fb snap [scale] [x y w h]  - safe zero-dep RGB565+RLE16 snapshot over serial (default scale=4)\r\n"
            "  fb perf [reset|dump|stop]  - zero-overhead O(1) 120Hz frame histogram + distinct_fps + jank\r\n");
        return 1;
    }
    if (strcmp(arg, "status") == 0) {
        opd2515_fb_usbcon_report();
        return 1;
    }
    if (strcmp(arg, "stats") == 0) {
        sm8845_usbcon_printf(
            "\r\n[fb] formats: bgra=%u cmp=%u half=%u rej=%u(0x%x) direct=%u gpuBgra=%u gpuHalf=%u cpuBgra=%u cpuHalf=%u\r\n"
            "[fb] swapstat: val=%u kick=%u busy=%u notrdy=%u nohead=%u dref=%u fwait=%u copy=%u blank=%u flip=%u latch=%u maxQ=%u\r\n"
            "[fb] direct: flips=%u maps=%u mapErr=%u latch50=%u lMax=%uus fwaits=%u fsum=%uus fmax=%uus f250ms=%u f8ms=%u\r\n"
            "[fb] rej3: r0=(%u,%u,%u,%u) r1=(%u,%u,%u,%u) opt=(0x%x,0x%x,0x%x) dim=(%ux%u)\r\n",
            native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2],
            native_legacy_formats[3], native_legacy_formats[4], native_legacy_formats[5],
            native_legacy_formats[6], native_legacy_formats[7], native_legacy_formats[8], native_legacy_formats[9],
            native_legacy_swapstat[0], native_legacy_swapstat[1], native_legacy_swapstat[2],
            native_legacy_swapstat[3], native_legacy_swapstat[4], native_legacy_swapstat[5],
            native_legacy_swapstat[6], native_legacy_swapstat[7], native_legacy_swapstat[8],
            native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[15],
            native_legacy_direct[0], native_legacy_direct[1], native_legacy_direct[2],
            native_legacy_direct[3], native_legacy_direct[4],
            native_legacy_direct[9], native_legacy_direct[10], native_legacy_direct[11],
            native_legacy_direct[12], native_legacy_direct[13],
            native_legacy_rej_geom[0], native_legacy_rej_geom[1], native_legacy_rej_geom[2], native_legacy_rej_geom[3],
            native_legacy_rej_geom[4], native_legacy_rej_geom[5], native_legacy_rej_geom[6], native_legacy_rej_geom[7],
            native_legacy_rej_geom[8], native_legacy_rej_geom[9], native_legacy_rej_geom[10],
            native_legacy_rej_geom[11], native_legacy_rej_geom[12]);
        return 1;
    }
    if (strncmp(arg, "idle_fps", 8) == 0 && (arg[8] == '\0' || arg[8] == ' ')) {
        const char *p = arg + 8;
        while (*p == ' ') p++;
        if (*p != '\0') {
            uint32_t v = 0u;
            while (*p >= '0' && *p <= '9') { v = v * 10u + static_cast<uint32_t>(*p - '0'); p++; }
            if (v == 0u || (v >= 24u && v <= 90u)) {
                __atomic_store_n(&opd2515_fb_idle_fps, v, __ATOMIC_RELEASE);
            }
        }
        sm8845_usbcon_printf("\r\n[fb] idle_fps=%u (0=off/120Hz, 24..90=non-touch pacing)\r\n",
                             __atomic_load_n(&opd2515_fb_idle_fps, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "vrr", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
        const char *p = arg + 3;
        while (*p == ' ') p++;
        if (*p == '0' || strcmp(p, "off") == 0) __atomic_store_n(&opd2515_ui_vrr_en, 0u, __ATOMIC_RELEASE);
        else if (*p == '1' || strcmp(p, "on") == 0) __atomic_store_n(&opd2515_ui_vrr_en, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] vrr=%u (takes effect on next refresh-property update)\r\n",
                             __atomic_load_n(&opd2515_ui_vrr_en, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "direct ", 7) == 0) {
        uint32_t v = (arg[7] == '0') ? 0u : 1u;
        __atomic_store_n(&opd2515_fb_direct_enable, v, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] direct_enable=%u\r\n", v);
        return 1;
    }
    if (strncmp(arg, "fence ", 6) == 0) {
        uint32_t v = (arg[6] == '0') ? 0u : 1u;
        __atomic_store_n(&opd2515_fb_cpu_fence_wait, v, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] cpu_fence_wait=%u\r\n", v);
        return 1;
    }
    if (strncmp(arg, "noblank ", 8) == 0) {
        uint32_t v = (arg[8] == '0') ? 0u : 1u;
        __atomic_store_n(&opd2515_fb_noblank, v, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] noblank=%u\r\n", v);
        return 1;
    }
    if (strncmp(arg, "wake ", 5) == 0) {
        uint32_t v = (arg[5] == '0') ? 0u : 1u;
        __atomic_store_n(&opd2515_fb_auto_wake, v, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] auto_wake=%u\r\n", v);
        return 1;
    }
    if (strncmp(arg, "diff ", 5) == 0) {
        uint32_t v = (arg[5] == '0') ? 0u : 1u;
        __atomic_store_n(&opd2515_fb_diff_mode, v, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[fb] diff_mode=%u\r\n", v);
        return 1;
    }
    if (strcmp(arg, "hash") == 0 || strncmp(arg, "hash ", 5) == 0) {
        uint32_t vals[4] = {};
        uint32_t n = (arg[4] == ' ') ? parseUintArgs(arg + 5, vals, 4u) : 0u;
        if (n == 4u) launchFbSnapJob(false, 1u, vals[0], vals[1], vals[2], vals[3]);
        else launchFbSnapJob(false, 1u, 0u, 0u, 0u, 0u);
        return 1;
    }
    if (strcmp(arg, "snap") == 0 || strncmp(arg, "snap ", 5) == 0) {
        uint32_t vals[5] = {};
        uint32_t n = (arg[4] == ' ') ? parseUintArgs(arg + 5, vals, 5u) : 0u;
        if (n >= 5u) launchFbSnapJob(true, vals[0], vals[1], vals[2], vals[3], vals[4]);
        else if (n >= 1u) launchFbSnapJob(true, vals[0], 0u, 0u, 0u, 0u);
        else launchFbSnapJob(true, 4u, 0u, 0u, 0u, 0u);
        return 1;
    }
    if (strcmp(arg, "perf") == 0 || strcmp(arg, "perf dump") == 0) {
        fbPerfDump();
        return 1;
    }
    if (strcmp(arg, "perf reset") == 0) {
        fbPerfReset(2u);
        return 1;
    }
    if (strcmp(arg, "perf light") == 0) {
        fbPerfReset(1u);
        return 1;
    }
    if (strcmp(arg, "perf stop") == 0) {
        __atomic_store_n(&opd2515_fb_perf_active, 0u, __ATOMIC_RELEASE);
        fbPerfDump();
        return 1;
    }
    sm8845_usbcon_printf("\r\n[fb] unknown subcommand; try 'fb help'\r\n");
    return 1;
}

__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping, uint32_t width, uint32_t height) {
    if ((uintptr_t)object != native_legacy_object) panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map = (uintptr_t)mapping;
    native_legacy_gop_virtual = mapping->getVirtualAddress();
    native_legacy_gop_physical = mapping->getPhysicalAddress();
    native_legacy_gop_bytes = mapping->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled = 0;
    PE_parse_boot_argn("offline-legacy-unit-scale", &enabled, sizeof(enabled));
    if (!enabled) return true;
    native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
    native_legacy_unit_scale_status = 1;
    unsigned phase = 0;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    PE_Video video = {};
    if (enabled < 1 || enabled > 3 || phase != 4 || unitScaleChosen || PE_current_console(&video) ||
        video.v_width != width || video.v_height != height || video.v_rotate ||
        mapping->getPhysicalAddress() != video.v_baseAddr) {
        return false;
    }
    unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!unitScaleChosen ||
        !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
        !publishOrMatchWord(unitScaleChosen, "display-rotation", video.v_rotate, unitRotationAdded)) {
        finishUnitScalePolicy(false);
        return false;
    }
    OSData *scale = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-scale"));
    OSData *rotation = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale = 0, actualRotation = 0;
    if (!scale || !rotation || scale->getLength() != 4 || rotation->getLength() != 4) {
        finishUnitScalePolicy(false);
        return false;
    }
    memcpy(&actualScale, scale->getBytesNoCopy(), 4);
    memcpy(&actualRotation, rotation->getBytesNoCopy(), 4);
    native_legacy_chosen_scale = actualScale;
    native_legacy_chosen_rotation = actualRotation;
    native_legacy_unit_scale_status = (actualScale == enabled && actualRotation == video.v_rotate) ? 0 : 2;
    if (native_legacy_unit_scale_status) {
        finishUnitScalePolicy(false);
        return false;
    }
    return true;
}

__attribute__((noreturn, noinline)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)object;
    native_legacy_guard_caller = (uintptr_t)caller;
    panic("NativeLegacyDisplay: unimplemented leaf=%u caller=%llx stage=%u PM=%u",
          slot, (uint64_t)(uintptr_t)caller, native_legacy_stage, native_legacy_pm_stage);
}

void native_legacy_display_probe(void) {
    if (native_legacy_stage) return;
    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_legacy_display_checkpoint(); return; }
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
    native_legacy_meta_status = OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status) { native_legacy_display_checkpoint(); return; }
    PE_Video video = {};
    native_legacy_stage = 2;
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
        video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) {
        native_legacy_display_checkpoint();
        return;
    }
    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) { native_legacy_display_checkpoint(); return; }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = (display->metaCast("IOMobileFramebufferLegacy") &&
                                  display->metaCast("IOMobileFramebuffer") &&
                                  display->metaCast("IOService"));
    native_legacy_stage = 3;
    native_legacy_init_result = display->init();
    unsigned phase = 1;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
        pendingLegacyDisplay = display;
        return;
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}

namespace {
void busyReport(void *, wait_result_t) {
    char last[320] = "";
    for (unsigned round = 1; round <= 12; ++round) {
        IOSleep(5000);
        IOService *root = IOService::getServiceRoot();
        const UInt32 busy = root ? root->getBusyState() : 0;
        char line[320];
        int at = snprintf(line, sizeof line, "OPD2515-IOKit busy=%u:", (unsigned)busy);
        unsigned shown = 0;
        if (busy) {
            if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
                while (OSObject *object = it->getNextObject()) {
                    IOService *service = OSDynamicCast(IOService, object);
                    if (!service || !service->getBusyState()) continue;
                    bool busyChild = false;
                    if (OSIterator *children = service->getChildIterator(gIOServicePlane)) {
                        while (OSObject *child = children->getNextObject()) {
                            IOService *c = OSDynamicCast(IOService, child);
                            if (c && c->getBusyState()) { busyChild = true; break; }
                        }
                        children->release();
                    }
                    if (busyChild) continue;
                    if (at < (int)sizeof line - 2) {
                        at += snprintf(line + at, sizeof line - (size_t)at, " %s(%s,%u,%c)",
                                       service->getName(),
                                       service->getMetaClass()->getClassName(),
                                       (unsigned)service->getBusyState(),
                                       (service->getState() & kIOServiceMatchedState) ? 'm' : '-');
                    }
                    if (++shown >= 6) break;
                }
                it->release();
            }
        }
        if (strcmp(line, last)) {
            IOLog("%s\n", line);
            strlcpy(last, line, sizeof last);
        }
        if (!busy && round >= 2) break;
    }
    thread_terminate(current_thread());
}
}  // namespace

void logEfiMemoryMap(void) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return;
    OSData *data = OSDynamicCast(OSData, chosen->getProperty("opd2515-efi-map"));
    if (data && data->getLength() >= 24) {
        static const char *const kTypeNames[] = {
            "Rsvd", "LdrCode", "LdrData", "BSCode", "BSData", "RTCode", "RTData",
            "Conv", "Unusable", "ACPIRecl", "ACPINVS", "MMIO", "MMIOPort", "PalCode", "Persist"
        };
        const uint8_t *p = static_cast<const uint8_t *>(data->getBytesNoCopy());
        const unsigned count = data->getLength() / 24;
        uint64_t totalByType[16] = {};
        IOLog("OPD2515-EFIMAP: UEFI descriptors (>=0x80000000, >=64KiB):\n");
        for (unsigned i = 0; i < count; ++i) {
            uint64_t base = 0, size = 0;
            uint32_t type = 0, attr = 0;
            memcpy(&base, p + i * 24, 8);
            memcpy(&size, p + i * 24 + 8, 8);
            memcpy(&type, p + i * 24 + 16, 4);
            memcpy(&attr, p + i * 24 + 20, 4);
            if (!size) break;
            if (type < 16) totalByType[type] += size;
            const char *tname = (type < 15) ? kTypeNames[type] : "Other";
            if (size >= (1ULL << 20) || base >= 0x100000000ULL) {
                IOLog("OPD2515-EFIMAP:   0x%010llx..0x%010llx (%6llu MiB) %-8s%s\n",
                      (unsigned long long)base, (unsigned long long)(base + size),
                      (unsigned long long)(size >> 20), tname, attr ? " [RT]" : "");
            }
        }
        IOLog("OPD2515-EFIMAP: totals: Conv=%lluMiB BSData=%lluMiB BSCode=%lluMiB LdrData=%lluMiB Rsvd=%lluMiB RT=%lluMiB\n",
              (unsigned long long)(totalByType[7] >> 20),
              (unsigned long long)(totalByType[4] >> 20),
              (unsigned long long)(totalByType[3] >> 20),
              (unsigned long long)(totalByType[2] >> 20),
              (unsigned long long)(totalByType[0] >> 20),
              (unsigned long long)((totalByType[5] + totalByType[6]) >> 20));
    }
    OSSafeReleaseNULL(chosen);
}

void native_legacy_display_late_probe(void) {
    sm8845_usbcon_register_fb_status(opd2515_fb_usbcon_report);
    sm8845_usbcon_register_cmd(opd2515FbUsbconCmd);
    opd2515_dpu_probe_init();
    opd2515_crash_dump_init();
    opd2515_hw_survey_init();
    opd2515_buttons_init();
    opd2515_rproc_init();
    opd2515_audio_init();
    logEfiMemoryMap();
    {
        thread_t thread = nullptr;
        if (kernel_thread_start(busyReport, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
    // 1. Register SoftwareAES first so AppleImage4 finishes matching and IOKit goes quiet.
    opd2515_software_aes_probe();
    // 2. Register AppleKeyStoreState (aks=1, offline-key-events=1).
    native_keystore_probe();
    // 3. Register built-in en0 (ethernet=1) so IOTimeSyncFamily & clocksyncd unblock WindowServer.
    opd2515_ethernet_probe();
    // 3b. Stage 4.1 read-only Adreno 829 GPU/GPUCC/cmd-db survey (gpuprobe=1).
    opd2515_gpu_probe();
    // 3c. Stage 5B read-only Goodix GT9966 touch survey (touchprobe=1).
    opd2515_touch_probe();
    // 4. Register strictly read-only IOKit IOMedia UFS 4.0 block device / VerifiedRoot windows.
    opd2515_ufs_storage_probe();

    IOService *display = pendingLegacyDisplay;
    if (!display) { native_legacy_display_checkpoint(); return; }
    pendingLegacyDisplay = nullptr;

    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = OSDictionary::withCapacity(1);
    {
        const OSObject *names[] = { OSString::withCString("IOCoreSurfaceRoot"), OSString::withCString("IOSurfaceRoot") };
        OSArray *list = (names[0] && names[1]) ? OSArray::withObjects(names, 2) : nullptr;
        if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for (const OSObject *name : names) if (name) name->release();
    }
    IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    native_legacy_surface_found = (surface != nullptr);
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);

    PE_Video video = {};
    if (!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video) &&
        video.v_baseAddr && video.v_width && video.v_height && video.v_depth == 32 &&
        !video.v_rotate && video.v_width <= 16384 && video.v_height <= 16384 &&
        video.v_rowBytes >= video.v_width * 4 && video.v_rowBytes <= UINT64_MAX / video.v_height) {
        native_legacy_v_display = (uint32_t)video.v_display;
        native_legacy_video_base = video.v_baseAddr;
        native_legacy_video_bytes = video.v_rowBytes * video.v_height;
        native_legacy_stage = 4;
        IOService *nub = new IOService;
        native_legacy_nub = (uintptr_t)nub;
        bool nubAttached = false, nubStarted = false, attached = false, started = false;
        IORegistryEntry *displayTreeParent = nullptr;
        bool dtAttached = false;
        IOService *parent = IOService::getResourceService();
        IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
        OSArray *ranges = OSArray::withCapacity(1);
        if (nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);
            nub->setDeviceMemory(ranges);
            nub->setName("NativeGOPFramebuffer");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            // OPPO Pad Mini BOE XN254: 8.8 inch, 1680 x 2520 -> 344 DPI (2x default = 840 x 1260 pt).
            {
                const uint32_t dotsPerInch = 344;
                if (OSData *pitch = OSData::withBytes(&dotsPerInch, sizeof(dotsPerInch))) {
                    nub->setProperty("dot-pitch", pitch);
                    pitch->release();
                }
            }
#endif
            nubAttached = nub->attach(parent);
            if (nubAttached) nubStarted = nub->start(parent);
            if (nubStarted) {
                unsigned phase = 0;
                PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
                if (phase == 4) {
                    displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                    const char type[] = "display-subsystem";
                    OSData *data = OSData::withBytes(type, sizeof(type));
                    if (displayTreeParent && data && nub->setProperty("device_type", data)) {
                        nub->setName("gop-display", gIODTPlane);
                        dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);
                    native_legacy_dt_attached = dtAttached;
                }
                if (phase == 3) {
                    IOService *presenter = native_gop_presenter_create();
                    bool presenterAttached = false;
                    if (presenter && presenter->init() && (presenterAttached = presenter->attach(nub)) && presenter->start(nub)) {
                        activeGOPPresenter = presenter;
                        activeGOPNub = nub;
                        nub = nullptr;
                        nubAttached = false;
                        nubStarted = false;
                    } else {
                        if (presenterAttached) presenter->detach(nub);
                        OSSafeReleaseNULL(presenter);
                    }
                } else {
                    SInt32 score = 0;
                    native_legacy_probe_match = (phase != 4 || dtAttached) && display->probe(nub, &score) == display;
                    if (native_legacy_probe_match) attached = display->attach(nub);
                    if (attached) {
                        native_legacy_stage = 5;
                        started = display->start(nub);
                        native_legacy_start_result = started;
                    }
                    if (started && phase == 4) {
                        activeLegacyDisplay = display;
                        activeGOPNub = nub;
                        native_legacy_stage = 10;
                        unsigned gpu = 0;
                        PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
                        if (gpu == 1) {
                            IOService *handoff = native_gop_presenter_create();
                            IOService *home = IOService::getResourceService();
                            bool handoffAttached = false;
                            if (handoff && home) native_gop_presenter_set_source(handoff, nub);
                            if (handoff && home && handoff->init() && (handoffAttached = handoff->attach(home)) && handoff->start(home)) {
                                gpuHandoffPresenter = handoff;
                            } else {
                                if (handoffAttached) handoff->detach(home);
                                OSSafeReleaseNULL(handoff);
                            }
                        }
                        finishUnitScalePolicy(true);
                        opd2515_backlight_attach(display);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();
                        // Spawn unplugged second NativeLegacyDisplay for USB-C DisplayPort Alt-Mode (A1.4 S3).
                        // Stays completely unplugged until `dp_enable=4` brings up a live DP monitor + DPU INTF_0.
                        opd2515_dpout_start();
                        {
                            IOService *dpDisp = native_legacy_display_allocate();
                            IOService *dpNub = new IOService;
                            IOService *dpParent = IOService::getResourceService();
                            IORegistryEntry *dpDtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                            bool dpNubAtt = false, dpNubStart = false, dpDtAtt = false, dpAtt = false, dpStart = false;
                            if (dpDisp && dpDisp->init() && dpNub && dpParent && dpNub->init()) {
                                dpNub->setName("NativeDpOutFramebuffer");
                                dpNub->setProperty("opd2515-dpout", 1ULL, 32);
                                const uint32_t dpDpi = 92u;
                                if (OSData *pitch = OSData::withBytes(&dpDpi, sizeof(dpDpi))) {
                                    dpNub->setProperty("dot-pitch", pitch);
                                    pitch->release();
                                }
                                dpNubAtt = dpNub->attach(dpParent);
                                if (dpNubAtt) dpNubStart = dpNub->start(dpParent);
                                if (dpNubStart && dpDtParent) {
                                    const char dtype[] = "display-subsystem";
                                    OSData *dtData = OSData::withBytes(dtype, sizeof(dtype));
                                    if (dtData && dpNub->setProperty("device_type", dtData)) {
                                        dpNub->setName("dpout-display", gIODTPlane);
                                        dpDtAtt = dpNub->attachToParent(dpDtParent, gIODTPlane);
                                    }
                                    OSSafeReleaseNULL(dtData);
                                }
                                if (dpNubStart && dpDtAtt) {
                                    SInt32 dpScore = 0;
                                    if (dpDisp->probe(dpNub, &dpScore) == dpDisp && (dpAtt = dpDisp->attach(dpNub))) {
                                        dpStart = dpDisp->start(dpNub);
                                    }
                                }
                            }
                            if (dpStart) {
                                activeDpOutDisplay = dpDisp;
                                activeDpOutNub = dpNub;
                                IOLog("OPD2515-DPOUT: second NativeLegacyDisplay started (unplugged, /arm-io/dpout-display)\n");
                            } else {
                                if (dpDtAtt && dpDtParent) dpNub->detachFromParent(dpDtParent, gIODTPlane);
                                IOLog("OPD2515-DPOUT: second display not started (nub=%u dt=%u att=%u)\n",
                                      dpNubStart ? 1u : 0u, dpDtAtt ? 1u : 0u, dpAtt ? 1u : 0u);
                            }
                            OSSafeReleaseNULL(dpDtParent);
                        }
                        return;
                    }
                }
            }
        }
        native_legacy_stage = 6;
        finishUnitScalePolicy(false);
        if (started) display->stop(nub);
        if (attached) display->detach(nub);
        if (dtAttached) nub->detachFromParent(displayTreeParent, gIODTPlane);
        if (nubStarted) nub->stop(parent);
        if (nubAttached) nub->detach(parent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}
}
