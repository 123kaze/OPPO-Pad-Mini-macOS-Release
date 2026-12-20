// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Stage 3 unified read-only UFS 4.0 + VerifiedRoot + RamBlock storage bring-up.
//
// Safety invariant:
// - Opd2515UfsBlockDevice always reports reportWriteProtection() = true and refuses writes.
// - Underlying sm8845_ufs_read_blocks() only issues SCSI READ(16) and has no write opcodes.
// - NativeRamBlock runs strictly in volatile sparse RAM mode (native_ufs_store_mode() == 0).
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
int sm8845_ufs_wait_ready(uint32_t timeout_ms, uint64_t *out_blocks, uint32_t *out_block_size);
int sm8845_ufs_read_blocks(uint64_t lba, uint32_t count, void *dst);
int sm8845_ufs_esp_get_info(uint64_t *first_lba, uint64_t *blocks, int *rw_active, uint32_t *lease_rem_sec);
int sm8845_ufs_esp_rw_active(void);
int sm8845_ufs_esp_write_blocks(uint64_t rel_lba, uint32_t count, const void *src, int fua);
int sm8845_ufs_esp_sync(void);
void sm8845_ufs_irq_handler(void *ctx);
void sm8845_ufs_enable_irq(int on);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
void sm8845_usbcon_printf(const char *fmt, ...);
bool opd2515_root_policies_load(void);
unsigned opd2515_root_windows_start(IOService *provider, uint64_t lunBlocks, uint32_t blkSize);

void opd2515_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
void opd2515_ufs_device_init(void) __asm__("__GLOBAL__sub_I_Opd2515UfsBlockStorage.cpp");
void opd2515_root_windows_init(void) __asm__("__GLOBAL__sub_I_Opd2515RootWindows.cpp");
void opd2515_ram_block_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");

static const OSMetaClass *gOpd2515StorageParent = nullptr;

const OSMetaClass *native_source_storage_parent(void)
{
    if (!gOpd2515StorageParent) panic("OPD2515-Storage: metaclass initialized before IOStorageFamily");
    return gOpd2515StorageParent;
}

volatile uint64_t opd2515_ufs_iokit_reads = 0;
volatile uint64_t opd2515_ufs_iokit_bytes = 0;
volatile uint32_t opd2515_ufs_iokit_write_refusals = 0;
volatile uint32_t opd2515_ufs_iokit_read_errors = 0;
volatile uint64_t opd2515_ufs_esp_reads = 0;
volatile uint64_t opd2515_ufs_esp_writes = 0;
volatile uint32_t opd2515_ufs_esp_write_refusals = 0;
volatile uint32_t opd2515_ufs_esp_errors = 0;
}

namespace {
constexpr uint32_t kChunkBlocks = 64;   // 256 KiB per bounce chunk
constexpr uint32_t kDefaultBlockBytes = 4096;
}

class Opd2515UfsBlockDevice : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(Opd2515UfsBlockDevice)
    uint64_t totalBlocks = 0;
    uint32_t blockBytes = kDefaultBlockBytes;
    uint8_t *bounce = nullptr;
    IOLock *ioLock = nullptr;
    bool online = false;

public:
    bool configure(uint64_t blocks, uint32_t blkSize);
    bool start(IOService *provider) override;
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("SAMSUNG"); }
    char *getProductString() override { return const_cast<char *>("OPD2515 UFS 4.0 LUN0 (RO)"); }
    char *getRevisionString() override { return const_cast<char *>("4.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("SM8845P read-only"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = blockBytes; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = totalBlocks ? totalBlocks - 1 : 0; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        if (present) *present = online;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn doSynchronizeCache() override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(Opd2515UfsBlockDevice, IOBlockStorageDevice)

bool Opd2515UfsBlockDevice::configure(uint64_t blocks, uint32_t blkSize)
{
    if (!blocks || blkSize != kDefaultBlockBytes) return false;
    ioLock = IOLockAlloc();
    bounce = static_cast<uint8_t *>(IOMallocZero(static_cast<size_t>(kChunkBlocks) * blkSize));
    if (!ioLock || !bounce) return false;
    totalBlocks = blocks;
    blockBytes = blkSize;
    online = true;
    return true;
}

bool Opd2515UfsBlockDevice::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) return false;

    setProperty(kIOMaximumBlockCountReadKey, static_cast<uint64_t>(kChunkBlocks), 64);
    setProperty(kIOMaximumByteCountReadKey, static_cast<uint64_t>(kChunkBlocks) * blockBytes, 64);
    setProperty(kIOMaximumBlockCountWriteKey, static_cast<uint64_t>(0), 64);
    setProperty(kIOMaximumByteCountWriteKey, static_cast<uint64_t>(0), 64);

    if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
        if (OSString *s = OSString::withCString(kIOPropertyInternalKey)) {
            proto->setObject(kIOPropertyPhysicalInterconnectLocationKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString("UFS")) {
            proto->setObject(kIOPropertyPhysicalInterconnectTypeKey, s);
            s->release();
        }
        setProperty(kIOPropertyProtocolCharacteristicsKey, proto);
        proto->release();
    }
    if (OSDictionary *dev = OSDictionary::withCapacity(2)) {
        if (OSString *s = OSString::withCString(kIOPropertyMediumTypeSolidStateKey)) {
            dev->setObject(kIOPropertyMediumTypeKey, s);
            s->release();
        }
        setProperty(kIOPropertyDeviceCharacteristicsKey, dev);
        dev->release();
    }

    registerService();
    return true;
}

