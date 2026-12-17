// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Stage 5C Wave P2 Strictly Read-Only Hardware Survey (`hw` serial command).
//
// Obeys Iron Law #1 (Read-Only First) & Gunyah EL2 ISV=1:
//   - ZERO MMIO writes anywhere in this file.
//   - All MMIO reads go through noinline non-writeback `ldr w0, [x1]`.
//   - Physical addresses come strictly from live OPD2515 capture/live.dts:
//       * SPMI PMIC Arbiter (qcom,canoe-spmi-pmic-arb):
//           core=0x0c400000, chnl_map=0x0c403000, cnfg=0x0c426000, chnl_owner=0x0c42a000
//           PMK8550 PON (Power + VolUp) = PPID 0x013; PM8550 GPIO6 (VolDown) = PPID 0x18d
//       * WCN7750 (qcom,wcn7750): TLMM GPIO 16(wlan-en), 17(dev-sol), 18(sw-ctrl), 95(host-sol),
//           apps-smmu SID 0x1400, cmd-db @ 0x81c60000
//       * SMEM (qcom,smem): 0x81d00000 (2 MiB, ADSP audio / PMIC-GLINK battery / WPSS Wi-Fi)
//       * apps-smmu@15000000: full read-only active SMR/S2CR/CB census
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

namespace {

constexpr uint64_t kSpmiCorePhys   = 0x0c400000ULL;
constexpr uint64_t kSpmiMapPhys    = 0x0c403000ULL;
constexpr uint64_t kSpmiOwnerPhys  = 0x0c42a000ULL;
constexpr uint64_t kTlmmPhys       = 0x0f100000ULL;
constexpr uint64_t kAppsSmmuPhys   = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize   = 0x000d0000ULL;
constexpr uint64_t kCmdDbPhys      = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize      = 0x00020000ULL;
constexpr uint64_t kSmemPhys       = 0x81d00000ULL;
constexpr uint64_t kSmemSize       = 0x00010000ULL; // read first 64 KiB header + TOC only

constexpr uint32_t kTlmmStride     = 0x1000u;
constexpr uint32_t kCmdDbMagic     = 0x0c0330dbu;
constexpr uint32_t kPonPpid        = 0x013u; // SID 0, PMK8550 pon_hlos@1300 (pwrkey + resin/vol_up)
constexpr uint32_t kVolDownPpid    = 0x18du; // SID 1, PM8550 pinctrl@8800 gpio6 (vol_down)

// Strictly non-writeback 32-bit MMIO read (Gunyah EL2 ISV=1 compliant).
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t val = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

IOMemoryMap *mapRo(uint64_t phys, uint64_t size, volatile uint8_t **outVa, IOOptionBits cacheMode = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapReadOnly | cacheMode);
    mem->release();
    if (!m || !m->getVirtualAddress()) {
        OSSafeReleaseNULL(m);
        return nullptr;
    }
    *outVa = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    return m;
}

void surveyKeysReadOnly() {
    sm8845_usbcon_printf("\r\n[hw] === Read-Only SPMI PMIC Arbiter & Physical Buttons Survey ===\r\n");
    volatile uint8_t *core = nullptr, *cmap = nullptr, *own = nullptr;
    IOMemoryMap *mCore = mapRo(kSpmiCorePhys, 0x1000, &core);
    IOMemoryMap *mMap  = mapRo(kSpmiMapPhys,  0x2000, &cmap);
    IOMemoryMap *mOwn  = mapRo(kSpmiOwnerPhys, 0x2000, &own);
    if (!mCore || !mMap || !mOwn) {
        sm8845_usbcon_printf("[hw] SPMI MMIO map failed (%p/%p/%p)\r\n", mCore, mMap, mOwn);
        OSSafeReleaseNULL(mCore); OSSafeReleaseNULL(mMap); OSSafeReleaseNULL(mOwn);
        return;
    }

    uint32_t ver = mmioRd32(core, 0x0000u);
    uint32_t cap = mmioRd32(core, 0x0004u);
    sm8845_usbcon_printf("[hw] SPMI core@0x0c400000: VER=0x%08x (v%u.%u) REG4=0x%08x\r\n",
                         ver, (ver >> 28) & 0xfu, (ver >> 16) & 0xfffu, cap);

    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t totalValid = 0, ponFound = 0, volFound = 0, sampleShown = 0;
    for (uint32_t apid = 0; apid < 512u; ++apid) {
        uint32_t m = mmioRd32(cmap, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        totalValid++;
        uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        uint32_t irqOwner = (m >> 24) & 1u;
        uint32_t o = mmioRd32(own, apid * 4u);
        if (ppid == kPonPpid) {
            ponFound++;
            sm8845_usbcon_printf("[hw]   PON (Power+VolUp) PPID=0x%03x -> APID=%u map=0x%08x irqOwn=%u owner=0x%08x (ee=%u)\r\n",
                                 ppid, apid, m, irqOwner, o, o & 7u);
        } else if (ppid == kVolDownPpid) {
            volFound++;
            sm8845_usbcon_printf("[hw]   PM8550 GPIO6 (VolDown) PPID=0x%03x -> APID=%u map=0x%08x irqOwn=%u owner=0x%08x (ee=%u)\r\n",
                                 ppid, apid, m, irqOwner, o, o & 7u);
        } else if (sampleShown < 6u) {
            sampleShown++;
            sm8845_usbcon_printf("[hw]   sample APID=%u map=0x%08x ppid=0x%03x owner=0x%08x\r\n",
                                 apid, m, ppid, o);
        }
    }
    sm8845_usbcon_printf("[hw] SPMI scan done: valid_apids=%u pon_hits=%u voldown_hits=%u (0 writes)\r\n",
                         totalValid, ponFound, volFound);
    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mOwn);
}

