// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Owner-verified read-only APFS root windows over SM8845P UFS 4.0 LUN 0.
//
// Safety invariant:
// - Reads exclusively through strictly read-only sm8845_ufs_read_blocks() (SCSI READ(16) only, wr=0).
// - Locates the dedicated `unixnu` GPT partition on LUN 0 (never touches Android userdata by default).
// - Supports both standard UniXNU SHNGROOT v2 at partition block 0 and iceland-style inner-GPT
//   (os-a / systemos-a / app-a / vroot-a) layouts.
// - Verifies every 4 KiB block against the owner-signed VerifiedRoot policy (with bounded LRU
//   .vroot hash table page cache, defaulting to 16 MiB) before handing data to APFS.
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/types.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_kern_xnu.h>
#include <mach/mach_vm.h>
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#include "VrootTableCache.h"

extern "C" {
int sm8845_ufs_read_blocks(uint64_t lba, uint32_t count, void *dst);
void sm8845_usbcon_printf(const char *fmt, ...);
int sm8845_ufs_gpt_verify(void);
int sm8845_ufs_set_data_window(uint64_t first_lba, uint64_t blocks, int rw);
int sm8845_ufs_write_blocks(uint64_t lba, uint32_t count, const void *src, int fua);
int sm8845_ufs_sync(void);
void sm8845_ufs_store_stats(uint64_t *writes, uint64_t *blocks, uint64_t *syncs);
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];

volatile uint32_t opd2515_root_windows_published = 0;
volatile uint32_t opd2515_root_window_ambiguous_policies = 0;
volatile uint32_t opd2515_root_window_integrity_failures = 0;
volatile uint32_t opd2515_root_window_read_failures = 0;
volatile uint64_t opd2515_root_window_verified_blocks = 0;
volatile uint64_t opd2515_root_window_requests = 0;
}

namespace {

struct Opd2515DataStoreState {
    bool ready = false;
    uint64_t firstLba = 0;
    uint64_t roomBlocks = 0;
    unsigned openMode = 0;
    uint64_t openFirst = 0;
    uint64_t openBlocks = 0;
};

Opd2515DataStoreState gDataStore;

}  // namespace

extern "C" {
// Stage 5A persistent Data store hooks for NativeRamBlock (hidden visibility avoids
// arm64e chained-fixup weak-import rejections in XnuPrelink):
// - data-persist=0 (default): off (volatile RAM Data disk, wr=0)
// - data-persist=1: strictly read-only probe of the unixnu Data window (wr=0)
// - data-persist=2: LBA-whitelisted RW direct store strictly inside unixnu [first+20GiB .. last-1GiB]
__attribute__((visibility("hidden"))) unsigned native_ufs_store_mode(void) {
    uint32_t want = 0;
    if (!__atomic_load_n(&gDataStore.ready, __ATOMIC_ACQUIRE) ||
        !PE_parse_boot_argn("data-persist", &want, sizeof(want)) || want == 0 || want > 2) {
        return 0;
    }
    return want;
}

__attribute__((visibility("hidden"))) int native_ufs_store_open(uint64_t blocks, uint64_t *firstLba, const char **why) {
    const unsigned mode = native_ufs_store_mode();
    const char *reason = nullptr;
    if (!mode) {
        reason = "off";
    } else if (gDataStore.openMode) {
        reason = "already open";
    } else if (!blocks || blocks > gDataStore.roomBlocks) {
        reason = "window too small";
    } else if (sm8845_ufs_set_data_window(gDataStore.firstLba, blocks, mode == 2 ? 1 : 0) != 0) {
        reason = "low-level UFS whitelist refused";
    }
    if (why) *why = reason ? reason : "";
    if (reason) {
        IOLog("OPD2515-DATA: store open REFUSED (%s, req=%llu room=%llu mode=%u)\n",
              reason, (unsigned long long)blocks, (unsigned long long)gDataStore.roomBlocks, mode);
        return 0;
    }
    gDataStore.openFirst = gDataStore.firstLba;
    gDataStore.openBlocks = blocks;
    __atomic_store_n(&gDataStore.openMode, mode, __ATOMIC_RELEASE);
    if (firstLba) *firstLba = gDataStore.openFirst;
    IOLog("OPD2515-DATA: store OPEN mode=%u (%s) LBA %llu..%llu (%llu blocks / %llu MiB)\n",
          mode, mode == 2 ? "RW-WHITELISTED" : "RO-PROBE",
          (unsigned long long)gDataStore.openFirst,
          (unsigned long long)(gDataStore.openFirst + blocks - 1ULL),
          (unsigned long long)blocks, (unsigned long long)((blocks * 4096ULL) >> 20));
    return 1;
}

__attribute__((visibility("hidden"))) int native_ufs_store_read(uint64_t rel, uint32_t blocks, void *dst) {
    if (!__atomic_load_n(&gDataStore.openMode, __ATOMIC_ACQUIRE) || !dst || !blocks ||
        rel >= gDataStore.openBlocks || blocks > gDataStore.openBlocks - rel) {
        return 0;
    }
    return sm8845_ufs_read_blocks(gDataStore.openFirst + rel, blocks, dst) == 0 ? 1 : 0;
}

// Matches RamBlock's NativeUfsStoreRun ABI (upstream e073e06 pipelined readv).
// Hidden visibility satisfies arm64e.kernel static resolution without weak-import fixups.
struct NativeUfsStoreRun {
    uint64_t rel;
    uint32_t blocks;
    void *dst;
};

__attribute__((visibility("hidden"))) int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t count) {
    if (!runs && count) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!native_ufs_store_read(runs[i].rel, runs[i].blocks, runs[i].dst)) {
            return 0;
        }
    }
    return 1;
}

__attribute__((visibility("hidden"))) int native_ufs_store_write(uint64_t rel, uint32_t blocks, const void *src) {
    if (__atomic_load_n(&gDataStore.openMode, __ATOMIC_ACQUIRE) != 2 || !src || !blocks ||
        rel >= gDataStore.openBlocks || blocks > gDataStore.openBlocks - rel) {
        return 0;
    }
    return sm8845_ufs_write_blocks(gDataStore.openFirst + rel, blocks, src, 1) == 0 ? 1 : 0;
}

__attribute__((visibility("hidden"))) int native_ufs_store_write_cached(uint64_t rel, uint32_t blocks, const void *src) {
    if (__atomic_load_n(&gDataStore.openMode, __ATOMIC_ACQUIRE) != 2 || !src || !blocks ||
        rel >= gDataStore.openBlocks || blocks > gDataStore.openBlocks - rel) {
        return 0;
    }
    return sm8845_ufs_write_blocks(gDataStore.openFirst + rel, blocks, src, 0) == 0 ? 1 : 0;
}