void Opd2515UfsBlockDevice::free()
{
    online = false;
    if (bounce) {
        IOFree(bounce, static_cast<size_t>(kChunkBlocks) * blockBytes);
        bounce = nullptr;
    }
    if (ioLock) {
        IOLockFree(ioLock);
        ioLock = nullptr;
    }
    IOBlockStorageDevice::free();
}

IOReturn Opd2515UfsBlockDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                                 IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action || !count || block >= totalBlocks ||
        count > totalBlocks - block || buffer->getLength() < count * blockBytes) {
        return kIOReturnBadArgument;
    }
    if (buffer->getDirection() != kIODirectionIn) {
        __atomic_fetch_add(&opd2515_ufs_iokit_write_refusals, 1, __ATOMIC_RELAXED);
        return kIOReturnNotWritable;
    }
    if (!online || !ioLock || !bounce) {
        completion->action(completion->target, completion->parameter, kIOReturnNotReady, 0);
        return kIOReturnSuccess;
    }

    uint64_t doneBlocks = 0;
    IOReturn result = kIOReturnSuccess;

    IOLockLock(ioLock);
    while (doneBlocks < count) {
        const uint32_t take = (count - doneBlocks > kChunkBlocks)
            ? kChunkBlocks
            : static_cast<uint32_t>(count - doneBlocks);
        const uint32_t bytes = take * blockBytes;
        if (sm8845_ufs_read_blocks(block + doneBlocks, take, bounce) != 0) {
            __atomic_fetch_add(&opd2515_ufs_iokit_read_errors, 1, __ATOMIC_RELAXED);
            result = kIOReturnIOError;
            break;
        }
        if (buffer->writeBytes(doneBlocks * blockBytes, bounce, bytes) != bytes) {
            __atomic_fetch_add(&opd2515_ufs_iokit_read_errors, 1, __ATOMIC_RELAXED);
            result = kIOReturnIOError;
            break;
        }
        doneBlocks += take;
    }
    IOLockUnlock(ioLock);

    __atomic_fetch_add(&opd2515_ufs_iokit_reads, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&opd2515_ufs_iokit_bytes, doneBlocks * blockBytes, __ATOMIC_RELAXED);
    completion->action(completion->target, completion->parameter, result, doneBlocks * blockBytes);
    return kIOReturnSuccess;
}

// Lease-gated block device mapping ONLY LUN0 p17 `unixnu_esp` (validated 0700 FAT32).
// Safety invariants:
//   - Never exposes any block outside [espFirstLba .. espFirstLba + totalBlocks).
//   - Content Hint = "EFI" keeps DiskArbitration from auto-mounting onto Desktop/Finder.
//   - Every write direction request is fail-closed unless root `kern.opd2515.esp_rw_lease`
//     is actively leased (enforced here AND again in sm8845_ufs_esp_write_blocks + opd_ufs_permitted).
class Opd2515EspBlockDevice;
static Opd2515EspBlockDevice *gOpd2515EspDev = nullptr;

class Opd2515EspBlockDevice : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(Opd2515EspBlockDevice)
    uint64_t espFirstLba = 0;
    uint64_t totalBlocks = 0;
    uint32_t blockBytes = kDefaultBlockBytes;
    uint8_t *bounce = nullptr;
    IOLock *ioLock = nullptr;
    bool online = false;