void surveyWifiReadOnly() {
    sm8845_usbcon_printf("\r\n[hw] === Read-Only WCN7750 Wi-Fi/BT & cmd-db Survey ===\r\n");
    static const struct { uint32_t gpio; const char *label; } kPins[] = {
        { 16u, "wlan-en" },
        { 17u, "dev-sol" },
        { 18u, "sw-ctrl" },
        { 95u, "host-sol" },
    };
    for (unsigned i = 0; i < sizeof(kPins) / sizeof(kPins[0]); ++i) {
        volatile uint8_t *va = nullptr;
        IOMemoryMap *m = mapRo(kTlmmPhys + static_cast<uint64_t>(kPins[i].gpio) * kTlmmStride, 0x1000, &va);
        if (m) {
            uint32_t ctl = mmioRd32(va, 0x0u);
            uint32_t io  = mmioRd32(va, 0x4u);
            sm8845_usbcon_printf("[hw]   TLMM gpio%-3u (%-8s): ctl=0x%08x(func=%u pull=%u oe=%u egpio=%u) io=0x%x(in=%u out=%u)\r\n",
                                 kPins[i].gpio, kPins[i].label, ctl,
                                 (ctl >> 2) & 0xfu, ctl & 3u, (ctl >> 9) & 1u, (ctl >> 11) & 3u,
                                 io, io & 1u, (io >> 1) & 1u);
            m->release();
        }
    }

    // Scan cmd-db for WCN7750 / WPSS / ADSP / RFCLK entries (pure RAM read)
    volatile uint8_t *cdb = nullptr;
    IOMemoryMap *mCdb = mapRo(kCmdDbPhys, kCmdDbSize, &cdb, kIOMapDefaultCache);
    if (mCdb) {
        uint32_t magic = 0, ver = 0;
        memcpy(&ver, const_cast<const uint8_t *>(reinterpret_cast<const volatile uint8_t *>(cdb)), 4);
        memcpy(&magic, const_cast<const uint8_t *>(reinterpret_cast<const volatile uint8_t *>(cdb + 4)), 4);
        sm8845_usbcon_printf("[hw] cmd-db@0x81c60000: ver=%u magic=0x%08x (%s)\r\n",
                             ver, magic, magic == kCmdDbMagic ? "OK" : "BAD");
        if (magic == kCmdDbMagic) {
            uint32_t totalEnt = 0, shown = 0;
            for (uint32_t s = 0; s < 8u; ++s) {
                const uint8_t *sh = const_cast<const uint8_t *>(reinterpret_cast<const volatile uint8_t *>(cdb + 8u + s * 16u));
                uint16_t slvId = 0, headerOffset = 0, dataOffset = 0, cnt = 0;
                memcpy(&slvId, sh + 0, 2);
                memcpy(&headerOffset, sh + 2, 2);
                memcpy(&dataOffset, sh + 4, 2);
                memcpy(&cnt, sh + 6, 2);
                if (slvId == 0u || cnt == 0u) continue;
                totalEnt += cnt;
                for (uint32_t e = 0; e < cnt; ++e) {
                    const uint32_t off = 144u + headerOffset + e * 24u;
                    if (off + 24u > kCmdDbSize) break;
                    const uint8_t *eh = const_cast<const uint8_t *>(reinterpret_cast<const volatile uint8_t *>(cdb + off));
                    char id[9] = {};
                    memcpy(id, eh, 8);
                    uint32_t addr = 0;
                    memcpy(&addr, eh + 16, 4);
                    // Print WCN7750 / WPSS / ADSP / S2D / LDO-B / RFCLK / XO entries
                    if (strncmp(id, "S2D", 3) == 0 || strncmp(id, "rfclk", 5) == 0 ||
                        strncmp(id, "cx", 2) == 0 || strncmp(id, "mx", 2) == 0 ||
                        strncmp(id, "xo", 2) == 0 || strncmp(id, "wpss", 4) == 0 ||
                        strncmp(id, "adsp", 4) == 0 || strncmp(id, "lpass", 5) == 0 ||
                        strncmp(id, "L1", 2) == 0 || strncmp(id, "L2", 2) == 0) {
                        if (shown < 24u) {
                            sm8845_usbcon_printf("[hw]   cmd-db[%u] '%-8s' addr=0x%05x\r\n", slvId, id, addr);
                            shown++;
                        }
                    }
                }
            }
            sm8845_usbcon_printf("[hw] cmd-db total entries=%u (shown=%u)\r\n", totalEnt, shown);
        }
        mCdb->release();
    }
}