__attribute__((visibility("hidden"))) int native_ufs_store_sync(void) {
    if (__atomic_load_n(&gDataStore.openMode, __ATOMIC_ACQUIRE) != 2) {
        return 0;
    }
    return sm8845_ufs_sync() == 0 ? 1 : 0;
}

__attribute__((visibility("hidden"))) unsigned native_ufs_store_gpt_check(void) {
    const unsigned ok = sm8845_ufs_gpt_verify() ? 1u : 0u;
    IOLog("OPD2515-DATA: GPT CRC32/unixnu verify = %u\n", ok);
    return ok;
}
}

namespace {

constexpr uint64_t kBlock = 4096;
constexpr uint32_t kChunk = 256 * 1024;  // 64 x 4 KiB blocks per UFS READ(16)
constexpr size_t kDigestBytes = 48;

uint32_t crc32Le(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffU;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1)));
    }
    return ~c;
}

uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint64_t le64(const uint8_t *p)
{
    return le32(p) | (uint64_t(le32(p + 4)) << 32);
}

bool gptNameIs(const uint8_t *utf16, const char *ascii)
{
    for (unsigned i = 0; i < 36; ++i) {
        uint16_t c = static_cast<uint16_t>(utf16[2 * i] | (utf16[2 * i + 1] << 8));
        if (c != static_cast<uint8_t>(ascii[i])) return false;
        if (!c) return true;
    }
    return false;
}

struct PartitionSpan {
    uint64_t first = 0;
    uint64_t last = 0;
    bool found = false;
};

struct RootEntry {
    char name[33];
    uint64_t offset;
    uint64_t size;
    uint32_t block;
    uint32_t flags;
    uint8_t sha[32];
};

bool insideSpan(const PartitionSpan &p, uint64_t offset, uint64_t size)
{
    return p.found && size && offset >= p.first * kBlock && offset + size >= offset &&
           offset + size <= (p.last + 1) * kBlock;
}

// Read-only partition reader over SM8845P UFS LUN 0 (thread-safe inside sm8845_ufs_read_blocks).
struct UfsPartitionSource {
    uint64_t partFirstLba = 0;
    uint64_t partBytes = 0;
    IOLock *ufsLock = nullptr;
};

static UfsPartitionSource gUfsRootSource = {};

static uint64_t rootNowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

IOReturn ufsReadPartition(const UfsPartitionSource &src, uint64_t offset, uint64_t bytes, void *dst)
{
    if (!bytes || (offset & (kBlock - 1)) || (bytes & (kBlock - 1))) return kIOReturnBadArgument;
    if (offset > src.partBytes || bytes > src.partBytes - offset) return kIOReturnBadArgument;

    uint64_t lba = src.partFirstLba + offset / kBlock;
    uint64_t blocksLeft = bytes / kBlock;
    auto *out = static_cast<uint8_t *>(dst);

    IOReturn status = kIOReturnSuccess;
    while (blocksLeft > 0) {
        const uint32_t take = blocksLeft > 64 ? 64u : static_cast<uint32_t>(blocksLeft);
        if (sm8845_ufs_read_blocks(lba, take, out) != 0) {
            status = kIOReturnIOError;
            break;
        }
        lba += take;
        blocksLeft -= take;
        out += uint64_t(take) * kBlock;
    }
    return status;
}

struct VrootShared {
    VrootTableCache cache = {};
    IOLock *lock = nullptr;
    uint32_t mib = 0;
    uint64_t wiredBytes = 0;
};

static VrootShared *gVrootShared = nullptr;

VrootShared *vrootSharedInit(uint32_t mib)
{
    if (gVrootShared) return gVrootShared;
    if (!mib || mib > 256) return nullptr;
    const uint32_t count = mib * 256;  // 256 x 4 KiB table pages per MiB
    auto *shared = static_cast<VrootShared *>(IOMallocZero(sizeof(VrootShared)));
    const vm_size_t pageBytes = static_cast<vm_size_t>(count) * 4096;
    const vm_size_t entryBytes = round_page(static_cast<vm_size_t>(count) * sizeof(VrootCacheEntry));
    vm_offset_t pages = 0, entries = 0;
    if (shared &&
        kmem_alloc(kernel_map, &pages, pageBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) == KERN_SUCCESS &&
        kmem_alloc(kernel_map, &entries, entryBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_ZERO), VM_KERN_MEMORY_SECURITY) == KERN_SUCCESS &&
        (shared->lock = IOLockAlloc())) {
        shared->cache.pages = reinterpret_cast<uint8_t *>(pages);
        shared->cache.entries = reinterpret_cast<VrootCacheEntry *>(entries);
        shared->cache.count = count;
        shared->mib = mib;
        shared->wiredBytes = pageBytes + entryBytes;
        gVrootShared = shared;
        IOLog("OPD2515-RootWindows: vroot page cache allocated: %u MiB (%u table pages)\n", mib, count);
        return shared;
    }
    if (entries) kmem_free(kernel_map, entries, entryBytes);
    if (pages) kmem_free(kernel_map, pages, pageBytes);
    if (shared) IOFree(shared, sizeof(VrootShared));
    return nullptr;
}

struct VrootWindowOps {
    VrootShared *shared;
    const UfsPartitionSource *src;
    void lock() { IOLockLock(shared->lock); }
    void unlock() { IOLockUnlock(shared->lock); }
    void sleep(void *event) { IOLockSleep(shared->lock, event, THREAD_UNINT); }
    void wakeup(void *event) { IOLockWakeup(shared->lock, event, false); }
    bool readPage(const VrootTable &table, uint64_t page, void *dst) {
        const uint64_t at = table.tableOffset + page * kBlock;
        if (at + kBlock > src->partBytes) return false;
        return ufsReadPartition(*src, at, kBlock, dst) == kIOReturnSuccess;
    }
    bool sha256(const void *data, size_t bytes, uint8_t out[32]) {
        return vr_xnu_crypto.sha256(data, bytes, out) != 0;
    }
};

}  // namespace

class Opd2515RootWindow : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(Opd2515RootWindow)

    const UfsPartitionSource *src = nullptr;
    char label[32] = {};
    char product[48] = {};
    uint64_t offset = 0;
    uint64_t capacity = 0;  // 512-byte sectors
    struct vr_view verified = {};
    vm_offset_t verifiedStorage = 0;
    vm_size_t verifiedStorageBytes = 0;

    struct VrootTable table = {};
    VrootShared *shared = nullptr;
    vm_offset_t tableHashStorage = 0, tableIndexStorage = 0;
    vm_size_t tableHashBytes = 0, tableIndexBytes = 0;
    mutable uint8_t envelopeDigest[kDigestBytes] = {};
    mutable volatile bool envelopeDigestReady = false;

    static constexpr unsigned kReadPool = 8;
    unsigned char *snapshotPool[kReadPool] = {};
    uint32_t poolInUseMask = 0;
    IOLock *lock = nullptr;
    uint32_t traceReads = 0;

    unsigned acquireBuf(unsigned char **outBuf);
    void releaseBuf(unsigned slot);
    IOReturn readVerified(uint64_t sector, uint32_t bytes, unsigned char *buf);
    bool cachedEnvelopeDigest(uint8_t out[kDigestBytes]) const;
    bool configureCachedTable(const uint8_t *manifest, uint64_t hashBytes, uint64_t at);
    void cachedTableUndo();