public:
    bool configure(uint64_t firstLba, uint64_t blocks, uint32_t blkSize);
    bool start(IOService *provider) override;
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("OPD2515"); }
    char *getProductString() override { return const_cast<char *>("OPD2515 unixnu_esp (p17)"); }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("SM8845P lease-gated FAT32 ESP"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = blockBytes; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = totalBlocks ? totalBlocks - 1 : 0; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        if (present) *present = online;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override {
        // Reflect live lease state so IOMedia is strictly Read-Only at boot (blocking
        // macOS fskit RW auto-mount & cached dirty dentries). When root toggles
        // kern.opd2515.esp_rw_lease, opd2515_esp_notify_rw_changed() fires
        // kIOMessageMediaParametersHaveChanged to refresh IOMedia::isWritable().
        *value = (sm8845_ufs_esp_rw_active() == 0);
        return kIOReturnSuccess;
    }
    IOReturn doSynchronizeCache() override {
        if (!online) return kIOReturnNotReady;
        if (!sm8845_ufs_esp_rw_active()) return kIOReturnSuccess;
        return (sm8845_ufs_esp_sync() == 0) ? kIOReturnSuccess : kIOReturnIOError;
    }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(Opd2515EspBlockDevice, IOBlockStorageDevice)

bool Opd2515EspBlockDevice::configure(uint64_t firstLba, uint64_t blocks, uint32_t blkSize)
{
    if (!firstLba || !blocks || blkSize != kDefaultBlockBytes) return false;
    ioLock = IOLockAlloc();
    bounce = static_cast<uint8_t *>(IOMallocZero(static_cast<size_t>(kChunkBlocks) * blkSize));
    if (!ioLock || !bounce) return false;
    espFirstLba = firstLba;
    totalBlocks = blocks;
    blockBytes = blkSize;
    online = true;
    return true;
}

bool Opd2515EspBlockDevice::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) return false;

    setProperty("OPD2515EspDevice", kOSBooleanTrue);
    setProperty("Content Hint", "EFI");
    setProperty("OPD2515EspFirstLba", espFirstLba, 64);
    setProperty("OPD2515EspBlocks", totalBlocks, 64);
    setProperty(kIOMaximumBlockCountReadKey, static_cast<uint64_t>(kChunkBlocks), 64);
    setProperty(kIOMaximumByteCountReadKey, static_cast<uint64_t>(kChunkBlocks) * blockBytes, 64);
    setProperty(kIOMaximumBlockCountWriteKey, static_cast<uint64_t>(kChunkBlocks), 64);
    setProperty(kIOMaximumByteCountWriteKey, static_cast<uint64_t>(kChunkBlocks) * blockBytes, 64);

    if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
        if (OSString *s = OSString::withCString(kIOPropertyInternalKey)) {
            proto->setObject(kIOPropertyPhysicalInterconnectLocationKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString("UFS")) {
            proto->setObject(kIOPropertyPhysicalInterconnectTypeKey, s);
            s->release();
        }
        setProperty(kIOPropertyProtocolCharacteristicsKey, proto);
        proto->release();
    }
    if (OSDictionary *dev = OSDictionary::withCapacity(2)) {
        if (OSString *s = OSString::withCString(kIOPropertyMediumTypeSolidStateKey)) {
            dev->setObject(kIOPropertyMediumTypeKey, s);
            s->release();
        }
        setProperty(kIOPropertyDeviceCharacteristicsKey, dev);
        dev->release();
    }

    gOpd2515EspDev = this;
    registerService();
    return true;
}

void Opd2515EspBlockDevice::free()
{
    if (gOpd2515EspDev == this) gOpd2515EspDev = nullptr;
    online = false;
    if (bounce) {
        IOFree(bounce, static_cast<size_t>(kChunkBlocks) * blockBytes);
        bounce = nullptr;
    }
    if (ioLock) {
        IOLockFree(ioLock);
        ioLock = nullptr;
    }
    IOBlockStorageDevice::free();
}