void surveySmemReadOnly() {
    sm8845_usbcon_printf("\r\n[hw] === Read-Only SMEM (0x81d00000) Survey (ADSP/WPSS/PMIC-GLINK) ===\r\n");
    volatile uint8_t *va = nullptr;
    IOMemoryMap *m = mapRo(kSmemPhys, kSmemSize, &va, kIOMapInhibitCache);
    if (!m) {
        sm8845_usbcon_printf("[hw] SMEM map failed\r\n");
        return;
    }
    // Check SMEM partition table header at end of 2 MiB? No, standard Qualcomm SMEM puts
    // smem_header at +0x0000 (initialized @ +0x20, free_offset @ +0x24, available @ +0x28)
    // and partition table at 0x81eff000 (end - 4 KiB). Let's read +0x0000..+0x40 and +0x1ff000!
    uint32_t w0 = mmioRd32(va, 0x00u);
    uint32_t initFlag = mmioRd32(va, 0x20u);
    uint32_t freeOff  = mmioRd32(va, 0x24u);
    uint32_t avail    = mmioRd32(va, 0x28u);
    uint32_t ver0     = mmioRd32(va, 0x30u);
    sm8845_usbcon_printf("[hw] SMEM@0x81d00000: w0=0x%08x init=%u freeOff=0x%x avail=0x%x ver0=0x%08x\r\n",
                         w0, initFlag, freeOff, avail, ver0);
    m->release();

    // Read SMEM partition table at end of 2 MiB region (0x81eff000, 4 KiB)
    volatile uint8_t *pt = nullptr;
    IOMemoryMap *mPt = mapRo(kSmemPhys + 0x1ff000ULL, 0x1000, &pt, kIOMapInhibitCache);
    if (mPt) {
        uint32_t ptMagic = mmioRd32(pt, 0x00u); // "$TOC" = 0x434f5424
        uint32_t ptVer   = mmioRd32(pt, 0x04u);
        uint32_t ptCnt   = mmioRd32(pt, 0x08u);
        sm8845_usbcon_printf("[hw] SMEM PTABLE@0x81eff000: magic=0x%08x('%c%c%c%c') ver=%u entries=%u\r\n",
                             ptMagic,
                             (ptMagic >> 0) & 0xff, (ptMagic >> 8) & 0xff,
                             (ptMagic >> 16) & 0xff, (ptMagic >> 24) & 0xff,
                             ptVer, ptCnt);
        if (ptMagic == 0x434f5424u && ptCnt <= 32u) {
            for (uint32_t i = 0; i < ptCnt; ++i) {
                uint32_t base = 0x20u + i * 0x20u;
                uint32_t off  = mmioRd32(pt, base + 0x00u);
                uint32_t sz   = mmioRd32(pt, base + 0x04u);
                uint32_t flg  = mmioRd32(pt, base + 0x08u);
                uint32_t h01  = mmioRd32(pt, base + 0x0cu);
                uint16_t h0 = h01 & 0xffffu, h1 = (h01 >> 16) & 0xffffu;
                if (sz > 0) {
                    sm8845_usbcon_printf("[hw]   pt[%02u] host=(%u,%u) off=0x%06x sz=0x%06x flg=0x%x\r\n",
                                         i, h0, h1, off, sz, flg);
                }
            }
        }
        mPt->release();
    }
}