public:
    bool configure(const UfsPartitionSource *source, const char *name, uint64_t at, uint64_t bytes,
                   const uint8_t imageSha[32], uint64_t tableOffset, uint64_t tableBytes);
    bool authenticatesVolume(const char *uuid, uint8_t *manifestDigest = nullptr) const;
    bool tableCached() const { return table.pageHashes != nullptr; }
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("OPD2515"); }
    char *getProductString() override { return product; }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("verified root window, read-only"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity ? capacity - 1 : 0; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        if (present) *present = (src != nullptr);
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn doSynchronizeCache() override { return src ? kIOReturnSuccess : kIOReturnNotReady; }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(Opd2515RootWindow, IOBlockStorageDevice)

void Opd2515RootWindow::cachedTableUndo()
{
    if (tableHashStorage) { kmem_free(kernel_map, tableHashStorage, tableHashBytes); tableHashStorage = 0; }
    tableHashBytes = 0;
    if (tableIndexStorage) { kmem_free(kernel_map, tableIndexStorage, tableIndexBytes); tableIndexStorage = 0; }
    tableIndexBytes = 0;
    if (verifiedStorage) { kmem_free(kernel_map, verifiedStorage, verifiedStorageBytes); verifiedStorage = 0; }
    verifiedStorageBytes = 0;
    verified = {};
    table = {};
}

bool Opd2515RootWindow::configureCachedTable(const uint8_t *manifest, uint64_t hashBytes, uint64_t at)
{
    const uint64_t head = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
    const uint64_t pages = (hashBytes + kBlock - 1) / kBlock;
    if (!hashBytes || pages > UINT32_MAX) return false;

    verifiedStorageBytes = round_page(kBlock);
    if (kmem_alloc(kernel_map, &verifiedStorage, verifiedStorageBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA | KMA_ZERO),
                   VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
        verifiedStorage = 0;
        return false;
    }
    auto *header = reinterpret_cast<uint8_t *>(verifiedStorage);
    memcpy(header, manifest, head);
    auto *key = header + kBlock - VR_KEY_BYTES;
    memcpy(key, verified_root_key, VR_KEY_BYTES);
    if (vr_open_header(header, head, key, 1, &vr_xnu_crypto, &verified) != VR_OK ||
        verified.image_bytes != capacity * 512 || verified.block_count * 32 != hashBytes) {
        cachedTableUndo();
        return false;
    }

    tableHashBytes = round_page(static_cast<vm_size_t>(pages * 32));
    tableIndexBytes = round_page(static_cast<vm_size_t>(pages * sizeof(uint32_t)));
    if (tableHashBytes < pages * 32 || tableIndexBytes < pages * sizeof(uint32_t) ||
        kmem_alloc(kernel_map, &tableHashStorage, tableHashBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS ||
        kmem_alloc(kernel_map, &tableIndexStorage, tableIndexBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_ZERO), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
        cachedTableUndo();
        return false;
    }

    auto *pageHashes = reinterpret_cast<uint8_t *>(tableHashStorage);
    auto *scratch = static_cast<uint8_t *>(IOMalloc(kChunk));
    if (!scratch) {
        cachedTableUndo();
        return false;
    }

    auto *whole = static_cast<SHA256_CTX *>(IOMallocZero(sizeof(SHA256_CTX)));
    auto *outer = static_cast<SHA384_CTX *>(IOMallocZero(sizeof(SHA384_CTX)));
    if (!whole || !outer) {
        if (outer) IOFree(outer, sizeof(SHA384_CTX));
        if (whole) IOFree(whole, sizeof(SHA256_CTX));
        IOFree(scratch, kChunk);
        cachedTableUndo();
        return false;
    }
    SHA256_Init(whole);
    SHA384_Init(outer);
    SHA384_Update(outer, header, head);
    uint64_t done = 0;
    bool good = true;
    while (good && done < hashBytes) {
        const uint64_t left = hashBytes - done;
        const uint64_t want = left > kChunk ? kChunk : (left + kBlock - 1) & ~(kBlock - 1);
        if (at + done + want > src->partBytes ||
            ufsReadPartition(*src, at + done, want, scratch) != kIOReturnSuccess) {
            good = false;
            break;
        }
        const size_t valid = static_cast<size_t>(left < want ? left : want);
        SHA256_Update(whole, scratch, valid);
        SHA384_Update(outer, scratch, valid);
        for (uint64_t pageAt = 0; pageAt < want; pageAt += kBlock) {
            if (done + pageAt >= hashBytes) break;
            const uint64_t pageLeft = hashBytes - (done + pageAt);
            const size_t length = pageLeft < kBlock ? static_cast<size_t>(pageLeft) : kBlock;
            if (vr_xnu_crypto.sha256(scratch + pageAt, length, pageHashes + (done + pageAt) / kBlock * 32) == 0) {
                good = false;
                break;
            }
        }
        done += want;
    }
    uint8_t digest[32];
    uint8_t envDig[kDigestBytes];
    SHA256_Final(digest, whole);
    SHA384_Final(envDig, outer);
    IOFree(outer, sizeof(SHA384_CTX));
    IOFree(whole, sizeof(SHA256_CTX));
    IOFree(scratch, kChunk);

    if (!good || !vrootSame(digest, manifest + 88, 32) ||
        mach_vm_protect(kernel_map, tableHashStorage, tableHashBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
        cachedTableUndo();
        return false;
    }

    memcpy(envelopeDigest, envDig, sizeof(envelopeDigest));
    __atomic_store_n(&envelopeDigestReady, true, __ATOMIC_RELEASE);

    table.pageHashes = pageHashes;
    table.where = reinterpret_cast<uint32_t *>(tableIndexStorage);
    table.tableBytes = hashBytes;
    table.pages = pages;
    table.tableOffset = at;
    return true;
}

bool Opd2515RootWindow::configure(const UfsPartitionSource *source, const char *name, uint64_t at, uint64_t bytes,
                                  const uint8_t imageSha[32], uint64_t tableOffset, uint64_t tableBytes)
{
    if (!source || !bytes || (at & (kBlock - 1)) || (bytes & (kBlock - 1))) return false;
    src = source;
    strlcpy(label, name, sizeof(label));
    snprintf(product, sizeof(product), "OPD2515 root window %s", label);
    offset = at;
    capacity = bytes / 512;

    if (!verified_root_policy_count || verified_root_policy_count > 16) return false;
    const uint8_t *manifest = nullptr;
    uint64_t manifestBytes = 0;
    for (uint64_t index = 0; index < verified_root_policy_count; ++index) {
        const auto &policy = verified_root_policies[index];
        if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) return false;
        if (le64(policy.manifest + 24) != bytes || memcmp(policy.manifest + 56, imageSha, 32)) continue;
        if (manifest) {
            __atomic_fetch_add(&opd2515_root_window_ambiguous_policies, 1, __ATOMIC_RELAXED);
            return false;
        }
        manifest = policy.manifest;
        manifestBytes = policy.manifestBytes;
    }
    if (!manifest) return false;

    const uint64_t blocks = le64(manifest + 32);
    const uint64_t head = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
    if (blocks > (UINT64_MAX - head) / 32) return false;
    const uint64_t envelope = head + blocks * 32;
    const bool headerOnly = manifestBytes == head;
    if (headerOnly ? (tableBytes != blocks * 32 || !tableBytes) : (manifestBytes != envelope)) return false;

    shared = gVrootShared;
    if (!(headerOnly && shared && configureCachedTable(manifest, blocks * 32, tableOffset))) {
        shared = nullptr;
        const vm_size_t storageBytes = round_page(static_cast<vm_size_t>(envelope));
        if (storageBytes < envelope) return false;
        verifiedStorageBytes = storageBytes + round_page(kBlock);
        if (kmem_alloc(kernel_map, &verifiedStorage, verifiedStorageBytes,
                       static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                       VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
            verifiedStorage = 0;
            return false;
        }
        auto *storage = reinterpret_cast<uint8_t *>(verifiedStorage);
        memcpy(storage, manifest, headerOnly ? head : envelope);
        if (headerOnly) {
            const uint64_t whole = tableBytes & ~(kBlock - 1);
            const uint64_t tail = tableBytes - whole;
            if (whole && ufsReadPartition(*src, tableOffset, whole, storage + head) != kIOReturnSuccess) return false;
            if (tail) {
                auto *bounce = static_cast<uint8_t *>(IOMallocZero(kBlock));
                bool ok = bounce && ufsReadPartition(*src, tableOffset + whole, kBlock, bounce) == kIOReturnSuccess;
                if (ok) memcpy(storage + head + whole, bounce, tail);
                if (bounce) IOFree(bounce, kBlock);
                if (!ok) return false;
            }
        }
        auto *key = storage + storageBytes;
        memcpy(key, verified_root_key, VR_KEY_BYTES);
        if (mach_vm_protect(kernel_map, verifiedStorage, verifiedStorageBytes,
                            TRUE, VM_PROT_READ) != KERN_SUCCESS) return false;
        if (vr_open(storage, envelope, key, 1, &vr_xnu_crypto, &verified) != VR_OK ||
            verified.image_bytes != bytes) return false;
    }

    // Identify as internal virtual SSD so Disk Arbitration does not defer mounts or unmount App cryptex.
    if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
        OSString *loc = OSString::withCString(kIOPropertyInternalKey);
        OSString *ic = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        if (loc && ic && proto->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc) &&
            proto->setObject(kIOPropertyPhysicalInterconnectTypeKey, ic)) {
            setProperty(kIOPropertyProtocolCharacteristicsKey, proto);
        }
        OSSafeReleaseNULL(ic);
        OSSafeReleaseNULL(loc);
        proto->release();
    }
    if (OSDictionary *dev = OSDictionary::withCapacity(1)) {
        if (OSString *ssd = OSString::withCString(kIOPropertyMediumTypeSolidStateKey)) {
            if (dev->setObject(kIOPropertyMediumTypeKey, ssd)) {
                setProperty(kIOPropertyDeviceCharacteristicsKey, dev);
            }
            ssd->release();
        }
        dev->release();
    }

    setProperty(kIOMaximumByteCountReadKey, static_cast<uint64_t>(kChunk), 64);
    setProperty(kIOMaximumByteCountWriteKey, static_cast<uint64_t>(0), 64);
    setProperty(kIOMaximumBlockCountReadKey, static_cast<uint64_t>(kChunk / 512), 64);
    setProperty(kIOMaximumBlockCountWriteKey, static_cast<uint64_t>(0), 64);

    lock = IOLockAlloc();
    if (!lock) return false;
    for (unsigned i = 0; i < kReadPool; ++i) {
        snapshotPool[i] = static_cast<unsigned char *>(IOMalloc(kChunk + kBlock));
        if (!snapshotPool[i]) return false;
    }
    poolInUseMask = 0;
    return true;
}

bool Opd2515RootWindow::cachedEnvelopeDigest(uint8_t out[kDigestBytes]) const
{
    if (!envelopeDigestReady) {
        auto *buffer = static_cast<uint8_t *>(IOMalloc(kChunk));
        if (!buffer) return false;
        const auto *header = reinterpret_cast<const uint8_t *>(verifiedStorage);
        SHA256_CTX whole;
        SHA384_CTX outer;
        SHA256_Init(&whole);
        SHA384_Init(&outer);
        SHA384_Update(&outer, header, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
        bool good = true;
        uint64_t done = 0;
        while (good && done < table.tableBytes) {
            const uint64_t left = table.tableBytes - done;
            const uint64_t want = left > kChunk ? kChunk : (left + kBlock - 1) & ~(kBlock - 1);
            if (table.tableOffset + done + want > src->partBytes ||
                ufsReadPartition(*src, table.tableOffset + done, want, buffer) != kIOReturnSuccess) {
                good = false;
                break;
            }
            const size_t valid = static_cast<size_t>(left < want ? left : want);
            SHA256_Update(&whole, buffer, valid);
            SHA384_Update(&outer, buffer, valid);
            done += want;
        }
        uint8_t digest[32], envelope[kDigestBytes];
        SHA256_Final(digest, &whole);
        SHA384_Final(envelope, &outer);
        IOFree(buffer, kChunk);
        if (!good || !vrootSame(digest, header + 88, 32)) return false;
        memcpy(envelopeDigest, envelope, sizeof(envelope));
        __atomic_store_n(&envelopeDigestReady, true, __ATOMIC_RELEASE);
    }
    memcpy(out, envelopeDigest, kDigestBytes);
    return true;
}

bool Opd2515RootWindow::authenticatesVolume(const char *uuid, uint8_t *manifestDigest) const
{
    if (!uuid || !verifiedStorage || !(verified.hashes || (shared && table.pageHashes)) || !snapshotPool[0] || !src)
        return false;
    static const char hex[] = "0123456789ABCDEF";
    char expected[37];
    unsigned at = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) expected[at++] = '-';
        expected[at++] = hex[verified.volume_uuid[i] >> 4];
        expected[at++] = hex[verified.volume_uuid[i] & 15];
    }
    expected[at] = 0;
    if (strcmp(uuid, expected)) return false;
    if (manifestDigest) {
        if (!verified.hashes) {
            if (!cachedEnvelopeDigest(manifestDigest)) return false;
        } else {
            const uint64_t bytes = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
            SHA384_CTX context;
            SHA384_Init(&context);
            SHA384_Update(&context, reinterpret_cast<const void *>(verifiedStorage), bytes);
            SHA384_Final(manifestDigest, &context);
        }
    }
    return true;
}