IOReturn Opd2515EspBlockDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                                 IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action || !count || block >= totalBlocks ||
        count > totalBlocks - block || buffer->getLength() < count * blockBytes) {
        return kIOReturnBadArgument;
    }
    const IODirection dir = buffer->getDirection();
    if (dir != kIODirectionIn && dir != kIODirectionOut) {
        return kIOReturnBadArgument;
    }
    const bool isWrite = (dir == kIODirectionOut);
    if (isWrite && !sm8845_ufs_esp_rw_active()) {
        __atomic_fetch_add(&opd2515_ufs_esp_write_refusals, 1, __ATOMIC_RELAXED);
        completion->action(completion->target, completion->parameter, kIOReturnNotWritable, 0);
        return kIOReturnSuccess;
    }
    if (!online || !ioLock || !bounce) {
        completion->action(completion->target, completion->parameter, kIOReturnNotReady, 0);
        return kIOReturnSuccess;
    }

    uint64_t doneBlocks = 0;
    IOReturn result = kIOReturnSuccess;

    IOLockLock(ioLock);
    while (doneBlocks < count) {
        const uint32_t take = (count - doneBlocks > kChunkBlocks)
            ? kChunkBlocks
            : static_cast<uint32_t>(count - doneBlocks);
        const uint32_t bytes = take * blockBytes;
        if (isWrite) {
            if (!sm8845_ufs_esp_rw_active()) {
                __atomic_fetch_add(&opd2515_ufs_esp_write_refusals, 1, __ATOMIC_RELAXED);
                result = kIOReturnNotWritable;
                break;
            }
            if (buffer->readBytes(doneBlocks * blockBytes, bounce, bytes) != bytes) {
                __atomic_fetch_add(&opd2515_ufs_esp_errors, 1, __ATOMIC_RELAXED);
                result = kIOReturnIOError;
                break;
            }
            if (sm8845_ufs_esp_write_blocks(block + doneBlocks, take, bounce, 0) != 0) {
                __atomic_fetch_add(&opd2515_ufs_esp_errors, 1, __ATOMIC_RELAXED);
                result = sm8845_ufs_esp_rw_active() ? kIOReturnIOError : kIOReturnNotWritable;
                break;
            }
        } else {
            if (sm8845_ufs_read_blocks(espFirstLba + block + doneBlocks, take, bounce) != 0) {
                __atomic_fetch_add(&opd2515_ufs_esp_errors, 1, __ATOMIC_RELAXED);
                result = kIOReturnIOError;
                break;
            }
            if (buffer->writeBytes(doneBlocks * blockBytes, bounce, bytes) != bytes) {
                __atomic_fetch_add(&opd2515_ufs_esp_errors, 1, __ATOMIC_RELAXED);
                result = kIOReturnIOError;
                break;
            }
        }
        doneBlocks += take;
    }
    IOLockUnlock(ioLock);

    if (isWrite) {
        __atomic_fetch_add(&opd2515_ufs_esp_writes, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&opd2515_ufs_esp_reads, 1, __ATOMIC_RELAXED);
    }
    completion->action(completion->target, completion->parameter, result, doneBlocks * blockBytes);
    return kIOReturnSuccess;
}

namespace {

void logMediaTree(IORegistryEntry *entry, unsigned depth)
{
    if (!entry || depth > 5) return;
    if (OSIterator *it = entry->getChildIterator(gIOServicePlane)) {
        while (OSObject *obj = it->getNextObject()) {
            IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj);
            if (!child) continue;
            const char *cls = child->getMetaClass()->getClassName();
            const char *name = child->getName();
            OSNumber *sz = OSDynamicCast(OSNumber, child->getProperty("Size"));
            OSString *bsd = OSDynamicCast(OSString, child->getProperty("BSD Name"));
            OSString *content = OSDynamicCast(OSString, child->getProperty("Content"));
            OSBoolean *wr = OSDynamicCast(OSBoolean, child->getProperty("Writable"));
            if (sz || bsd || content) {
                IOLog("OPD2515-Storage: %*s%s (%s) bsd=%s size=%llu MiB wr=%u content=%s\n",
                      depth * 2, "", name ? name : "?", cls ? cls : "?",
                      bsd ? bsd->getCStringNoCopy() : "-",
                      sz ? (unsigned long long)(sz->unsigned64BitValue() >> 20) : 0ULL,
                      wr ? (wr->isTrue() ? 1u : 0u) : 0u,
                      content ? content->getCStringNoCopy() : "-");
            } else {
                IOLog("OPD2515-Storage: %*s%s (%s)\n",
                      depth * 2, "", name ? name : "?", cls ? cls : "?");
            }
            logMediaTree(child, depth + 1);
        }
        it->release();
    }
}