void surveySmmuReadOnly() {
    sm8845_usbcon_printf("\r\n[hw] === Read-Only apps-smmu@15000000 Active SMR Census ===\r\n");
    volatile uint8_t *smmu = nullptr;
    IOMemoryMap *m = mapRo(kAppsSmmuPhys, kAppsSmmuSize, &smmu);
    if (!m) {
        sm8845_usbcon_printf("[hw] apps-smmu map failed\r\n");
        return;
    }
    uint32_t idr0 = mmioRd32(smmu, 0x020u);
    uint32_t idr1 = mmioRd32(smmu, 0x024u);
    uint32_t nSmrg = idr0 & 0xffu;
    uint32_t nCb   = idr1 & 0xffu;
    uint32_t pgSz  = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t cbBase = numPg * pgSz;
    sm8845_usbcon_printf("[hw] apps-smmu: nSMRG=%u nCB=%u pgSz=0x%x cbBase=0x%x\r\n",
                         nSmrg, nCb, pgSz, cbBase);
    uint32_t active = 0;
    for (uint32_t i = 0; i < nSmrg && i < 128u; ++i) {
        uint32_t smr = mmioRd32(smmu, 0x800u + i * 4u);
        if (!(smr >> 31)) continue;
        uint32_t s2cr = mmioRd32(smmu, 0xc00u + i * 4u);
        uint32_t type = (s2cr >> 16) & 3u;
        uint32_t cb   = s2cr & 0xffu;
        uint32_t sctlr = (type == 0u && cb < nCb && cbBase + cb * pgSz + 4u <= kAppsSmmuSize)
                             ? mmioRd32(smmu, cbBase + cb * pgSz)
                             : 0u;
        sm8845_usbcon_printf("[hw]   SMR[%02u] sid=0x%04x mask=0x%04x -> S2CR=0x%08x(type=%u cb=%u sctlr=0x%x)\r\n",
                             i, smr & 0x7fffu, (smr >> 16) & 0x7fffu, s2cr, type, cb, sctlr);
        active++;
    }
    sm8845_usbcon_printf("[hw] apps-smmu active SMRs=%u / %u\r\n", active, nSmrg);
    m->release();
}

constexpr uint32_t kHwKeys = 1u << 0;
constexpr uint32_t kHwWifi = 1u << 1;
constexpr uint32_t kHwSmem = 1u << 2;
constexpr uint32_t kHwSmmu = 1u << 3;
constexpr uint32_t kHwAll  = kHwKeys | kHwWifi | kHwSmem | kHwSmmu;

volatile uint32_t gHwBusy = 0;
volatile uint32_t gHwMask = 0;

void hwSurveyWorker(void *, wait_result_t) {
    uint32_t mask = __atomic_load_n(&gHwMask, __ATOMIC_ACQUIRE);
    if (mask & kHwKeys) surveyKeysReadOnly();
    if (mask & kHwWifi) surveyWifiReadOnly();
    if (mask & kHwSmem) surveySmemReadOnly();
    if (mask & kHwSmmu) surveySmmuReadOnly();
    sm8845_usbcon_printf("[hw] === Read-Only Survey Complete ===\r\n");
    __atomic_store_n(&gHwBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void launchHw(uint32_t mask) {
    if (__atomic_exchange_n(&gHwBusy, 1u, __ATOMIC_ACQ_REL) != 0) {
        sm8845_usbcon_printf("\r\n[hw] survey busy\r\n");
        return;
    }
    __atomic_store_n(&gHwMask, mask, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(hwSurveyWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gHwBusy, 0u, __ATOMIC_RELEASE);
    }
}

int opd2515HwUsbconCmd(const char *line) {
    if (strncmp(line, "hw", 2) != 0 || (line[2] != '\0' && line[2] != ' ')) return 0;
    const char *arg = line + 2;
    while (*arg == ' ') ++arg;
    if (*arg == '\0' || strcmp(arg, "help") == 0) {
        sm8845_usbcon_printf(
            "\r\n[hw] strictly read-only hardware survey commands (0 MMIO writes):\r\n"
            "  hw probe  - run all surveys (keys + wifi + smem + smmu)\r\n"
            "  hw keys   - SPMI PMIC Arbiter v7 APID map for Power/VolUp/VolDown\r\n"
            "  hw wifi   - WCN7750 TLMM GPIOs (16/17/18/95) + cmd-db rails\r\n"
            "  hw smem   - SMEM 0x81d00000 header & PTABLE ($TOC) for ADSP/WPSS/battery\r\n"
            "  hw smmu   - apps-smmu@15000000 full active SMR/S2CR/CB census\r\n");
        return 1;
    }
    if (strcmp(arg, "probe") == 0) { launchHw(kHwAll);  return 1; }
    if (strcmp(arg, "keys") == 0)  { launchHw(kHwKeys); return 1; }
    if (strcmp(arg, "wifi") == 0)  { launchHw(kHwWifi); return 1; }
    if (strcmp(arg, "smem") == 0)  { launchHw(kHwSmem); return 1; }
    if (strcmp(arg, "smmu") == 0)  { launchHw(kHwSmmu); return 1; }
    sm8845_usbcon_printf("\r\n[hw] unknown subcommand; try 'hw help'\r\n");
    return 1;
}

}  // namespace

extern "C" void opd2515_hw_survey_init(void) {
    sm8845_usbcon_register_cmd(opd2515HwUsbconCmd);
}