unsigned Opd2515RootWindow::acquireBuf(unsigned char **outBuf)
{
    IOLockLock(lock);
    while (poolInUseMask == ((1u << kReadPool) - 1u)) {
        IOLockSleep(lock, &poolInUseMask, THREAD_UNINT);
    }
    unsigned slot = 0;
    while (slot < kReadPool && ((poolInUseMask >> slot) & 1u)) ++slot;
    poolInUseMask |= (1u << slot);
    *outBuf = snapshotPool[slot];
    IOLockUnlock(lock);
    return slot;
}

void Opd2515RootWindow::releaseBuf(unsigned slot)
{
    IOLockLock(lock);
    poolInUseMask &= ~(1u << slot);
    IOLockWakeup(lock, &poolInUseMask, true);
    IOLockUnlock(lock);
}

IOReturn Opd2515RootWindow::readVerified(uint64_t sector, uint32_t bytes, unsigned char *buf)
{
    if (!bytes || bytes > kChunk || (bytes & 511) || sector >= capacity || bytes / 512 > capacity - sector)
        return kIOReturnBadArgument;
    if (!verified.hashes && !shared) return kIOReturnNotReady;

    const uint64_t begin = sector * 512, end = begin + bytes;
    const uint64_t alignedBegin = begin & ~(kBlock - 1);
    const uint64_t alignedEnd = (end + kBlock - 1) & ~(kBlock - 1);
    const uint32_t span = static_cast<uint32_t>(alignedEnd - alignedBegin);

    IOReturn status = ufsReadPartition(*src, offset + alignedBegin, span, buf);
    if (status != kIOReturnSuccess) {
        __atomic_fetch_add(&opd2515_root_window_read_failures, 1, __ATOMIC_RELAXED);
        return status;
    }

    VrootWindowOps ops = {shared, src};
    for (uint32_t at = 0; at < span; at += kBlock) {
        const uint64_t index = (alignedBegin + at) / kBlock;
        const int verdict = verified.hashes
            ? vr_verify_block(&verified, index, buf + at, kBlock, &vr_xnu_crypto)
            : vrootVerifyBlock(shared->cache, ops, table, verified, index, buf + at, kBlock, &vr_xnu_crypto);
        if (verdict != VR_OK) {
            __atomic_fetch_add(&opd2515_root_window_integrity_failures, 1, __ATOMIC_RELAXED);
            bzero(buf, span);
            return kIOReturnNotPrivileged;
        }
        __atomic_fetch_add(&opd2515_root_window_verified_blocks, 1, __ATOMIC_RELAXED);
    }
    if (begin != alignedBegin) memmove(buf, buf + (begin - alignedBegin), bytes);
    return kIOReturnSuccess;
}