void startDataRamDisk(IOService *provider)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool hasSeed = map && (map->getProperty("PackedRAMDisk") || map->getProperty("RAMDisk"));
    OSSafeReleaseNULL(map);
    if (!hasSeed) {
        IOLog("OPD2515-Storage: no PackedRAMDisk/RAMDisk in /chosen/memory-map\n");
        return;
    }
    IOService *disk = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!disk) {
        IOLog("OPD2515-Storage: cannot allocate NativeRamBlock\n");
        return;
    }
    const char *step = !disk->init() ? "init" : !disk->attach(provider) ? "attach" : !disk->start(provider) ? "start" : nullptr;
    if (step) {
        IOLog("OPD2515-Storage: NativeRamBlock %s failed\n", step);
        disk->detach(provider);
        disk->release();
        return;
    }
    IOLog("OPD2515-Storage: NativeRamBlock Data seed disk started\n");
}

void storageBringupWorker(void *, wait_result_t)
{
    unsigned ufsMedia = 0, sourceStorage = 0;
    PE_parse_boot_argn("ufsmedia", &ufsMedia, sizeof(ufsMedia));
    PE_parse_boot_argn("native-source-storage", &sourceStorage, sizeof(sourceStorage));

    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    if (status != kOSReturnSuccess && status != kOSKextReturnStartStopError) {
        IOLog("OPD2515-Storage: IOStorageFamily load failed (0x%x)\n", status);
        thread_terminate(current_thread());
    }
    const OSSymbol *baseSym = OSSymbol::withCString("IOBlockStorageDevice");
    gOpd2515StorageParent = baseSym ? OSMetaClass::getMetaClassWithName(baseSym) : nullptr;
    OSSafeReleaseNULL(baseSym);
    if (!gOpd2515StorageParent || gOpd2515StorageParent->getClassSize() != sizeof(IOBlockStorageDevice)) {
        IOLog("OPD2515-Storage: IOBlockStorageDevice layout mismatch (%u vs %lu)\n",
              gOpd2515StorageParent ? gOpd2515StorageParent->getClassSize() : 0,
              (unsigned long)sizeof(IOBlockStorageDevice));
        thread_terminate(current_thread());
    }

    // Load APFS before publishing verified windows or the Data RAM disk.
    status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    if (status != kOSReturnSuccess && status != kOSKextReturnStartStopError) {
        IOLog("OPD2515-Storage: APFS kext load failed (0x%x)\n", status);
    }

    const bool policiesReady = opd2515_root_policies_load();

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("OPD2515-Storage: preModLoad failed\n");
        thread_terminate(current_thread());
    }
    opd2515_storage_base_init();
    opd2515_ufs_device_init();
    opd2515_root_windows_init();
    opd2515_ram_block_init();
    status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        IOLog("OPD2515-Storage: postModLoad failed (0x%x)\n", status);
        thread_terminate(current_thread());
    }

    IOService *provider = IOService::getResourceService();
    if (!provider) {
        IOLog("OPD2515-Storage: resource provider missing\n");
        thread_terminate(current_thread());
    }

    // Start the Data RAM disk BEFORE publishing the verified OS root window so Data IOMedia is ready
    // before vfs_mountroot() finishes and load_init_program() mounts /System/Volumes/Data.
    startDataRamDisk(provider);

    uint64_t blocks = 0;
    uint32_t blkSize = 0;
    if (sm8845_ufs_wait_ready(15000, &blocks, &blkSize) != 0) {
        IOLog("OPD2515-Storage: sm8845_ufs not ready within 15s\n");
        thread_terminate(current_thread());
    }
    IOLog("OPD2515-Storage: UFS ready (%llu blocks x %u B, RO)\n",
          (unsigned long long)blocks, blkSize);

    // Attach UFSHC GIC SPI 265 (INTID 297, level-triggered) for async multi-slot completions.
    // Toggleable via boot-arg `ufs-irq=0|1` (default 1); polls safely if ArmCpu is not ready.
    unsigned ufsIrq = 1u;
    (void)PE_parse_boot_argn("ufs-irq", &ufsIrq, sizeof(ufsIrq));
    if (ufsIrq != 0u) {
        uint32_t rb = 0u;
        uint64_t rt = 0u;
        IOReturn ikr = kIOReturnNotReady;
        for (unsigned tries = 0u; tries < 25u; ++tries) {
            ikr = armcpu_spi_attach(32u + 265u, false, sm8845_ufs_irq_handler, nullptr, &rb, &rt);
            if (ikr != kIOReturnNotReady) break;
            IOSleep(20);
        }
        if (ikr == kIOReturnSuccess) {
            sm8845_ufs_enable_irq(1);
            IOLog("OPD2515-Storage: UFS GIC SPI 265 (INTID 297) IRQ enabled (rb=0x%x rt=0x%llx)\n",
                  rb, (unsigned long long)rt);
            sm8845_usbcon_printf("[ufs] GIC SPI 265 (INTID 297) IRQ enabled (rb=0x%x rt=0x%llx)\r\n",
                                 rb, (unsigned long long)rt);
        } else {
            IOLog("OPD2515-Storage: UFS GIC SPI 265 attach skipped (kr=0x%x), staying in poll mode\n", ikr);
        }
    }

    unsigned publishedWindows = 0;
    if (sourceStorage == 1 && policiesReady) {
        publishedWindows = opd2515_root_windows_start(provider, blocks, blkSize);
    }

    // Always publish lease-gated Opd2515EspBlockDevice when LUN0 p17 `unixnu_esp`
    // passed GPT GUID 0700 + size + FAT32 BPB verification (default RO, hidden from Finder).
    uint64_t espFirst = 0, espBlocks = 0;
    if (sm8845_ufs_esp_get_info(&espFirst, &espBlocks, nullptr, nullptr) != 0) {
        OSObject *espObj = OSMetaClass::allocClassWithName("Opd2515EspBlockDevice");
        Opd2515EspBlockDevice *espDev = OSDynamicCast(Opd2515EspBlockDevice, espObj);
        if (espDev && espDev->init(nullptr) && espDev->configure(espFirst, espBlocks, blkSize) &&
            espDev->attach(provider) && espDev->start(provider)) {
            IOLog("OPD2515-Storage: Opd2515EspBlockDevice published (p17 unixnu_esp, LBA %llu..%llu, %llu MiB, default RO)\n",
                  (unsigned long long)espFirst, (unsigned long long)(espFirst + espBlocks - 1ULL),
                  (unsigned long long)((espBlocks * blkSize) >> 20));
            sm8845_usbcon_printf("[ufs-esp] Opd2515EspBlockDevice published (LBA %llu..%llu, %llu MiB, default RO)\r\n",
                                 (unsigned long long)espFirst, (unsigned long long)(espFirst + espBlocks - 1ULL),
                                 (unsigned long long)((espBlocks * blkSize) >> 20));
            espDev->release();
        } else {
            IOLog("OPD2515-Storage: Opd2515EspBlockDevice start failed\n");
            if (espDev) { espDev->detach(provider); espDev->release(); }
            else { OSSafeReleaseNULL(espObj); }
        }
    }

    if (ufsMedia == 1) {
        OSObject *obj = OSMetaClass::allocClassWithName("Opd2515UfsBlockDevice");
        Opd2515UfsBlockDevice *dev = OSDynamicCast(Opd2515UfsBlockDevice, obj);
        if (dev && dev->init(nullptr) && dev->configure(blocks, blkSize) &&
            dev->attach(provider) && dev->start(provider)) {
            IOLog("OPD2515-Storage: Opd2515UfsBlockDevice published (RO, %llu MiB)\n",
                  (unsigned long long)((blocks * blkSize) >> 20));
            if (publishedWindows == 0) {
                IOSleep(3000);
                logMediaTree(dev, 1);
            }
            dev->release();
        } else {
            IOLog("OPD2515-Storage: Opd2515UfsBlockDevice start failed\n");
            if (dev) { dev->detach(provider); dev->release(); }
            else { OSSafeReleaseNULL(obj); }
        }
    }

    thread_terminate(current_thread());
}

}  // namespace

extern "C" void opd2515_esp_notify_rw_changed(void)
{
    Opd2515EspBlockDevice *dev = gOpd2515EspDev;
    if (dev) {
        dev->messageClients(kIOMessageMediaParametersHaveChanged);
    }
}

extern "C" void opd2515_ufs_storage_probe(void)
{
    unsigned ufsMedia = 0, sourceStorage = 0;
    PE_parse_boot_argn("ufsmedia", &ufsMedia, sizeof(ufsMedia));
    PE_parse_boot_argn("native-source-storage", &sourceStorage, sizeof(sourceStorage));
    if (ufsMedia != 1 && sourceStorage != 1) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(storageBringupWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}