IOReturn Opd2515RootWindow::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                             IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!snapshotPool[0] || !lock || !buffer || !completion || !completion->action || !count || block >= capacity ||
        count > capacity - block || buffer->getLength() < count * 512) return kIOReturnBadArgument;
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;

    uint64_t actual = 0;
    IOReturn result = kIOReturnNotReady;
    const uint32_t seq = __atomic_add_fetch(&traceReads, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&opd2515_root_window_requests, 1, __ATOMIC_RELAXED);
    unsigned char *buf = nullptr;
    const unsigned slot = acquireBuf(&buf);
    while (src && actual < count * 512) {
        const uint32_t bytes = static_cast<uint32_t>(
            (count * 512 - actual > kChunk) ? kChunk : (count * 512 - actual));
        result = readVerified(block + actual / 512, bytes, buf);
        if (result != kIOReturnSuccess) break;
        if (buffer->writeBytes(actual, buf, bytes) != bytes) {
            result = kIOReturnIOError;
            break;
        }
        actual += bytes;
    }
    releaseBuf(slot);
    if (seq <= 3 || result != kIOReturnSuccess) {
        IOLog("OPD2515-RootWindows: read #%u %s blk=%llu cnt=%llu -> 0x%x (%llu B)\n",
              seq, label, (unsigned long long)block, (unsigned long long)count,
              result, (unsigned long long)actual);
    }
    completion->action(completion->target, completion->parameter, result, actual);
    return kIOReturnSuccess;
}

void Opd2515RootWindow::free()
{
    if (shared && table.pageHashes && src) {
        VrootWindowOps ops = {shared, src};
        vrootTableDrop(shared->cache, ops, table);
    }
    for (unsigned i = 0; i < kReadPool; ++i) {
        if (snapshotPool[i]) { IOFree(snapshotPool[i], kChunk + kBlock); snapshotPool[i] = nullptr; }
    }
    if (lock) { IOLockFree(lock); lock = nullptr; }
    if (tableHashStorage) { kmem_free(kernel_map, tableHashStorage, tableHashBytes); tableHashStorage = 0; }
    if (tableIndexStorage) { kmem_free(kernel_map, tableIndexStorage, tableIndexBytes); tableIndexStorage = 0; }
    if (verifiedStorage) { kmem_free(kernel_map, verifiedStorage, verifiedStorageBytes); verifiedStorage = 0; }
    IOBlockStorageDevice::free();
}

namespace {

bool findLun0Partition(uint64_t lunBlocks, const char *wantedName, PartitionSpan *out)
{
    auto *hdr = static_cast<uint8_t *>(IOMallocZero(kBlock));
    auto *ents = static_cast<uint8_t *>(IOMallocZero(4 * kBlock));
    bool found = false;
    do {
        if (!hdr || !ents || lunBlocks < 16) break;
        if (sm8845_ufs_read_blocks(1, 1, hdr) != 0) break;
        if (memcmp(hdr, "EFI PART", 8) != 0 || le32(hdr + 12) != 92) break;
        uint8_t copy[92];
        memcpy(copy, hdr, sizeof(copy));
        bzero(copy + 16, 4);
        if (crc32Le(copy, sizeof(copy)) != le32(hdr + 16)) break;

        const uint64_t entLba = le64(hdr + 72);
        const uint32_t entCount = le32(hdr + 80);
        const uint32_t entSize = le32(hdr + 84);
        if (entSize != 128 || !entCount || entCount > 128) break;
        const uint32_t entBytes = entCount * entSize;
        const uint32_t entBlocks = (entBytes + kBlock - 1) / kBlock;
        if (entBlocks > 4 || entLba + entBlocks > lunBlocks) break;
        if (sm8845_ufs_read_blocks(entLba, entBlocks, ents) != 0) break;
        if (crc32Le(ents, entBytes) != le32(hdr + 88)) break;

        for (uint32_t i = 0; i < entCount; ++i) {
            const uint8_t *e = ents + 128 * i;
            if (!gptNameIs(e + 56, wantedName)) continue;
            const uint64_t first = le64(e + 32);
            const uint64_t last = le64(e + 40);
            if (first && first <= last && last < lunBlocks) {
                out->first = first;
                out->last = last;
                out->found = true;
                found = true;
            }
            break;
        }
    } while (false);

    if (hdr) IOFree(hdr, kBlock);
    if (ents) IOFree(ents, 4 * kBlock);
    return found;
}

int verifiedVolumeQuery(dev_t device, const char *expectedUUID, uint8_t *manifestDigest)
{
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSDictionary *properties = OSDictionary::withCapacity(2);
    OSNumber *mjr = OSNumber::withNumber(static_cast<unsigned>(major(static_cast<uint32_t>(device))), 32);
    OSNumber *mnr = OSNumber::withNumber(static_cast<unsigned>(minor(static_cast<uint32_t>(device))), 32);
    bool ready = matching && properties && mjr && mnr &&
                 properties->setObject(kIOBSDMajorKey, mjr) && properties->setObject(kIOBSDMinorKey, mnr) &&
                 matching->setObject("IOPropertyMatch", properties);
    OSSafeReleaseNULL(mnr);
    OSSafeReleaseNULL(mjr);
    OSSafeReleaseNULL(properties);
    OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!iterator) return 0;

    bool authenticated = false;
    unsigned matches = 0;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *media = OSDynamicCast(IOService, object);
        if (!media) continue;
        if (++matches != 1) { authenticated = false; break; }
        OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
        if (!uuid || uuid->getLength() != 36 ||
            (expectedUUID && strcmp(expectedUUID, uuid->getCStringNoCopy()))) continue;
        unsigned depth = 0;
        for (IOService *provider = media; provider && depth < 64; provider = provider->getProvider(), ++depth) {
            Opd2515RootWindow *win = OSDynamicCast(Opd2515RootWindow, provider);
            if (win) {
                authenticated = win->authenticatesVolume(uuid->getCStringNoCopy(), manifestDigest);
                break;
            }
        }
    }
    iterator->release();
    IOLog("OPD2515-RootWindows: verifiedVolumeQuery dev=0x%x want=%s -> auth=%u matches=%u\n",
          static_cast<unsigned>(device), expectedUUID ? expectedUUID : "*",
          authenticated ? 1u : 0u, matches);
    if (!authenticated || matches != 1) {
        if (manifestDigest) bzero(manifestDigest, kDigestBytes);
        return 0;
    }
    return 1;
}

}  // namespace

extern "C" {

int native_ufs_block_authenticates(IOService *provider, const char *uuid, uint8_t *digest)
{
    Opd2515RootWindow *win = OSDynamicCast(Opd2515RootWindow, provider);
    if (!win) return -1;
    return win->authenticatesVolume(uuid, digest) ? 1 : 0;
}

int native_verified_block_root_authorized(dev_t device)
{
    return verifiedVolumeQuery(device, nullptr, nullptr);
}

int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48])
{
    if (!digest) return 0;
    bzero(digest, kDigestBytes);
    if (!uuid || strlen(uuid) != 36) return 0;
    return verifiedVolumeQuery(device, uuid, digest);
}

int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size)
{
    if (!uuid || !device || !path || size < 6 || strlen(uuid) != 36) return 0;
    *device = NODEV;
    path[0] = 0;

    unsigned matches = 0;
    bool authenticated = false;
    dev_t candidate = NODEV;
    char candidatePath[64] = {};

    // Wait up to 10 s for APFS container probing on SystemOS/App IOMedia to finish
    // so concurrent kernel probes (e.g. GPU bring-up) never race mountroot().
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        OSDictionary *matching = IOService::serviceMatching("IOMedia");
        OSDictionary *properties = OSDictionary::withCapacity(1);
        OSString *wanted = OSString::withCString(uuid);
        bool ready = matching && properties && wanted && properties->setObject("UUID", wanted) &&
                     matching->setObject("IOPropertyMatch", properties);
        OSSafeReleaseNULL(wanted);
        OSSafeReleaseNULL(properties);
        OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
        OSSafeReleaseNULL(matching);
        if (!iterator) return 0;

        matches = 0;
        authenticated = false;
        candidate = NODEV;
        candidatePath[0] = 0;
        while (OSObject *object = iterator->getNextObject()) {
            IOService *media = OSDynamicCast(IOService, object);
            if (!media) continue;
            if (++matches != 1) { authenticated = false; break; }
            OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
            OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
            OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
            OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
            if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
                !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
                mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
            candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
            if (!native_verified_block_root_authorized(candidate)) continue;
            snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
            authenticated = true;
        }
        iterator->release();
        if (authenticated && matches == 1) break;
        if (matches > 1) break;
        IOSleep(100);
    }

    IOLog("OPD2515-RootWindows: volumeDevice uuid=%s -> auth=%u matches=%u path=%s\n",
          uuid, authenticated ? 1u : 0u, matches, authenticated ? candidatePath : "-");
    if (!authenticated || matches != 1) return 0;
    *device = candidate;
    strlcpy(path, candidatePath, size);
    return 1;
}

unsigned opd2515_root_windows_start(IOService *provider, uint64_t lunBlocks, uint32_t blkSize)
{
    if (!provider || !lunBlocks || blkSize != kBlock) return 0;
    if (!verified_root_policy_count) {
        IOLog("OPD2515-RootWindows: skipped (no authenticated root policies)\n");
        return 0;
    }

    char partName[36] = "unixnu";
    PE_parse_boot_argn("opd2515-root-part", partName, sizeof(partName));

    PartitionSpan part = {};
    if (!findLun0Partition(lunBlocks, partName, &part)) {
        IOLog("OPD2515-RootWindows: GPT partition '%s' not found on LUN 0 (waiting for dual-boot setup)\n", partName);
        return 0;
    }

    const uint64_t partBlocks = part.last - part.first + 1;
    gUfsRootSource.partFirstLba = part.first;
    gUfsRootSource.partBytes = partBlocks * kBlock;
    if (!gUfsRootSource.ufsLock) gUfsRootSource.ufsLock = IOLockAlloc();
    if (!gUfsRootSource.ufsLock) return 0;

    IOLog("OPD2515-RootWindows: found partition '%s' LBA %llu..%llu (%llu MiB)\n",
          partName, (unsigned long long)part.first, (unsigned long long)part.last,
          (unsigned long long)(gUfsRootSource.partBytes >> 20));

    auto *blk0 = static_cast<uint8_t *>(IOMallocZero(kBlock));
    auto *blk1 = static_cast<uint8_t *>(IOMallocZero(kBlock));
    auto *innerEnts = static_cast<uint8_t *>(IOMallocZero(4 * kBlock));
    auto *manifest = static_cast<uint8_t *>(IOMallocZero(kBlock));

    const char *why = nullptr;
    bool innerGpt = false;
    PartitionSpan osPart, systemPart, appPart, vrootPart;
    RootEntry list[8] = {};
    unsigned count = 0;
    unsigned published = 0;

    do {
        if (!blk0 || !blk1 || !innerEnts || !manifest) { why = "no memory"; break; }
        if (gUfsRootSource.partBytes < 16 * kBlock) { why = "partition too small"; break; }
        if (ufsReadPartition(gUfsRootSource, 0, kBlock, blk0) != kIOReturnSuccess) {
            why = "partition block 0 unreadable";
            break;
        }
        if (memcmp(blk0, "SHNGROOT", 8) == 0) {
            // Layout A: UniXNU standard SHNGROOT v1/v2 directly at partition offset 0.
            memcpy(manifest, blk0, kBlock);
        } else if (ufsReadPartition(gUfsRootSource, kBlock, kBlock, blk1) == kIOReturnSuccess &&
                   memcmp(blk1, "EFI PART", 8) == 0 && le32(blk1 + 12) == 92) {
            // Layout B: inner GPT (os-a / systemos-a / app-a / vroot-a).
            innerGpt = true;
            uint8_t copy[92];
            memcpy(copy, blk1, sizeof(copy));
            bzero(copy + 16, 4);
            if (crc32Le(copy, sizeof(copy)) != le32(blk1 + 16) || le64(blk1 + 24) != 1 ||
                le64(blk1 + 72) != 2 || le32(blk1 + 80) != 128 || le32(blk1 + 84) != 128) {
                why = "inner GPT header refused";
                break;
            }
            if (ufsReadPartition(gUfsRootSource, 2 * kBlock, 4 * kBlock, innerEnts) != kIOReturnSuccess ||
                crc32Le(innerEnts, 4 * kBlock) != le32(blk1 + 88)) {
                why = "inner GPT entries refused";
                break;
            }
            for (unsigned i = 0; i < 128; ++i) {
                const uint8_t *e = innerEnts + 128 * i;
                PartitionSpan *p = gptNameIs(e + 56, "os-a") ? &osPart :
                                   gptNameIs(e + 56, "systemos-a") ? &systemPart :
                                   gptNameIs(e + 56, "app-a") ? &appPart :
                                   gptNameIs(e + 56, "vroot-a") ? &vrootPart : nullptr;
                if (!p) continue;
                p->first = le64(e + 32);
                p->last = le64(e + 40);
                p->found = p->first <= p->last && p->last < partBlocks;
            }
            if (!osPart.found || !systemPart.found || !vrootPart.found) {
                why = "inner GPT missing os-a/systemos-a/vroot-a";
                break;
            }
            if (ufsReadPartition(gUfsRootSource, vrootPart.first * kBlock, kBlock, manifest) != kIOReturnSuccess) {
                why = "vroot-a unreadable";
                break;
            }
        } else {
            why = "no SHNGROOT manifest or inner GPT in partition";
            break;
        }

        const uint32_t ver = le32(manifest + 8);
        count = le32(manifest + 12);
        if (memcmp(manifest, "SHNGROOT", 8) != 0 || (ver != 1 && ver != 2) || !count || count > 8) {
            why = "invalid SHNGROOT header";
            break;
        }
        uint8_t digest[32];
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, manifest, 4064);
        SHA256_Final(digest, &ctx);
        if (memcmp(digest, manifest + 4064, 32) != 0) {
            why = "SHNGROOT manifest SHA-256 mismatch";
            break;
        }
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t *e = manifest + 24 + 128 * i;
            memcpy(list[i].name, e, 32);
            list[i].name[32] = 0;
            list[i].offset = le64(e + 32);
            list[i].size = le64(e + 40);
            list[i].block = le32(e + 48);
            list[i].flags = le32(e + 52);
            memcpy(list[i].sha, e + 56, 32);
        }
    } while (false);

    if (!why) {
        uint32_t cacheMiB = 0; // Default wired full .vroot tables (136 MiB / 10.32 GiB RAM); override with vroot-cache-mb=16
        PE_parse_boot_argn("vroot-cache-mb", &cacheMiB, sizeof(cacheMiB));
        if (cacheMiB > 0) vrootSharedInit(cacheMiB);

        IOLog("OPD2515-RootWindows: %s SHNGROOT v%u with %u entries\n",
              innerGpt ? "inner-GPT" : "direct", le32(manifest + 8), count);

        // Compute the read-only SHNGROOT high-water mark and validate the middle Data window
        // inside unixnu: [part.first + 20 GiB .. part.last + 1 - 1 GiB].
        {
            uint64_t rootEndBytes = kBlock;
            for (unsigned i = 0; i < count; ++i) {
                const uint64_t end = list[i].offset + list[i].size;
                if (end > rootEndBytes) rootEndBytes = end;
            }
            const uint64_t rootEndBlocks = (rootEndBytes + kBlock - 1) / kBlock;
            constexpr uint64_t kRootGuardBlocks = (20ULL << 30) / kBlock;   // 20 GiB front reserve
            constexpr uint64_t kTailGuardBlocks = (1ULL << 30) / kBlock;    // 1 GiB tail reserve
            constexpr uint64_t kNeed306GiB = 1ULL + 2448ULL + 306ULL * 262144ULL;  // 80,218,513 blocks
            if (rootEndBlocks + 1024ULL <= kRootGuardBlocks &&
                partBlocks > kRootGuardBlocks + kTailGuardBlocks) {
                const uint64_t winFirst = part.first + kRootGuardBlocks;
                const uint64_t winRoom = (part.last + 1ULL - kTailGuardBlocks) - winFirst;
                uint8_t peek[16] = {};
                if (auto *pblk = static_cast<uint8_t *>(IOMallocZero(kBlock))) {
                    if (sm8845_ufs_read_blocks(winFirst, 1, pblk) == 0) {
                        memcpy(peek, pblk, sizeof(peek));
                    }
                    IOFree(pblk, kBlock);
                }
                gDataStore.firstLba = winFirst;
                gDataStore.roomBlocks = winRoom;
                __atomic_store_n(&gDataStore.ready, true, __ATOMIC_RELEASE);
                IOLog("OPD2515-DATA: window READY LBA %llu..%llu (%llu blocks / %llu MiB) root_end=%llu MiB 306GiB_fit=%s blk0=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                      (unsigned long long)winFirst, (unsigned long long)(winFirst + winRoom - 1ULL),
                      (unsigned long long)winRoom, (unsigned long long)((winRoom * kBlock) >> 20),
                      (unsigned long long)(rootEndBytes >> 20),
                      winRoom >= kNeed306GiB ? "YES" : "NO",
                      peek[0], peek[1], peek[2], peek[3], peek[4], peek[5], peek[6], peek[7]);
            } else {
                IOLog("OPD2515-DATA: window unavailable (root_end=%llu blks, part=%llu blks)\n",
                      (unsigned long long)rootEndBlocks, (unsigned long long)partBlocks);
            }
        }

        const uint64_t vrootT0 = rootNowMs();
        IOLog("[boot-ms] vroot_start t=%llu cache_mb=%u\n", (unsigned long long)vrootT0, cacheMiB);
        sm8845_usbcon_printf("[boot-ms] vroot_start t=%llu cache_mb=%u\r\n", (unsigned long long)vrootT0, cacheMiB);

        Opd2515RootWindow *staged[8] = {};
        unsigned stagedIdx[8] = {};
        unsigned stagedCount = 0;

        for (unsigned i = 0; i < count; ++i) {
            if (list[i].flags != 1 || list[i].block != 512) continue;
            if ((list[i].offset & (kBlock - 1)) || (list[i].size & (kBlock - 1)) ||
                !list[i].size || list[i].offset + list[i].size > gUfsRootSource.partBytes) {
                IOLog("OPD2515-RootWindows: window %s refused (bounds)\n", list[i].name);
                continue;
            }
            if (innerGpt) {
                const PartitionSpan *p = !strcmp(list[i].name, "OS") ? &osPart :
                                         !strcmp(list[i].name, "SystemOS") ? &systemPart :
                                         !strcmp(list[i].name, "App") ? &appPart : nullptr;
                if (!p || !insideSpan(*p, list[i].offset, list[i].size)) {
                    IOLog("OPD2515-RootWindows: window %s refused (outside inner partition)\n", list[i].name);
                    continue;
                }
            }
            char tableName[40];
            snprintf(tableName, sizeof(tableName), "%s.vroot", list[i].name);
            uint64_t tableOffset = 0, tableBytes = 0;
            for (unsigned j = 0; j < count; ++j) {
                if (list[j].flags == 3 && list[j].block == 4096 && !strcmp(list[j].name, tableName) &&
                    !(list[j].offset & (kBlock - 1)) && list[j].offset + list[j].size <= gUfsRootSource.partBytes) {
                    if (!innerGpt || insideSpan(vrootPart, list[j].offset, list[j].size)) {
                        tableOffset = list[j].offset;
                        tableBytes = list[j].size;
                    }
                }
            }

            IOLog("OPD2515-RootWindows: configuring %s (%llu MiB @ 0x%llx, table %llu B @ 0x%llx)...\n",
                  list[i].name, (unsigned long long)(list[i].size >> 20),
                  (unsigned long long)list[i].offset, (unsigned long long)tableBytes,
                  (unsigned long long)tableOffset);

            Opd2515RootWindow *window = OSTypeAlloc(Opd2515RootWindow);
            bool ok = window && window->init(nullptr) &&
                      window->configure(&gUfsRootSource, list[i].name, list[i].offset, list[i].size,
                                        list[i].sha, tableOffset, tableBytes) &&
                      window->attach(provider);
            if (ok && !window->start(provider)) {
                window->detach(provider);
                ok = false;
            }
            if (!ok) {
                IOLog("OPD2515-RootWindows: window %s FAILED policy/table verification\n", list[i].name);
                OSSafeReleaseNULL(window);
                continue;
            }
            IOLog("OPD2515-RootWindows: configured %s (%s%s)\n",
                  list[i].name, tableBytes ? "header+vroot" : "whole",
                  window->tableCached() ? ", page-cached" : ", wired");
            staged[stagedCount] = window;
            stagedIdx[stagedCount] = i;
            ++stagedCount;
        }

        const uint64_t vrootT1 = rootNowMs();
        IOLog("[boot-ms] vroot_done t=%llu dur_ms=%llu windows=%u\n",
              (unsigned long long)vrootT1, (unsigned long long)(vrootT1 - vrootT0), stagedCount);
        sm8845_usbcon_printf("[boot-ms] vroot_done t=%llu dur_ms=%llu windows=%u\r\n",
                             (unsigned long long)vrootT1, (unsigned long long)(vrootT1 - vrootT0), stagedCount);

        // Register SystemOS / App BEFORE OS so vfs_mountroot() never races SystemOS availability.
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned s = 0; s < stagedCount; ++s) {
                const unsigned i = stagedIdx[s];
                const bool isOs = strcmp(list[i].name, "OS") == 0;
                if ((pass == 0 && isOs) || (pass == 1 && !isOs)) continue;
                Opd2515RootWindow *window = staged[s];
                window->registerService();
                IOLog("OPD2515-RootWindows: published %s (%llu MiB @ 0x%llx%s)\n",
                      list[i].name, (unsigned long long)(list[i].size >> 20),
                      (unsigned long long)list[i].offset,
                      window->tableCached() ? ", page-cached" : ", wired");
                window->release();
                staged[s] = nullptr;
                ++published;
                __atomic_fetch_add(&opd2515_root_windows_published, 1, __ATOMIC_RELAXED);
            }
            if (pass == 0 && stagedCount > 1) {
                IOSleep(150);
            }
        }
        IOLog("[boot-ms] root_windows_published t=%llu published=%u\n",
              (unsigned long long)rootNowMs(), published);
        sm8845_usbcon_printf("[boot-ms] root_windows_published t=%llu published=%u\r\n",
                             (unsigned long long)rootNowMs(), published);
    } else {
        IOLog("OPD2515-RootWindows: skipped (%s)\n", why);
    }

    if (manifest) IOFree(manifest, kBlock);
    if (innerEnts) IOFree(innerEnts, 4 * kBlock);
    if (blk1) IOFree(blk1, kBlock);
    if (blk0) IOFree(blk0, kBlock);
    return published;
}

}  // extern "C"
