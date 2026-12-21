// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU-iceland contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
/*
 * AGXAccelerator: macOS 27's Metal accelerator for the Pad's Adreno 840 (S11 g6a; plan D21: our A840 hardware half under
 * UniXNU's OS contract). macOS only (XNU_TARGET_OS_OSX); the iPadOS path keeps RedwoodGPU's IOAcceleratorES naming.
 *
 * What macOS asks for (read in UniXNU and in lenzhang's piano, read only; no code of theirs is copied):
 *   - Metal makes a device only for a registry IOAccelerator: IOGPU's +[IOGPUMetalDevice registerAcceleratorService:] loads
 *     <MetalPluginName>.bundle from /Library/GPUBundles; with none, WindowServer waits 30 s and aborts (piano 11-10
 *     package/NativeSoftGpu/NativeSoftGpu.cpp:5-10; piano 613a209 docs/drivers/soft-metal.md:19).
 *   - The C++ class is named AGXAccelerator and derives from IOGraphicsFamily's IOAccelerator, a 136-byte class with no
 *     operational overrides (UniXNU 9248bdac scripts/data/ioaccelerator-base-abi-26C5035r.json:2-21, read from this
 *     kernelcache, d1003b51...; AdrenoMetal c1351337 OriginalAcceleratorABI.h:8-14). Turnip matches that name
 *     (TU_DARWIN_SERVICE=AGXAccelerator) and macOS's sandbox profiles admit it (Adreno740 a8fa18f
 *     NativeAdrenoAccelerator.cpp:7-8; piano 613a209 docs/drivers/gpu-userspace.md:158-159).
 *   - Its personality carries MetalPluginName NativeAdrenoMetal and MetalPluginClassName NativeAdrenoMetalDevice in match
 *     category IOAccelerator, and matches the nub the GPU stack publishes once the GPU is up, NativeAdrenoGpuPublished:
 *     before that WindowServer must find no accelerator (piano 613a209 docs/drivers/gpu.md:43-45, gpu-userspace.md:160-163).
 *   - The render server is WindowServer, where iPadOS has backboardd (Adreno740 7487f72 NativeAdrenoPublish.cpp:28-35).
 *
 * How the class gets IOAccelerator as its superclass without a link to IOGraphicsFamily: it is C++-derived from IOService
 * (the same 136 bytes; every virtual is IOService's, as IOAccelerator overrides none: the JSON above,
 * "operational_overrides": []), and its OSMetaClass is made at run time, once IOGraphicsFamily is loaded, with
 * IOAccelerator's metaclass (found by name) as its superclass, between OSMetaClass::preModLoad and postModLoad for the
 * kernel. UniXNU registers its late classes the same way (Adreno740 a8fa18f NativeAdrenoAccelerator.cpp:5-8, UniXNU
 * 9248bdac scripts/build-adreno740-accelerator.py:2-5), and binds the base's constructor, destructor and metaclass by
 * address (ibid. :92-94); this one finds the metaclass by name and needs neither of the others: they are IOService's.
 * IOKit's class matching, OSDynamicCast and IOObjectConformsTo all walk the metaclass chain, so to every one of them the
 * object is an IOAccelerator. The base is checked first (IOService's direct subclass, IOService's size), or nothing is
 * registered. The late registration needs libkern's lock order (OSKext.cpp, OSKextLockForModLoad).
 *
 * Boot-arg iceagx=1: publish the accelerator at boot without a GPU behind it (the QEMU / desk proof of the IOKit side): the
 * class, the nub, the matched personality, the registry entry that IOServiceMatching("IOAccelerator") finds. Every open is
 * named in the log, and refused unless iceagx_client=1 (below). Without it nothing here runs, unless the GPU's
 * persistent service names the plug-in (icegpu=6 icegpu_persist=1 icegpu_metal=1: RedwoodGPUNameMetalPlugin publishes, and
 * withdraws on the way down). Lines start with "agx: ".
 * Boot-arg iceagx_client=1: open type 0x4147 gets AGXDeviceUserClient, the NativeAdreno ABI v2 user client (g6b-1). While the
 * GPU serves (icegpu=6: the stage-6 API of hakios_iceland_gpu.c is up) a connection gets its own GPU space and every method:
 * buffers (BoAlloc, BoImport, BoMap, BoFree, CPU views), submissions and fences, queues, the device facts, metadata. With no
 * GPU it stays g6b-0's skeleton: the selector probe and Query answered, every other method refused (below).
 * Boot-arg iceagx_selftest=1 (with iceagx_client=1): a kernel client drives the skeleton's wire once after the publish.
 * iceagx_selftest=2: a kernel client drives every method (on the A840 when the GPU is up: the tablet probe's window,
 * agx_probe_window; else the skeleton's refusals); =3 the same on a software stand-in of the GPU (QEMU). One PASS/FAIL line.
 * Diagnostic boot-args (g6b-2; the defaults are the client's own way, the other values only to tell a part in a run):
 * iceagx_wc=0 gives owned buffers g6b-1's kind (agx_wc_explicit); iceagx_full=0 gives the client's submissions the kit's
 * plain form instead of Turnip's (hakios_iceland_gpu.c agx_full_form). iceagx_cc=0 keeps Query's flag 2 (owned-coherent)
 * off (agx_owned_coherent). iceagx_impclean=0 (KFIX; default 1) cleans no import's CPU lines (agx_import_clean).
 * iceagx_impinval=0 (KINV; default 1) leaves writable imports' CPU lines alone after the GPU's completion (agx_impinval).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSKextLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <os/cpp_util.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include "Opd2515AgxBoHold.h"

#if defined(XNU_TARGET_OS_OSX)

extern "C" void proc_selfname(char * buf, int size);
extern "C" int proc_selfpid(void);
static uint32_t native_gop_swaps_accepted(void) { return 0; }
extern "C" void agx_nm_left(int pid);
static volatile int native_gpu_nm_kind = 0;
static uint32_t hakios_icequiet(uint32_t family) { (void)family; return 0; }
extern "C" void opd2515_agx_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515AgxAccelerator.cpp");
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
extern "C" void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
extern "C" kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor * md, void (*handler)(void *), void * context);

/* the contract's names (piano 613a209 docs/drivers/gpu-userspace.md:158-165, gpu.md:43-45) */
static const char kAGXClassName[] = "AGXAccelerator";
static const char kAGXBaseName[] = "IOAccelerator";
static const char kAGXBaseKext[] = "com.apple.iokit.IOGraphicsFamily";
static const char kAGXNubName[] = "NativeAdrenoGpuPublished";
static const char kAGXPluginName[] = "NativeAdrenoMetal";
static const char kAGXPluginClassName[] = "NativeAdrenoMetalDevice";
static const char kAGXMatchCategory[] = "IOAccelerator";
/* Adreno740 7487f72 NativeAdrenoPublish.cpp:28-35: the process that composes the display */
static const char kRenderServer[] = "WindowServer";

extern "C" {
const char * agx_render_server(void);
bool agx_is_render_server(const char * name, size_t size);
bool agx_accelerator_publish(const char * why);
void agx_accelerator_withdraw(const char * why);
bool opd2515_agx_publish(const char * why);
void opd2515_agx_withdraw(const char * why);
void agx_accelerator_boot(void);
void agx_probe_window(void);
}

static bool agx_selftest_done;          /* (the publish ran the self-test the boot-args ask for) */

const char *
agx_render_server(void)
{
	return kRenderServer;
}

/* (the g6b user client gives the render server slot 0 and its window, as Adreno740's AGXDeviceUserClient::mount does) */
bool
agx_is_render_server(const char * name, size_t size)
{
	return name != NULL && strncmp(name, kRenderServer, size) == 0;
}

/* ---- the nub the GPU stack publishes once the GPU is up ------------------------------------------------------------ */

class NativeAdrenoGpuPublished : public IOService
{
	OSDeclareDefaultStructors(NativeAdrenoGpuPublished);
};

OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished, IOService);

/* ---- the accelerator: an IOService in C++, an IOAccelerator to IOKit (its metaclass is made late) ------------------ */

class AGXAccelerator : public IOService
{
public:
	class MetaClass : public OSMetaClass
	{
public:
		MetaClass(const OSMetaClass * base);
		virtual OSObject * alloc() const APPLE_KEXT_OVERRIDE;
	};
	static MetaClass * gMeta;

	AGXAccelerator(void);
	virtual const OSMetaClass * getMetaClass() const APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	using IOService::newUserClient;
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
	using IOService::copyProperty;
	virtual OSObject * copyProperty(const OSSymbol * key) const APPLE_KEXT_OVERRIDE;
	virtual OSObject * copyProperty(const OSString * key) const APPLE_KEXT_OVERRIDE;
	virtual OSObject * copyProperty(const char * key) const APPLE_KEXT_OVERRIDE;
	virtual bool serializeProperties(OSSerialize * s) const APPLE_KEXT_OVERRIDE;
protected:
	virtual ~AGXAccelerator() APPLE_KEXT_OVERRIDE;
	_OS_ADD_OPERATOR_PROTO
};

AGXAccelerator::MetaClass * AGXAccelerator::gMeta;
/* the metaclass's own storage: made once, by agx_class_register(), and never freed (a registered class stays) */
static uint8_t agx_meta_storage[sizeof(AGXAccelerator::MetaClass)]
__attribute__((aligned(alignof(AGXAccelerator::MetaClass))));

AGXAccelerator::MetaClass::MetaClass(const OSMetaClass * base) : OSMetaClass(kAGXClassName, base, sizeof(AGXAccelerator))
{
}

OSObject *
AGXAccelerator::MetaClass::alloc() const
{
	return new AGXAccelerator;
}

AGXAccelerator::AGXAccelerator(void) : IOService(gMeta)
{
	gMeta->instanceConstructed();   /* (OSObject::free calls instanceDestructed) */
}

AGXAccelerator::~AGXAccelerator()
{
}

const OSMetaClass *
AGXAccelerator::getMetaClass() const
{
	return gMeta;
}

OSDefineOperatorMethods(AGXAccelerator)

static volatile SInt32 agx_opens, agx_reads;
static bool agx_set(OSDictionary * dictionary, const char * key, const char * value);

bool
AGXAccelerator::start(IOService * provider)
{
	OSString * plugin, * pluginClass;
	const OSMetaClass * base = gMeta->getSuperClass();
	const OSSymbol * kext = base != NULL ? base->getKmodName() : NULL;

	/* (the kernel's __TEXT has ~4 KB to spare in the collection's hole: these lines are kept short) */
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("NativeAdrenoRenderServer", kRenderServer);
	setProperty("model", "Qualcomm Adreno 829");
	plugin = OSDynamicCast(OSString, getProperty("MetalPluginName"));
	pluginClass = OSDynamicCast(OSString, getProperty("MetalPluginClassName"));
	registerService();
	IOLog("agx: started on %s: plugin %s / %s, render server %s, super %s (%s, %u B)\n", provider->getName(),
	    plugin != NULL ? plugin->getCStringNoCopy() : "?", pluginClass != NULL ? pluginClass->getCStringNoCopy() : "?",
	    kRenderServer, base != NULL ? base->getClassName() : "?", kext != NULL ? kext->getCStringNoCopy() : "?",
	    base != NULL ? base->getClassSize() : 0);
	return true;
}

/* ---- g6b: the NativeAdreno ABI v2 user client ------------------------------------------------------------------------ */

/*
 * The wire of NativeAdreno ABI v2 as Turnip's darwin backend and the NativeAdrenoMetal plugin speak it (the CI-built ones:
 * UniXNU 9248bdac, Adreno740 a8fa18f NativeAdrenoABI.h:13-35 methods, :36-164 the records, :165-181 the sizes; open type
 * 0x4147 and the 'NTNL' tunnel: NativeAdrenoPublish.cpp:68, 1039-1095; piano 613a209 docs/drivers/gpu-userspace.md:164-192).
 * Facts of the wire, re-typed: the records and their sizes, exact both ways (NativeAdrenoUserClient.cpp:541-565).
 */
enum : uint32_t {
	kAGXOpenType = 0x4147,          /* NativeAdrenoPluginOpenType */
	kAGXTunnelMagic = 0x4e544e4c,   /* 'NTNL': {magic, method, payload} on any admitted selector */
	kAGXTunnelProbe = 0xffffffff,   /* the selector probe: answers success, nothing else */
	kAGXAbiVersion = 2,
	kAGXMethods = 18,               /* Query 1 .. Note 18 */
	kAGXMaxBuffers = 128,           /* NativeAdrenoAbiMaxBuffers */
	kAGXParamsHostImport = 1,       /* Query flag: BoImport pins the caller's pages */
	kAGXParamsOwnedCoherent = 2,    /* Query flag: owned BOs may be mapped "cached" by the CPU (agx_owned_coherent) */
	kAGXDeviceClientIova = 1,       /* GetDeviceInfo flag: the client chooses BO addresses */
	kAGXQueues = 32,                /* queue ids 0..31 (0 open from the start); all ride the one ring */
	/* KFP (6 Dec): the fast paths' wire (NativeMetal b17c4b7 abi.rs:36-48, 225-300; Adreno740 a8a41de NativeAdrenoABI.h) */
	kAGXParamsSubmitManifest = 8,   /* Query flag: method 19 */
	kAGXParamsManifestSeed = 16,    /* Query flag: a manifest's cpu_tag skips a range already cleaned at that tag */
	kAGXParamsStatusPage = 32,      /* Query flag: the 'STAT' page (IOConnectMapMemory64, read-only) */
	kAGXParamsManifestFlex = 64,    /* Query flag: method 21 */
	kAGXStatType = 0x53544154,      /* 'STAT' */
	kAGXManifestHas = 1, kAGXManifestComplete = 2, kAGXManifestCpuTags = 4, kAGXManifestKnown = 0xff07,
	kAGXManifestBytes = 4080,       /* method 19's record, and method 21's largest */
	kAGXFlexBuffers = 32, kAGXFlexAccesses = 160, kAGXFlexEntries = 168,
};
enum : uint32_t {
	mQuery = 1, mBoAlloc, mBoMap, mBoFree, mSubmit, mWaitFence, mGetTimestamp, mGetStatus, mSetMetadata, mGetMetadata,
	mCreateQueue, mCloseQueue, mBoCpuMap, mBoCpuUnmap, mGetDeviceInfo, mBoImport, mSetPriority, mNote,
	/* NMPREP (owner D4, 4 Dec): NativeMetal's numbers (b17c4b7 abi.rs:46-48; Adreno740 a8a41de NativeAdrenoABI.h:34-35).
	 * KFP (6 Dec): served by AGXDeviceUserClient::manifest with agx-kfp (built in =1), outside the tables of 1..18;
	 * with agx-kfp=0 as before: above kAGXMethods, Unsupported */
	mSubmitManifest, mGetSurfaceGen, mSubmitManifestFlex
};
static_assert(mNote == 18 && mSubmitManifest == 19 && mSubmitManifestFlex == 21, "ABI v2 methods");
struct AGXAbiParams {           /* NativeAdrenoAbiParams */
	uint32_t abi_version, input_bits, output_bits, flags;
	uint64_t max_bo_bytes;
};
struct AGXAbiBoAlloc {
	uint64_t bytes;
	uint32_t align_log2, contiguous;
};
struct AGXAbiHandle {           /* BoAllocReply (also BoImport's), BoFree, BoCpuMap */
	uint64_t handle;
};
struct AGXAbiBoImport {
	uint64_t address, bytes;
};
struct AGXAbiBoMap {
	uint64_t handle, iova;
	uint32_t permissions, writeback, shareability, reserved;
};
struct AGXAbiU64 {              /* BoMapReply, SubmitReply, Timestamp, Queue / QueueReply */
	uint64_t value;
};
struct AGXAbiSubmitBuffer {
	uint64_t handle, iova, bytes;
};
struct AGXAbiSubmit {
	uint32_t buffer_count, reserved;
	uint64_t queue, wait_fence, wait_timeout_ns;
	AGXAbiSubmitBuffer buffers[kAGXMaxBuffers];
};
struct AGXAbiWaitFence {
	uint64_t fence, timeout_ns;
};
struct AGXAbiMetadata {
	uint64_t handle;
	uint32_t bytes, reserved;
	char text[64];
};
struct AGXAbiCpuMapReply {
	uint32_t token, reserved;
	uint64_t bytes;
};
struct AGXAbiCpuUnmap {
	uint64_t handle;
	uint32_t token, reserved;
};
struct AGXAbiPriority {
	uint32_t foreground, background;
};
struct AGXAbiNote {
	uint32_t kind, count, words[30];
};
struct AGXAbiDeviceInfo {
	uint32_t chip_id, gmem_bytes;
	uint64_t gmem_base, uche_trap_base, va_start, va_size;
	uint32_t highest_bank_bit, ubwc_swizzle, macrotile_mode, ubwc_version, flags, reserved;
};
struct AGXAbiStatus {           /* NativeAdrenoAbiStatus (NativeMetal b17c4b7 abi.rs:404-409; Adreno740 a8a41de ABI.h:148-151) */
	uint64_t faults, suspends;      /* monotonic: a change of faults means the context is lost; suspends: a restart came back */
};
static_assert(sizeof(AGXAbiParams) == 24 && sizeof(AGXAbiBoAlloc) == 16 && sizeof(AGXAbiBoMap) == 32, "ABI v2 records");
static_assert(sizeof(AGXAbiSubmit) == 32 + 24 * kAGXMaxBuffers && sizeof(AGXAbiMetadata) == 80, "ABI v2 records");
static_assert(sizeof(AGXAbiCpuMapReply) == 16 && sizeof(AGXAbiCpuUnmap) == 16 && sizeof(AGXAbiNote) == 128, "ABI v2 records");
static_assert(sizeof(AGXAbiDeviceInfo) == 64 && sizeof(AGXAbiWaitFence) == 16 && sizeof(AGXAbiBoImport) == 16, "ABI v2 records");
static_assert(sizeof(AGXAbiStatus) == 16 && offsetof(AGXAbiStatus, suspends) == 8, "ABI v2 records");
struct AGXAbiAccess {           /* NativeAdrenoAbiSubmitAccess (the legacy entry is its first 16 bytes) */
	uint64_t handle;
	uint32_t offset_pages, pages_and_flags; /* 4 KiB pages; bits 29:0 the count, bit 30 the GPU reads, bit 31 it writes */
	uint64_t cpu_tag;               /* 0: untracked; else bit 63 | the CPU-write generation << 32 | the IOSurface's seed */
};
struct AGXAbiFlexHdr {          /* NativeAdrenoAbiSubmitManifestFlexHdr: then buffer_count SubmitBuffers, access_count accesses */
	uint32_t buffer_count, access_count, manifest_flags, reserved;
	uint64_t queue, wait_fence, wait_timeout_ns, manifest_seq;
};
static_assert(sizeof(AGXAbiAccess) == 24 && sizeof(AGXAbiFlexHdr) == 48, "ABI v2 records");
static_assert(sizeof(AGXAbiSubmit) + 16 + 40 * 24 == kAGXManifestBytes && 48 + 24 * kAGXFlexEntries == kAGXManifestBytes,
    "ABI v2 records");
/* a submission as mSubmit reads it: method 5's record, or method 19's / 21's with its accesses (AGXDeviceUserClient::manifest) */
struct AGXSubmitView {
	uint32_t buffer_count, reserved;
	uint64_t queue, wait_fence, wait_timeout_ns;
	const AGXAbiSubmitBuffer * buffers;
	const uint8_t * acc;            /* acc_count entries of acc_stride bytes (24, or the legacy 16) */
	uint32_t acc_count, acc_stride;
	bool tags, scoped;              /* the entries carry cpu_tag; the manifest is there, complete, with no reason against */
};
/* in / out bytes of methods 1..18 (Query, BoAlloc, BoMap, BoFree, Submit, WaitFence, GetTimestamp, GetStatus, SetMetadata,
 * GetMetadata, CreateQueue, CloseQueue, BoCpuMap, BoCpuUnmap, GetDeviceInfo, BoImport, SetPriority, Note) */
static const uint16_t agx_in[kAGXMethods + 1] = { 0, 0, 16, 32, 8, 32 + 24 * 128, 16, 0, 0, 80, 80, 8, 8, 8, 16, 0, 16, 8, 128 };
static const uint16_t agx_out[kAGXMethods + 1] = { 0, 24, 8, 8, 0, 8, 0, 8, 16, 0, 80, 8, 0, 16, 0, 64, 8, 0, 0 };

/*
 * The GPU half: the A840's, in hakios_iceland_gpu.c (spaces, maps, the ring, fences: the stage-6 API the tablet probe proved,
 * runs/g6-probe-2/20261114-110401), never duplicated here. A space per connection (its own tables and ASID), the window
 * [4 GB, 8 GB) in each; Turnip's submission form (RedwoodGPU's `full`). iceagx_selftest=3 swaps in a software stand-in for
 * the self-test's own connections (QEMU: no GPU), below.
 */
struct AGXGpu {
	const char * name;
	bool (*up)(void);
	int (*space_create)(uint32_t * space);
	void (*space_destroy)(uint32_t space);
	int (*map)(uint32_t space, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only);
	int (*unmap)(uint32_t space, uint64_t va, uint64_t size);
	int (*submit)(uint32_t space, const uint64_t * ib, const uint32_t * dwords, uint32_t n, uint32_t * fence);
	bool (*done)(uint32_t fence);
	int (*wait)(uint32_t fence, uint32_t ms);
	uint64_t (*ticks)(void);
	void (*facts)(uint32_t * chip, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size);
};

extern "C" {
bool opd2515_gpu_agx_up(void);
int opd2515_gpu_space_create(uint32_t * space);
void opd2515_gpu_space_destroy(uint32_t space);
int opd2515_gpu_agx_map(uint32_t id, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only);
int opd2515_gpu_agx_map_cc(uint32_t id, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only, bool cached);
uint32_t opd2515_gpu_agx_cc(void);
int opd2515_gpu_unmap(uint32_t space, uint64_t gpuva, uint64_t size);
int opd2515_gpu_agx_submit(uint32_t id, const uint64_t * ib, const uint32_t * dwords, uint32_t n, uint32_t * fence);
bool opd2515_gpu_agx_done(uint32_t fence);
int opd2515_gpu_wait(uint32_t fence, uint32_t ms);
uint64_t opd2515_gpu_agx_ticks(void);
void opd2515_gpu_agx_facts(uint32_t * chip, uint32_t * gmem_bytes, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size);
unsigned int ml_phys_read_word(vm_offset_t paddr);
void ml_phys_write_word(vm_offset_t paddr, unsigned int data);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
void opd2515_gpu_agx_status(uint32_t * lost, uint32_t * back, uint32_t * issued, uint32_t * retired);
void opd2515_gpu_agx_stat(void * line);
vm_map_address_t phystokv_range(uint64_t pa, vm_size_t * max_len);     /* KFP, KFIX: the physical aperture (sptm pmap.h) */
boolean_t pmap_valid_address(uint64_t addr);
void _disable_preemption(void);
void _enable_preemption(void);
}

static void opd2515_gpu_agx_facts_compat(uint32_t * chip, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size) {
	uint32_t gmem_unused = 0;
	opd2515_gpu_agx_facts(chip, &gmem_unused, gmem_base, trap, va_start, va_size);
}
static bool opd2515_gpu_tlbkeep(void) { return false; }
static bool opd2515_gpu_say_nth(uint32_t n) { return n <= 8 || (n & (n - 1)) == 0; }
static const AGXGpu agx_a840 = {
	"A829", opd2515_gpu_agx_up, opd2515_gpu_space_create, opd2515_gpu_space_destroy,
	opd2515_gpu_agx_map, opd2515_gpu_unmap, opd2515_gpu_agx_submit, opd2515_gpu_agx_done,
	opd2515_gpu_wait, opd2515_gpu_agx_ticks, opd2515_gpu_agx_facts_compat
};

/*
 * The software stand-in (iceagx_selftest=3 only, the self-test's kernel connections only, one thread): a space is a list of
 * 4 KB pages; a submission runs its IBs' CP_MEM_WRITE packets (PM4 type 7, opcode 0x3d: address, values) on the CPU through
 * the physical pages, each write pushed out of the cache; every fence is done when it is returned. Nothing reaches hardware.
 */
struct AGXSoftPage {
	uint64_t va, pa;
};
static struct {
	bool used;
	AGXSoftPage * pages;
	uint32_t n, cap;
} agx_soft[8];
static bool agx_soft_on;
static uint32_t agx_soft_fence = 16, agx_soft_writes;

static bool
agx_soft_up(void)
{
	return agx_soft_on;
}

static int
agx_soft_create(uint32_t * space)
{
	for (uint32_t i = 0; i < 8; i++) {
		if (!agx_soft[i].used) {
			agx_soft[i].used = true;
			agx_soft[i].n = 0;
			*space = i;
			return 0;
		}
	}
	return -1;
}

static void
agx_soft_destroy(uint32_t space)
{
	if (space < 8 && agx_soft[space].used) {
		if (agx_soft[space].pages != NULL) {
			IODeleteData(agx_soft[space].pages, AGXSoftPage, agx_soft[space].cap);
		}
		bzero(&agx_soft[space], sizeof(agx_soft[space]));
	}
}

static int
agx_soft_map(uint32_t space, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only)
{
	(void)read_only;
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t i = 0; i < pages; i++) {
		if (agx_soft[space].n == agx_soft[space].cap) {
			uint32_t cap = agx_soft[space].cap ? 2 * agx_soft[space].cap : 64;
			AGXSoftPage * made = IONewData(AGXSoftPage, cap);

			if (made == NULL) {
				return -1;
			}
			if (agx_soft[space].pages != NULL) {
				memcpy(made, agx_soft[space].pages, agx_soft[space].n * sizeof(AGXSoftPage));
				IODeleteData(agx_soft[space].pages, AGXSoftPage, agx_soft[space].cap);
			}
			agx_soft[space].pages = made;
			agx_soft[space].cap = cap;
		}
		agx_soft[space].pages[agx_soft[space].n++] = { va + 4096ull * i, pa[i] };
	}
	return 0;
}

static int
agx_soft_unmap(uint32_t space, uint64_t va, uint64_t size)
{
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t i = 0; i < agx_soft[space].n;) {
		if (agx_soft[space].pages[i].va >= va && agx_soft[space].pages[i].va < va + size) {
			agx_soft[space].pages[i] = agx_soft[space].pages[--agx_soft[space].n];
		} else {
			i++;
		}
	}
	return 0;
}

static uint64_t
agx_soft_pa(uint32_t space, uint64_t va)
{
	for (uint32_t i = 0; i < agx_soft[space].n; i++) {
		if (agx_soft[space].pages[i].va == (va & ~0xfffull)) {
			return agx_soft[space].pages[i].pa | (va & 0xffc);
		}
	}
	return 0;
}

static int
agx_soft_submit(uint32_t space, const uint64_t * ib, const uint32_t * dwords, uint32_t n, uint32_t * fence)
{
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t b = 0; b < n; b++) {
		uint32_t w[64];
		uint32_t count = dwords[b] < 64 ? dwords[b] : 64;

		for (uint32_t i = 0; i < count; i++) {
			uint64_t pa = agx_soft_pa(space, ib[b] + 4ull * i);

			if (pa == 0) {
				return -1;              /* (a fault: the IB is not in the space) */
			}
			flush_dcache64(pa, 4, TRUE);    /* (the CPU wrote it through a write-combined view) */
			w[i] = ml_phys_read_word((vm_offset_t)pa);
		}
		for (uint32_t i = 0; i < count;) {
			uint32_t h = w[i], words = (h >> 28) == 7 ? (h & 0x3fff) : (h >> 28) == 4 ? (h & 0x7f) : 0;

			if ((h >> 28) == 7 && ((h >> 16) & 0x7f) == 0x3d && words >= 3 && i + words < count) {
				uint64_t at = w[i + 1] | (uint64_t)w[i + 2] << 32;

				for (uint32_t k = 3; k <= words; k++) {
					uint64_t pa = agx_soft_pa(space, at + 4ull * (k - 3));

					if (pa == 0) {
						return -1;
					}
					ml_phys_write_word((vm_offset_t)pa, w[i + k]);
					flush_dcache64(pa, 4, TRUE);
					agx_soft_writes++;
				}
			}
			i += 1 + words;
		}
	}
	*fence = ++agx_soft_fence;
	return 0;
}

static bool
agx_soft_done(uint32_t fence)
{
	return (int32_t)(agx_soft_fence - fence) >= 0;
}

static int
agx_soft_wait(uint32_t fence, uint32_t ms)
{
	(void)ms;
	return agx_soft_done(fence) ? 0 : -1;
}

static uint64_t
agx_soft_ticks(void)
{
	return mach_absolute_time();
}

static void
agx_soft_facts(uint32_t * chip, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size)
{
	*chip = 0x44050a31;             /* (the A840's, as the stand-in answers; Fedora's msm chip id) */
	*gmem_base = 0x4000000;
	*trap = 0x1fffffffff000ull;
	*va_start = 0x100000000ull;
	*va_size = 0x100000000ull;
}

static const AGXGpu agx_softgpu = {
	"software stand-in", agx_soft_up, agx_soft_create, agx_soft_destroy, agx_soft_map, agx_soft_unmap, agx_soft_submit,
	agx_soft_done, agx_soft_wait, agx_soft_ticks, agx_soft_facts
};

/* the CPU's lines of [start, start + size) cleaned and invalidated (DC CIVAC works on the physical line whatever the view) */
static void
agx_push(const void * start, size_t size)
{
	for (uintptr_t a = (uintptr_t)start & ~(uintptr_t)63; a < (uintptr_t)start + size; a += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * KFP (6 Dec), batched cache maintenance: the CPU's lines of [from, from + len) of a wired descriptor cleaned (the GPU
 * reads: DC CVAC) or cleaned and invalidated (the GPU writes: DC CIVAC), so that the GPU's non-cacheable view and the
 * CPU's cached one agree. The method is caihong's (breezeczz/UniXNU-caihong 53670d2 PadA750CacheRanges.inc, MIT; written
 * here): the physical runs gathered first, at most 16 runs and 256 KiB a batch; each batch with preemption off, one
 * barrier before and one after instead of one a page; the operation chosen once; the lines reached through the
 * kernel's own alias of the pages (phystokv_range; a page outside managed RAM is left alone); the line size read from
 * CTR_EL0. sheng cleans the same ranges through publishForDevice (Adreno740 a8a41de NativeAdrenoVm.cpp:706-790).
 */
static void
agx_clean_range(IOMemoryDescriptor * md, uint64_t from, uint64_t len, bool invalidate)
{
	enum { kRuns = 16, kBatch = 256u << 10 };
	uint64_t ctr = 0, off = from;
	const uint64_t end = from + len;
	uintptr_t line;

	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	line = (uintptr_t)4 << ((ctr >> 16) & 15);
	while (off < end) {
		struct {
			uintptr_t va;
			size_t n;
		} run[kRuns];
		uint32_t runs = 0;
		size_t bytes = 0;

		while (off < end && runs < kRuns && bytes < kBatch) {
			IOByteCount got = 0;
			addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
			vm_size_t n = (vm_size_t)(end - off);

			if (pa == 0 || got == 0 || !pmap_valid_address(pa)) {
				off = (off | 4095) + 1;         /* (not RAM the kernel maps: nothing of the CPU's to clean) */
				continue;
			}
			n = n > got ? got : n;
			n = n > kBatch - bytes ? kBatch - bytes : n;
			run[runs].va = (uintptr_t)phystokv_range(pa, &n);       /* (n: no further than the alias runs) */
			run[runs].n = n;
			runs++;
			bytes += n;
			off += n;
		}
		if (runs == 0) {
			continue;
		}
		_disable_preemption();
		__asm__ volatile ("dsb sy" ::: "memory");
		for (uint32_t i = 0; i < runs; i++) {
			const uintptr_t stop = run[i].va + run[i].n;

			if (invalidate) {
				for (uintptr_t a = run[i].va & ~(line - 1); a < stop; a += line) {
					__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
				}
			} else {
				for (uintptr_t a = run[i].va & ~(line - 1); a < stop; a += line) {
					__asm__ volatile ("dc cvac, %0" : : "r" (a) : "memory");
				}
			}
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		_enable_preemption();
	}
}

static bool
agx_zero_and_push_phys(IOMemoryDescriptor * md, uint64_t len, bool push = true)
{
	enum { kBatch = 256u << 10 };
	uint64_t ctr = 0, off = 0;
	uintptr_t line;

	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	line = (uintptr_t)4 << ((ctr >> 16) & 15);
	while (off < len) {
		IOByteCount got = 0;
		addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
		vm_size_t n = (vm_size_t)(len - off);

		if (pa == 0 || got == 0 || (pa & PAGE_MASK) || (pa >> 36) != 0 || !pmap_valid_address(pa)) {
			return false;
		}
		if (n > got) {
			n = (vm_size_t)got;
		}
		if (n > kBatch) {
			n = kBatch;
		}
		uintptr_t va = (uintptr_t)phystokv_range(pa, &n);
		if (va == 0 || n == 0) {
			return false;
		}
		bzero((void *)va, n);
		__asm__ volatile ("dsb sy" ::: "memory");
		if (push) {
			const uintptr_t stop = va + n;
			for (uintptr_t a = va & ~(line - 1); a < stop; a += line) {
				__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
			}
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		off += n;
	}
	return true;
}

/*
 * KFIX (7 Dec), boot-arg iceagx_impclean=0|1 (default 1; 0: no import is cleaned, the code before KFIX): the CPU's lines of
 * every import the GPU sees through a non-cacheable PTE pushed to memory -- once when it is mapped (BoMap) and again before
 * every submission of its connection (mSubmit) -- so the GPU never reads DRAM older than the CPU's caches. Query flag 2 says
 * owned buffers are coherent (agx_owned_coherent: not true here, only named so), NativeMetal takes it for its imports too and
 * then cleans none of them itself (backend-xnu-adreno lib.rs:2943-2960), and today's import PTEs are non-cacheable with no
 * maintenance anywhere (agx_cc_now's comment): WindowServer composes from stale DRAM (runs/nmup/REPORT.md cause 1).
 * Sheng's way first: UniXNU-sheng 9a69dc2d package/GpuPowerProbe.cpp:1147-1156 (BSD-2-Clause-Patent, the method only): unless
 * its coherence proof passed, every imported IOSurface page is cleaned and invalidated around every submission (its int-143:
 * about 12 ms a submission); only the proof (here: hakios_iceland_gpu.c cc_probe with iceagx_rosnoop / iceagx_rwsnoop) maps
 * imports write-back inner-shareable instead, and such an import is skipped here. The rule per submission is piano's: lenzhang
 * UniXNU-xiaomipad8pro 5ba8df86 package/PianoA830/adreno830 (MIT, Copyright (c) 2026 NativeAdreno contributors; written fresh
 * here): NativeAdrenoVm.cpp:475-482 needsSubmitMaintenance (a GPU-read-only import mapped non-coherent), :510-518 the import
 * cleaned once at its map (and invalidated when the GPU writes it), :782-796 cleanForSubmission over every such mapping of the
 * space, called before the ring from NativeAdrenoSubmit.cpp:225-226. A submission names only its IBs (AGXAbiSubmit), not the
 * buffers they reach, so as piano every live import of the connection is cleaned; NativeMetal's scoped list (reserved bit 31)
 * leaves out exactly these imports (the ones it took as coherent) and is refused here as before.
 * Per import: GPU read-only -> DC CVAC (clean to the point of coherency); GPU-writable -> DC CIVAC (clean and invalidate, so a
 * dirty CPU line can never land on the GPU's writes later and the CPU's next read goes to memory). By physical page through
 * the kernel's physical aperture (the data cache is physically tagged: the alias the client wrote through does not matter;
 * the operation is broadcast to every core of the inner-shareable domain); a page outside managed RAM (pmap_valid_address)
 * has no cacheable alias and is skipped. Barriers: DSB SY before the walk (the caller's stores ordered before it) and DSB SY
 * after (every line at the point of coherency before the ring's write pointer moves), as XNU's CleanPoC_DcacheRegion_internal.
 * The line size from CTR_EL0.DminLine (this CPU's own; 64 bytes on the SM8850's cores). No __DATA: state in the connection.
 * KERN (7 Dec, all-2 + kfix-1): the walk is KFP's agx_clean_range above (the same operations, page skips and line size, in
 * batches of 16 runs / 256 KiB with preemption off and a DSB SY each side), so the kernel keeps one cache walker.
 */
static uint64_t
agx_import_clean(IOMemoryDescriptor * md, uint64_t from, uint64_t bytes, bool invalidate)
{
	agx_clean_range(md, from, bytes, invalidate);
	return (bytes + 4095) / 4096;
}

static bool
agx_impclean(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("iceagx_impclean", &v, sizeof(v));
	return v != 0;
}

/*
 * KINV (7 Dec), boot-arg iceagx_impinval=0|1 (default 1; 0: the code before KINV): after the GPU completes a submission of a
 * connection, the CPU's lines of every import of it the GPU may write through a non-cacheable PTE are cleaned and invalidated
 * (DC CIVAC), so the CPU -- WindowServer's own compositing, any IOSurface reader -- never reads a line older than what the GPU
 * wrote. KFIX's clean before the submission empties those lines, but between the submission and its completion the CPU may
 * bring them back (a speculative fill through the owner's cacheable mapping or the kernel's physical aperture), and then they
 * shadow the GPU's pixels: dark and old-content strips where a window moved.
 * Sheng's way first: UniXNU-sheng 2ba1857 (BSD-2-Clause-Patent) has no such step: package/GpuPowerProbe.cpp:1153-1155 only
 * names the driver's maintenance around a submission, and nothing of sheng's own invalidates an import at completion. The
 * method followed is the A740 reference's: CrossDarwin Adreno740 2962e28 (MIT, Copyright (c) 2026 NativeAdreno contributors;
 * written fresh here): NativeAdrenoVm.cpp:520-537 enlist (a mapping gets WorkComplete when it is an import the GPU may write,
 * not IO-coherent and holding CPU lines, :528; delist :538-550 with the last entry taking its place), :596-619 acquireImported (every
 * WorkComplete mapping's acquireDeviceWrites at NativeAdrenoPhaseComplete), called from NativeAdrenoSubmit.cpp:512-524
 * release(Job) for each completed job (retireCompleted :1059-1075 at every submission and in the completion pass; wait
 * :997-1035 for the job waited for); NativeAdrenoMemory.cpp:547-553: for an import that is a clean AND invalidate (its owner's
 * unrelated dirty lines may sit beside the GPU's writes), never a bare DC IVAC; NativeAdrenoVm.cpp:448-455: a writable
 * mapping's lines also at its unmap.
 * Here: a writable import mapped non-cacheable (not snooped) is listed at BoMap (slot and handle; a freed or unmapped one
 * leaves the list at the next walk). A submission names only its IBs, so every listed import counts as written by every
 * submission of the connection (as KFIX's clean, and A740's walk over all WorkComplete mappings at any job's release). The
 * fences of the submissions made while the list is not empty wait in a small ring; a fence found done there triggers one walk
 * of the list: at WaitFence (the fence waited for, or found done already), at Submit (after its wait_fence; there the walk is
 * left to KFIX's clean that follows at once, which cleans and invalidates the same imports), at BoFree of a listed import (its
 * range, before the GPU unmap) and when the connection gives its space back. The walk is KFP's agx_clean_range (CIVAC, batches,
 * DSB SY each side). Cost: the listed imports' pages, once per walk, never per page per completion.
 * The counter, one line per connection at its first walk and then at most once per 10 s (the statistics family: icequiet=0):
 * walks, pages, time, longest, completions left to the clean. Not seen: a completion a client learns of from the 'STAT' page
 * without a WaitFence gets its walk only at the connection's next WaitFence or Submit.
 */
static bool
agx_impinval(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("iceagx_impinval", &v, sizeof(v));
	return v != 0;
}

/* KINV: one listed import (a slot of the connection's table and the handle it held when listed) */
struct AGXInv {
	uint32_t slot;
	uint64_t handle;
};

/*
 * Every page of a wired buffer given `attr` (VM_WIMG_WCOMB, or VM_WIMG_USE_DEFAULT back), or with `check` only those not
 * at it (the re-assertion); returns how many pages changed, and in *found (if given) the attribute the last of them had.
 * One pmap call a page (NativeAdrenoCpu.cpp:122-124, :137-142).
 */
static uint32_t
agx_bo_attr(IOMemoryDescriptor * md, uint64_t bytes, unsigned int attr, bool check, unsigned int * found = NULL)
{
	uint32_t changed = 0;

	for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
		IOByteCount got = 0;
		addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
		ppnum_t pn;
		unsigned int had;

		if (pa == 0 || got < PAGE_SIZE) {
			continue;
		}
		pn = (ppnum_t)atop_64(pa);
		had = pmap_cache_attributes(pn) & VM_WIMG_MASK;
		if (check && had == (attr & VM_WIMG_MASK)) {
			continue;
		}
		if (found != NULL) {
			*found = had;
		}
		pmap_set_cache_attributes(pn, attr);
		changed++;
	}
	return changed;
}

/*
 * g6b-2 diagnostic switch iceagx_wc=0|1 (default 1). 1: owned buffers as below (AGXBo: wired, write-combined and restored
 * explicitly, a separate CPU view). 0: g6b-1's buffers (c114a2b), for the A3 hand-back's comparison: pageable
 * write-combined memory of no task, the client's view that descriptor itself, no attribute call of ours, the pages' reset
 * left to XNU's reap (vm_object.c:1750-1758).
 */
static bool
agx_wc_explicit(void)
{
	static int wc = -1;

	if (wc < 0) {
		uint32_t v = 1;

		(void)PE_parse_boot_argn("iceagx_wc", &v, sizeof(v));
		wc = v != 0;
		if (!wc) {
			IOLog("agx: iceagx_wc=0: owned buffers are g6b-1's (pageable write-combined, reset by XNU at the reap)\n");
		}
	}
	return wc != 0;
}

static bool
agx_bo_use_kva(void)
{
	static int use_kva = -1;

	if (use_kva < 0) {
		uint32_t v = 0;

		(void)PE_parse_boot_argn("iceagx_kva", &v, sizeof(v));
		use_kva = v != 0;
		IOLog("agx: owned BO backing: %s (iceagx_kva=%u)\n",
		    use_kva ? "kernel_task KVA (legacy)" : "KVA-free pageable (inTask=NULL, explicit pmap WC + Query flag 2)",
		    (unsigned)use_kva);
	}
	return use_kva != 0;
}

/*
 * BUILD-684 switch iceagx_cc=0|1 (default 1): Query's flag 2, NativeAdrenoParamsOwnedCoherent (Adreno740 0e81038
 * NativeAdrenoABI.h:45). GPU runtime v2 (metal2vulkan 87a869f floor.rs SHARED_MEMORY) refuses a Vulkan device without a
 * HOST_VISIBLE|HOST_COHERENT|HOST_CACHED memory type, and Turnip offers that type only when Query reports flag 2 (UniXNU
 * fce0acb turnip-darwin-runtime-capabilities.patch hunk 1; Mesa 85fda3b tu_device.cc:1769-1780); sheng met the same refusal
 * (UniXNU-sheng #149: gpu-owned-coherent=1 gives the desktop). The flag changes two things in Turnip, nothing in the plug-in:
 * the memory type it lists, and the CPU view it asks, kIOMapCopybackCache instead of kIOMapWriteCombineCache
 * (turnip-darwin-kmd.patch :1246-1248). Its BoAlloc carries no cache wish and its BoMap always asks writeback 0 /
 * shareability 2 (:1093, :1110-1116, :1188); host imports stay the plain type (:166).
 * Unlike Adreno740 (NativeAdrenoUserClient.cpp:13, :211, :337-339: owned BOs CPU write-back and GPU write-back
 * inner-shareable once the board proved IO coherence, sheng GpuPowerProbe.cpp:1695 gpu-owned-coherent), nothing here is
 * coherent for real: the cached view asked is made write-combined by AGXBoView::makeMapping, the pages stay write-combined
 * (BoAlloc's agx_bo_attr), the GPU's PTEs stay normal non-cacheable (BoMap; hakios_iceland_gpu.c PTE_CORE, MAIR0 index 0 =
 * 0x44). No cacheable alias, nothing to snoop: v1's memory behaviour under the label "cached" (only CPU reads are slower than
 * a cache would make them). Only with iceagx_wc=1 (agx_wc_explicit): with 0 the view is the buffer's own descriptor, which
 * would honour a cached mapping of memory the GPU does not snoop.
 * CHX (G2): iceagx_cc=2 keeps the flag and, once hakios_iceland_gpu.c's coherence probe passed, makes it true (agx_cc_now below);
 * a failed or skipped probe leaves =2 as =1.
 */
static bool
agx_owned_coherent(void)
{
	static int cc = -1;

	if (cc < 0) {
		uint32_t v = 1;

		(void)PE_parse_boot_argn("iceagx_cc", &v, sizeof(v));
		cc = v != 0 && agx_wc_explicit();
		IOLog("agx: Query flag 2 (owned-coherent) %s\n", cc ? (opd2515_gpu_agx_cc() & 1) ? "on: IO-coherent for real "
		    "(iceagx_cc=2, the coherence probe passed: cached CPU views, write-back pages, GPU PTEs write-back inner-shareable)" :
		    "on: cached CPU views made write-combined, GPU PTEs non-cacheable" : v != 0 ? "off (iceagx_wc=0)" : "off (iceagx_cc=0)");
	}
	return cc != 0;
}

/*
 * NMK (K-NM1, 30 Nov; NMPREP P1 4 Dec on kit2-app1), boot-arg agx-getstatus=1 (default 0: GetStatus answers
 * kIOReturnUnsupported, "no counters", as before): GetStatus answers NativeAdrenoAbiStatus with the GPU half's counts
 * (opd2515_gpu_agx_status: faults = restarts that failed, suspends = restarts done; 0 / 0 on the software stand-in).
 * NativeMetal b17c4b7 needs it: its device open fails on any GetStatus error (rust/backend-xnu-adreno/src/lib.rs:509-517); a
 * faults change is a GpuFault + purge, a suspends change a purge only (:1650-1672). Behind a word because Turnip reads the
 * answer: our pinned Turnip (UniXNU fce0acbe turnip-darwin-kmd.patch :1741-1754 + turnip-darwin-keep-device-after-restart.patch)
 * keeps the device on a faults change and only counts it (tu_darwin_restarts, no reader in AdrenoMetal b25e48e); a Turnip
 * without that patch loses its device at the first change (kmd.patch :1749-1751), and its fault_count starts at 0
 * (darwin_device_init sets none).
 * NMPREP P1: parsed at each call, nothing kept: the kernel's __DATA is at its ceiling (feature matrix, since install-6).
 * KERN (7 Dec): built in =1, agx-getstatus=0 the off switch (GetStatus "no counters" again, said once a connection). Without
 * the word NativeMetal's WindowServer died twice before its first swap and the nm fallback moved every process to AdrenoMetal
 * (TRAIL2 trl0..trle). The method is lenzhang's: UniXNU-xiaomipad8pro f51637c9 package/PianoA830/adreno830 (MIT; written
 * fresh here) always serves GetStatus (NativeAdrenoUserClient.cpp, method 8) and only an absent status object answers
 * Unsupported; its client (NativeAdrenoClient.cpp:121) and the ABI check (abi/abi_handshake.cpp:103-105) take "Unsupported"
 * as "no counters". Our AdrenoMetal path keeps working with it on: the pinned Turnip has the keep-device patch above, and the
 * counts are 0 / 0 until a GPU restart (58 tablet runs with agx-getstatus=1 to 7 Dec, AdrenoMetal-only images among them:
 * fpsrstd, msoa0 / msoa1, wssample60b / 120b; no faults count, no device lost). Unlike piano's per-connection counts ours are the GPU half's, the same numbers the
 * KFP status page shows, so the two never disagree.
 */
static bool
agx_getstatus(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("agx-getstatus", &v, sizeof(v));
	return v != 0;
}

/*
 * CHX (G2, caihong CH-G2): what the GPU half's coherence probe allowed (hakios_iceland_gpu.c cc_probe; 0 without its words or
 * without a pass, and always 0 with iceagx_wc=0). Bit 0 (iceagx_cc=2): an owned buffer made from here on is IO-coherent: its pages
 * stay write-back (no write-combine call, no walk at submissions), its CPU view is a cached one whatever a mapping asks, its GPU
 * PTEs write-back inner-shareable (as Adreno740's owned BOs once the board proved coherence, NativeAdrenoUserClient.cpp:329-338;
 * sheng gpu-owned-coherent=1, BootWatchdogPolicy.c:65-76). Bit 1 (iceagx_rosnoop=1): an import the GPU only reads, every page of it
 * ordinary write-back RAM, gets write-back inner-shareable PTEs, so the GPU's reads find the CPU's dirty lines (caihong
 * PadA750CacheRanges.inc padGpuSnoopsReadImport; without it these PTEs are non-cacheable and KFIX's agx_import_clean pushes the
 * import's lines, iceagx_impclean). Read
 * at each decision; the probe ends before the first client.
 */
static uint32_t
agx_cc_now(void)
{
	return agx_wc_explicit() ? opd2515_gpu_agx_cc() : 0;
}

static volatile UInt32 agx_cc_counts[4];        /* CHX: owned BOs made coherent, read-only imports snooped, their pages, mixed-wimg imports */

/*
 * KIT3 G6, boot-arg iceagx_nolock=1 (default 0: as before): the user client without IOUserClient's default locking (initWithTask)
 * and BoMap's physical walk in one pass (one getPhysicalSegment per contiguous run, not one per page). After Thxsry/unixnu-elden
 * 66da4ff (NativeAdrenoPublish.cpp defaultLocking off; NativeAdrenoMemory.cpp "enumerate physical segments once";
 * BSD-2-Clause-Patent, written here). Its third hunk, the GX keep-alive released before a preemption switch (A830Preempt.cpp), has
 * no counterpart: our GPU half has one ring and no preemption. sheng 9a69dc2d's only default-locking use keeps it ON for its
 * ThermalLevel client (ThermalLevel.cpp:145); its GPU client has nothing to follow.
 */
static bool
agx_nolock(void)
{
	static int on = -1;

	if (on < 0) {
		uint32_t v = 1, k3 = 0;

		if (!PE_parse_boot_argn("iceagx_nolock", &v, sizeof(v)) && PE_parse_boot_argn("icekit3", &k3, sizeof(k3)) && (k3 & 32)) {
			v = 1;          /* KIT3: icekit3 bit 5 */
		}
		on = v != 0;
		if (on) {
			IOLog("agx: iceagx_nolock=1: user clients without default locking (map / unmap never wait behind WaitFence / "
			    "Submit); BoMap walks each physical run once\n");
		}
	}
	return on != 0;
}

/*
 * An import's descriptor (g6b-2 F3, as Adreno740 c0e3199 NativeAdrenoMemory.cpp:162-175): first with a memory entry of its
 * own (kIOMemoryPersistent), which references the VM object, so the owner may unmap or free its range while the GPU still
 * uses it and the object lives on until the import completes, instead of being torn down under a wired UPL (their
 * int-233..235: the owner stuck in vm_deallocate). A range no memory entry can be made of is imported plainly, as before.
 */
static volatile UInt32 agx_imports[2];  /* [0] persistent, [1] plain */

static IOMemoryDescriptor *
agx_import_range(mach_vm_address_t start, mach_vm_size_t bytes, IODirection direction, task_t task)
{
	IOMemoryDescriptor * md = IOMemoryDescriptor::withAddressRange(start, bytes, direction | kIOMemoryPersistent, task);

	if (md != NULL) {
		OSIncrementAtomic((volatile SInt32 *)&agx_imports[0]);
		return md;
	}
	md = IOMemoryDescriptor::withAddressRange(start, bytes, direction, task);
	if (md != NULL && OSIncrementAtomic((volatile SInt32 *)&agx_imports[1]) < 4) {
		IOLog("agx: an import of %llu bytes without a memory entry of its own (kIOMemoryPersistent refused)\n", bytes);
	}
	return md;
}

/*
 * The page attribute of an owned buffer, as Adreno740 c0e3199 keeps it (g6b-2, after the g6b-1 tablet run that did not
 * come back into U-Boot: G6B-1.md sections 8-9).
 *  - Allocation: wired kernel memory, default-cacheable (NativeAdrenoMemory.cpp:127-133), zeroed and its lines cleaned
 *    and invalidated (:151-152, :233), then every page made write-combined by an explicit pmap call
 *    (NativeAdrenoCpu.cpp:112-128, called at :235 from makeWriteCombined, NativeAdrenoUserClient.cpp:197), before the
 *    GPU or a client maps it (NativeAdrenoMemory.h:76-78). The pmap rewrites every mapping it tracks; on this kernel's
 *    SPTM pmap that includes the page's physical-aperture entry (pmap.c:10647-10660, the PAPT header of each page).
 *  - Each submission: a page found back at another attribute is made write-combined again (NativeAdrenoSubmit.cpp:127-131,
 *    NativeAdrenoCpu.cpp:129-146): XNU's view machinery can set a page's attribute when it populates or tears down a
 *    device-pager view (NativeAdrenoMemory.h:22-24, their int-100).
 *  - Free: after the GPU unmap and with no CPU view left (NativeAdrenoUserClient.cpp:293-303), the pages get the default
 *    attribute back by the same explicit call, before they are unwired and released (NativeAdrenoMemory.cpp:244-268).
 *    Here their lines are then cleaned and invalidated once more through the kernel's mapping, now cacheable again, so
 *    nothing a speculative fill brought in survives them (Adreno740 does none: its aperture kept a cacheable block
 *    mapping, NativeAdrenoCpu.cpp:106-111).
 * g6b-1 made them pageable write-combined memory and left the reset to XNU, when the VM object is reaped
 * (vm_object.c:1750-1758): only once its last reference goes, after the unwire, at no point the client knows.
 * The CPU view is a separate descriptor of the same physical pages (NativeAdrenoPublish.cpp:354-392), write-combined: the
 * kit and Turnip map it so (and Adreno740's kIOMapInhibitCache is VM_WIMG_IO, Device nGnRnE, over DRAM:
 * IOMemoryDescriptor.cpp:359, pmap.c:10787-10800), and a mapping asking any other mode is made write-combined
 * (AGXBoView::makeMapping). The view holds no reference on the pages: they are freed only when no mapping of the view
 * is left (BoFree, shut). An import pins the owning task's pages; its attribute is never touched, and it has no CPU view.
 */
struct AGXBo {
	uint64_t handle;                /* 0: a free slot; never reused within a connection (Turnip keys BOs by it) */
	uint64_t bytes;
	uint64_t iova;                  /* 0: not in the GPU's space */
	uint64_t from;                  /* an import's first byte in `memory` */
	IOMemoryDescriptor * memory;    /* prepared (wired) */
	IOMemoryDescriptor * view;      /* the CPU view (made at the first BoCpuMap) */
	AgxBoHoldNode * hold;           /* heap backing-lifetime hold for AGXBoView (never inline; no client back-ptr) */
	uint32_t leases;                /* BoCpuMap's not given back */
	uint32_t fence;                 /* the last submission that named it */
	bool imported, read_only;
	bool cc;                        /* CHX (G2): an owned BO made IO-coherent (agx_cc_now bit 0 at its BoAlloc) */
	bool snooped;                   /* KFP: an import whose GPU PTEs are write-back (BoMap's `cached`): never cleaned */
	bool kinv;                      /* KFP: the range below was invalidated at its tag, not only cleaned */
	uint8_t clean;                  /* KFIX: a mapped import's lines before each submission: 0 none, 1 clean, 2 clean+invalidate */
	bool ilisted;                   /* KINV: in the connection's list of imports invalidated after the GPU's completion */
	/* KFP: the manifest tag its lines were last cleaned at (0: none) and the 4 KiB pages [klo, khi) that covered */
	uint32_t klo, khi;
	uint64_t ktag;
	/* render1, iceagx_wcscan=2: the pages are known write-combined (no view event since a quiet walk); clean walks since */
	bool wc_clean;
	uint8_t wc_quiet;
	uint32_t meta_bytes;
	char meta[64];
	uint64_t wc_event;              /* iceagx_wcscan=2: absolute time of the last view event (map, mapping, last unmap) */
};

/*
 * render1, iceagx_wcscan=2: a view event on a buffer -- its CPU view made or leased (BoCpuMap), a mapping of it handed out
 * (clientMemoryForType), its last lease given back and the view's mappings taken down (BoCpuUnmap) -- may set its
 * pages' attribute: the view's device-pager VM object resets every page to the default (0x2, cacheable) when it is
 * reaped (vm_object.c's reap, the g6b-1 note above), which comes after the unmap, at a time nobody here sees. The
 * buffer is walked at every submission from such an event until two walks found nothing, the later one at least
 * 250 ms after the event.
 */
static inline void
agx_bo_view_event(AGXBo * bo)
{
	bo->wc_clean = false;
	bo->wc_quiet = 0;
	bo->wc_event = mach_absolute_time();
}

/*
 * Deferred backing-page retirement for AGXBoView physical descriptors (iokit_physical_descriptor_close_notify):
 * keeps `bo->memory` wired and alive until BOTH the BO slot has released it AND XNU's device_close has confirmed
 * zero user mappings, mach_vm_remap aliases, mach_memory_entry copies, or corpse vm_map_entries remain.
 */
static IOSimpleLock * agx_retire_lock;
static thread_call_t agx_retire_call;
static uint64_t agx_retire_grace_abs;
static AgxBoRetireQueue agx_retire_q;

static void
agx_bo_hold_free_memory(AgxBoHoldNode * hold)
{
	IOMemoryDescriptor * memory = (IOMemoryDescriptor *)hold->memory;
	const uint64_t bytes = hold->bytes;
	const bool owned = hold->owned;
	const bool cc = hold->cc;

	IODelete(hold, AgxBoHoldNode, 1);
	if (owned && agx_wc_explicit() && !cc) {
		IOBufferMemoryDescriptor * b = OSDynamicCast(IOBufferMemoryDescriptor, memory);

		(void)agx_bo_attr(memory, round_page_64(bytes), VM_WIMG_USE_DEFAULT, false);
		if (b != NULL && b->getBytesNoCopy() != NULL) {
			agx_push(b->getBytesNoCopy(), (size_t)round_page_64(bytes));   /* (no line of it outlives it) */
		} else {
			agx_clean_range(memory, 0, round_page_64(bytes), true);
		}
	}
	memory->complete();
	memory->release();
}

static void
agx_bo_retire_drain(thread_call_param_t p0, thread_call_param_t p1)
{
#pragma unused(p0, p1)
	AgxBoHoldNode * ready = NULL;
	uint64_t rearm_deadline = 0;

	IOSimpleLockLock(agx_retire_lock);
	const bool need_rearm = agx_bo_retire_partition_locked(
	    &agx_retire_q, mach_absolute_time(), &ready, &rearm_deadline);
	IOSimpleLockUnlock(agx_retire_lock);

	if (need_rearm) {
		(void)thread_call_enter_delayed(agx_retire_call, rearm_deadline);
	}
	while (ready != NULL) {
		AgxBoHoldNode * next = ready->next;
		ready->next = NULL;
		agx_bo_hold_free_memory(ready);
		ready = next;
	}
}

static bool
agx_bo_retire_ensure(void)
{
	if (agx_retire_grace_abs == 0) {
		uint64_t g = 0;
		nanoseconds_to_absolutetime(10000000ULL, &g); /* 10 ms grace for !cc device_vm memory_object_destroy */
		__atomic_store_n(&agx_retire_grace_abs, g ? g : 1ULL, __ATOMIC_RELEASE);
	}
	if (__atomic_load_n(&agx_retire_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOSimpleLock * lk = IOSimpleLockAlloc();
		if (lk == NULL) {
			return false;
		}
		if (!OSCompareAndSwapPtr(NULL, lk, (void * volatile *)&agx_retire_lock)) {
			IOSimpleLockFree(lk);
		}
	}
	if (__atomic_load_n(&agx_retire_call, __ATOMIC_ACQUIRE) == NULL) {
		thread_call_t tc = thread_call_allocate(agx_bo_retire_drain, NULL);
		if (tc == NULL) {
			return false;
		}
		if (!OSCompareAndSwapPtr(NULL, tc, (void * volatile *)&agx_retire_call)) {
			(void)thread_call_free(tc);
		}
	}
	return agx_retire_lock != NULL && agx_retire_call != NULL;
}

static void
agx_bo_view_closed(void * ctx)
{
	AgxBoHoldNode * hold = (AgxBoHoldNode *)ctx;
	if (hold == NULL) {
		return;
	}
	if (!agx_bo_hold_drop_view(hold)) {
		return; /* BO still owns it; releaseBo() will free synchronously */
	}
	uint64_t deadline = 0;
	const uint64_t now = mach_absolute_time();
	const uint64_t grace = __atomic_load_n(&agx_retire_grace_abs, __ATOMIC_ACQUIRE);

	IOSimpleLockLock(agx_retire_lock);
	const bool need_arm = agx_bo_retire_enqueue_locked(&agx_retire_q, hold, now, grace, &deadline);
	IOSimpleLockUnlock(agx_retire_lock);

	if (need_arm) {
		(void)thread_call_enter_delayed(agx_retire_call, deadline);
	}
}

/* The CPU view of an owned buffer: its physical pages, write-combined by the view's own pager, whatever a mapping asks. */
class AGXBoView : public IOGeneralMemoryDescriptor
{
	OSDeclareDefaultStructors(AGXBoView);
public:
	static AGXBoView * make(IOMemoryDescriptor * backing, uint64_t bytes, bool cached, bool owned, AgxBoHoldNode ** outHold);
	virtual IOMemoryMap * makeMapping(IOMemoryDescriptor * owner, task_t intoTask, IOVirtualAddress atAddress,
	    IOOptionBits options, IOByteCount offset, IOByteCount length) APPLE_KEXT_OVERRIDE;
	bool cached_;                   /* CHX (G2): the view of an IO-coherent BO: every mapping copyback (AGXBo::cc) */
};

OSDefineMetaClassAndStructors(AGXBoView, IOGeneralMemoryDescriptor);

AGXBoView *
AGXBoView::make(IOMemoryDescriptor * backing, uint64_t bytes, bool cached, bool owned, AgxBoHoldNode ** outHold)
{
	uint32_t count = 0, cap = (uint32_t)(bytes / PAGE_SIZE) + 1;
	IOAddressRange * ranges = IONewData(IOAddressRange, cap);
	AGXBoView * view = NULL;
	AgxBoHoldNode * hold = NULL;

	if (outHold != NULL) {
		*outHold = NULL;
	}
	if (ranges == NULL || outHold == NULL || !agx_bo_retire_ensure()) {
		if (ranges != NULL) {
			IODeleteData(ranges, IOAddressRange, cap);
		}
		return NULL;
	}
	for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
		IOByteCount got = 0;
		addr64_t pa = backing->getPhysicalSegment(off, &got, kIOMemoryMapperNone);

		if (pa == 0 || (pa & PAGE_MASK) || got < PAGE_SIZE) {
			count = 0;
			break;
		}
		if (count != 0 && ranges[count - 1].address + ranges[count - 1].length == pa) {
			ranges[count - 1].length += PAGE_SIZE;
		} else if (count < cap) {
			ranges[count].address = pa;
			ranges[count].length = PAGE_SIZE;
			count++;
		}
	}
	hold = count != 0 ? IONewZero(AgxBoHoldNode, 1) : NULL;
	view = hold != NULL ? new AGXBoView : NULL;
	/* (the cache mode of a physical descriptor is its pager's, kIOMemoryBufferCacheMask: IOMemoryDescriptor.cpp:796-807) */
	if (view != NULL && !view->initWithOptions(ranges, count, 0, NULL, (IOOptionBits)kIODirectionInOut |
	    (IOOptionBits)kIOMemoryTypePhysical64 | ((IOOptionBits)(cached ? kIOCopybackCache : kIOWriteCombineCache) <<
	    kIOMemoryBufferCacheShift), NULL)) {
		view->release();
		view = NULL;
	}
	if (view != NULL) {
		view->cached_ = cached;
		agx_bo_hold_init(hold, backing, bytes, owned, cached);
		if (iokit_physical_descriptor_close_notify(view, agx_bo_view_closed, hold) != KERN_SUCCESS) {
			__atomic_add_fetch(&agx_retire_q.init_fail, 1, __ATOMIC_RELAXED);
			view->release();
			view = NULL;
		}
	}
	if (view == NULL && hold != NULL) {
		IODelete(hold, AgxBoHoldNode, 1);
		hold = NULL;
	}
	IODeleteData(ranges, IOAddressRange, cap);
	if (view != NULL) {
		*outHold = hold;
	}
	return view;
}

IOMemoryMap *
AGXBoView::makeMapping(IOMemoryDescriptor * owner, task_t intoTask, IOVirtualAddress atAddress, IOOptionBits options,
    IOByteCount offset, IOByteCount length)
{
	static volatile UInt32 told;
	IOOptionBits mode = options & kIOMapCacheMask;
	IOMemoryMap * made;

	if (cached_) {
		/* CHX (G2): an IO-coherent BO's pages are write-back: every mapping copyback, so no view aliases them otherwise */
		options = (options & ~kIOMapCacheMask) | kIOMapCopybackCache;
		if ((options & kIOMap64Bit) && atAddress != 0) {
			IOMemoryMap * mapping = (IOMemoryMap *)atAddress;

			mapping->fOptions = (mapping->fOptions & ~kIOMapCacheMask) | kIOMapCopybackCache;
		}
		return IOGeneralMemoryDescriptor::makeMapping(owner, intoTask, atAddress, options, offset, length);
	}
	if (mode != kIOMapDefaultCache && mode != kIOMapWriteCombineCache) {
		/* (createMappingInTask hands the new IOMemoryMap in atAddress, kIOMap64Bit: IOMemoryDescriptor.cpp:6128-6138) */
		options = (options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
		if ((options & kIOMap64Bit) && atAddress != 0) {
			IOMemoryMap * mapping = (IOMemoryMap *)atAddress;

			mapping->fOptions = (mapping->fOptions & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
		}
	}
	made = IOGeneralMemoryDescriptor::makeMapping(owner, intoTask, atAddress, options, offset, length);
	/* BUILD-684: the first view asked another mode (Turnip's cached one with Query flag 2): what the mapping became, once */
	if (mode != kIOMapDefaultCache && mode != kIOMapWriteCombineCache && OSCompareAndSwap(0, 1, &told)) {
		IOLog("agx: a CPU view asked cache mode %#x: mapped %#x (write-combined %#x)\n", (unsigned)mode,
		    made != NULL ? (unsigned)(made->getMapOptions() & kIOMapCacheMask) : ~0u, (unsigned)kIOMapWriteCombineCache);
	}
	return made;
}

/* every live connection, for the GPU's way down (agx_clients_stop); its lock is taken before any connection's own */
static IOLock * agx_clients_lock;
static class AGXDeviceUserClient * agx_clients;
static bool agx_stopping;

static IOLock *
agx_clients_lock_get(void)
{
	if (agx_clients_lock == NULL) {
		IOLock * lock = IOLockAlloc();

		if (!OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&agx_clients_lock)) {
			IOLockFree(lock);
		}
	}
	return agx_clients_lock;
}

/*
 * KFP (6 Dec), the shared status page: one wired kernel page, made at the first Query that offers it and kept for the
 * boot, whose first 64 bytes the GPU half keeps current under a sequence count (hakios_iceland_gpu.c stat_write: fences
 * issued and retired, the restart counts GetStatus answers, "the interrupt retires" / "ask the kernel"). A connection
 * maps it read-only as memory type 'STAT' (clientMemoryForType) and then answers "is this fence done" and "did anything
 * change" without a call. sheng's method: Adreno740 a8a41de NativeAdrenoPublish.cpp:319-343 (publishSharedStatus),
 * :809-815 (the mapping); the reader: NativeMetal b17c4b7 rust/backend-xnu-adreno/src/lib.rs (try_fast_wait_fence,
 * poll_status). Only the A840's connections (the stand-in has no interrupt to keep it current).
 */
static IOBufferMemoryDescriptor * agx_stat_md;

static IOBufferMemoryDescriptor *
agx_stat_page(void)
{
	if (agx_stat_md == NULL && agx_clients_lock_get() != NULL) {
		IOLockLock(agx_clients_lock);
		if (agx_stat_md == NULL) {
			IOBufferMemoryDescriptor * md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut |
			    kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);

			if (md != NULL) {
				bzero(md->getBytesNoCopy(), PAGE_SIZE);
				opd2515_gpu_agx_stat(md->getBytesNoCopy());
				agx_stat_md = md;
			}
		}
		IOLockUnlock(agx_clients_lock);
	}
	return agx_stat_md;
}

/*
 * AGXDeviceUserClient (the class name macOS's sandbox profiles admit: piano gpu-userspace.md:164-165). With the GPU up (the
 * A840's stage-6 API serving) a connection gets its own GPU space and every method of ABI v2. With no GPU it keeps g6b-0's
 * skeleton: the probe and Query answered, every other method refused with kIOReturnUnsupported, named once. Both only with
 * boot-arg iceagx_client=1.
 */
class AGXDeviceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AGXDeviceUserClient);
	char name_[20];
	uint32_t refused_;              /* skeleton: methods refused once already, a bit each */
	task_t task_;
	IOLock * lock_;
	const AGXGpu * gpu_;            /* NULL: no GPU (the skeleton) */
	uint32_t space_;
	bool live_, closed_, stopped_;
	AGXBo * bos_;
	uint32_t cap_, count_;          /* slots, live objects; a CPU-map token is a slot's index + 1 */
	uint64_t next_;                 /* the next handle */
	uint32_t last_;                 /* this connection's last fence */
	uint32_t made_, imports_, submits_;     /* buffers made (of them imported), submissions: the line at its end */
	uint64_t ibs_;
	uint64_t look_;                 /* absolute time its submissions spent looking at its buffers' page attributes */
	/*
	 * render1 (icerender= rows, agx_render_rows; iceagx_wcscan=): the longest look of one submission and the pages looked
	 * at since the last row; the waits for a fence (WaitFence and a submission's wait_fence: count, total and how many
	 * took 9 ms or more, i.e. came by the 10 ms re-check); the values the last row saw; the walk's mode and its audit.
	 * Heap (the object), zero at birth like every other counter here.
	 */
	uint64_t lookMax_, pagesWin_, rLook_, waitAbs_, rWaitAbs_;
	uint32_t rSubs_, rIbs_, waits_, rWaits_, waitsLong_, rWaitsLong_;
	uint32_t wcscan_, audits_, missed_, missedSaid_;
	uint64_t lastAudit_;            /* render1: absolute time of the last full walk (iceagx_wcscan=1|2) */
	uint32_t queues_, qfence_[kAGXQueues];
	uint32_t said_, notes_;
	uint32_t statusSaid_[2];        /* NMK: the faults / suspends GetStatus last logged (heap, not __DATA: NMPREP P1) */
	/*
	 * KFP (6 Dec): what agx-kfp gave this connection at its birth (bit 0 the status page, bit 1 methods 19 / 20 / 21 and
	 * the cleaning of a manifest's tagged ranges, bit 2 its untagged ranges cleaned too); manifest submissions, their
	 * entries, those refused (unknown handle, out of range), ranges skipped at an unchanged tag, untagged ones left to the
	 * client, KiB cleaned; what the last icerender row saw of them. Heap, zero at birth.
	 */
	uint32_t kfp_, mSubs_, mEntries_, mBad_, mSkips_, mUntagged_, rMan_[5];
	uint64_t mCleanKb_, rCleanKb_;
	IOReturn manifest(uint32_t method, const void * in, uint32_t inSize, void * out, uint32_t * outSize);
	void scopedClean(const AGXSubmitView * s);
	/* KFIX (iceagx_impclean): on for this connection; submissions that cleaned imports, their pages, time, longest */
	bool impclean_;
	uint32_t cleanSubs_;
	uint64_t cleanPages_, cleanAbs_, cleanMax_;
	/*
	 * KINV (iceagx_impinval): on for this connection; the writable imports listed (invEnlist); the fences of submissions made
	 * with the list not empty, oldest first; the walks and pages so far, and the 10 s window of the counter line (absolute
	 * time it began, 0: the first walk says its line at once). Heap, zero at birth.
	 */
	enum { kInvPend = 32 };
	bool impinval_;
	AGXInv * inv_;
	uint32_t invN_, invCap_;
	uint32_t ipend_[kInvPend], ipHead_, ipN_;
	uint32_t invWalks_, winWalks_, winFold_;
	uint64_t invPages_, winPages_, winAbs_, winMax_, winStart_;
	void invEnlist(AGXBo * bo);
	void invCompact(void);
	void invRetire(bool fold);
	void invNote(uint64_t pages, uint64_t took, uint32_t folded);
	int32_t fg_, bg_;
	uint64_t ib_[kAGXMaxBuffers];
	uint32_t dw_[kAGXMaxBuffers];
	AGXDeviceUserClient * link_;
	IOReturn run(uint32_t method, const void * in, uint32_t inSize, void * out, uint32_t * outSize);
	IOReturn live(uint32_t method, const void * in, void * out, const AGXSubmitView * view = NULL);
	AGXBo * find(uint64_t handle);
	AGXBo * slot(void);
	void unmapAll(bool wait);
	bool shut(void);
	bool releaseBo(IOMemoryDescriptor * memory, IOMemoryDescriptor * view, AgxBoHoldNode * hold, uint64_t bytes, bool owned, bool cc = false);
	void dropViews(IOMemoryDescriptor * memory);
	uint64_t maxBytes(void);
	int pid_;                       /* gains1 (P6): the opening process, for the memory telemetry's per-client row */
	/* render1: one fence wait of the client's (outside lock_: atomics) */
	void noteWait(uint64_t abs)
	{
		uint64_t ns = 0;

		absolutetime_to_nanoseconds(abs, &ns);
		OSAddAtomic64((SInt64)abs, (volatile SInt64 *)&waitAbs_);
		OSIncrementAtomic((volatile SInt32 *)&waits_);
		if (ns >= 9000000) {
			OSIncrementAtomic((volatile SInt32 *)&waitsLong_);
		}
	}
public:
	static void renderRows(void);
	static void usbconDump(void);
	static AGXDeviceUserClient * make(task_t task, void * securityID, UInt32 type, OSDictionary * properties);
	static void memRow(uint64_t t);
	IOReturn mount(void);
	void stop(void);
	bool isLive(void) const
	{
		return live_;
	}
	AGXDeviceUserClient * next(void) const
	{
		return link_;
	}
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
	APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * arguments, IOExternalMethodDispatch * dispatch,
	    OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient);

bool
AGXDeviceUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	bzero(name_, sizeof(name_));
	proc_selfname(name_, sizeof(name_));
	pid_ = proc_selfpid();
	refused_ = 0;
	task_ = owningTask;
	lock_ = IOLockAlloc();
	space_ = ~0u;
	fg_ = bg_ = -1;
	wcscan_ = 2;
	(void)PE_parse_boot_argn("iceagx_wcscan", &wcscan_, sizeof(wcscan_));   /* render1: see the submission's walk */
	{
		/* KFP: agx-kfp, built in =1 (pe_builtin_args.c): 1 both paths, 0 neither (as before), 2 / 3 / 5 for an A/B */
		static const uint8_t bits[6] = { 0, 3, 1, 2, 0, 7 };
		uint32_t v = 1;

		(void)PE_parse_boot_argn("agx-kfp", &v, sizeof(v));
		kfp_ = v < 6 ? bits[v] : 0;
	}
	impclean_ = agx_impclean();
	if (!impclean_) {
		IOLog("agx: %s: iceagx_impclean=0: imports are not cleaned (at map, before submissions)\n", name_);
	}
	impinval_ = agx_impinval();
	if (!impinval_) {
		IOLog("agx: %s: iceagx_impinval=0: writable imports are not invalidated after the GPU's completion\n", name_);
	}
	if (agx_nolock()) {
		/*
		 * KIT3 G6, iceagx_nolock=1: no IOUserClient default locking, so IOConnectMapMemory64 / UnmapMemory64 (the family's
		 * write lock) never wait behind a WaitFence / Submit asleep in externalMethod (its read lock). This connection's state
		 * is lock_'s already: every live() case, clientMemoryForType, shut() / clientClose and stop() take it, and a wait
		 * drops it (WaitFence, Submit's wait_fence). After Thxsry/unixnu-elden 66da4ff drivers/adreno830/NativeAdrenoPublish.cpp
		 * native_adreno_new_user_client (BSD-2-Clause-Patent; one property). The family reads it when the connection opens
		 * (IOUserClient.cpp is_io_service_open_extended: kIOUserClientDefaultLockingKey present -> defaultLocking false).
		 */
		setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
	}
	return lock_ != NULL;
}

/*
 * gains1 (P6, 21 Nov): the memory telemetry's GPU-client row (osfmk/arm64/hakios_memtel.c, icemem=): every live
 * connection's buffers -- owned (kernel-allocated, wired) and imported (the client's pages, wired by prepare()) --
 * summed per process, the six largest said, with the totals. Every AGX byte is wired (piano gpu-userspace.md:956:
 * ~2.3 of 5.8 GiB wired at its first desktop was GPU), so this is the prime suspect row for the login burst's spike.
 * agx_clients_lock, then each connection's lock_ TRIED (the order stop() uses); a connection busy in its own lock is
 * counted as busy, not waited for. No state of its own.
 */
void
AGXDeviceUserClient::memRow(uint64_t t)
{
	enum { kTop = 6 };
	struct {
		char name[20];
		int pid;
		uint64_t own, imp;
		uint32_t bos;
	} top[kTop];
	uint64_t own_all = 0, imp_all = 0;
	uint32_t clients = 0, busy = 0;
	char line[512];
	int at = 0;

	bzero(top, sizeof(top));
	if (agx_clients_lock == NULL) {
		return;
	}
	IOLockLock(agx_clients_lock);
	for (AGXDeviceUserClient * c = agx_clients; c != NULL; c = c->link_) {
		uint64_t own = 0, imp = 0;
		uint32_t bos = 0;

		clients++;
		if (!IOLockTryLock(c->lock_)) {
			busy++;
			continue;
		}
		for (uint32_t i = 0; i < c->cap_; i++) {
			if (c->bos_[i].handle == 0 || c->bos_[i].memory == NULL) {
				continue;
			}
			bos++;
			if (c->bos_[i].imported) {
				imp += c->bos_[i].bytes;
			} else {
				own += c->bos_[i].bytes;
			}
		}
		IOLockUnlock(c->lock_);
		own_all += own;
		imp_all += imp;
		for (int k = 0; k < kTop; k++) {
			if (own + imp > top[k].own + top[k].imp) {
				memmove(&top[k + 1], &top[k], (kTop - 1 - k) * sizeof(top[0]));
				strlcpy(top[k].name, c->name_, sizeof(top[k].name));
				top[k].pid = c->pid_;
				top[k].own = own;
				top[k].imp = imp;
				top[k].bos = bos;
				break;
			}
		}
	}
	IOLockUnlock(agx_clients_lock);
	if (clients == 0) {
		return;
	}
	for (int k = 0; k < kTop && top[k].own + top[k].imp != 0 && at < (int)sizeof(line) - 80; k++) {
		at += snprintf(line + at, sizeof(line) - at, "%s%s(%d) %llu+%llu/%u", k ? ", " : "", top[k].name, top[k].pid,
		    top[k].own >> 20, top[k].imp >> 20, top[k].bos);
	}
	if (at == 0) {
		strlcpy(line, "none holds buffers", sizeof(line));
	}
	IOLog("icemem: t=%llu gpu clients %u (%u busy), own %llu MB + imported %llu MB; by process MB own+imported/bos: %s\n", t,
	    clients, busy, own_all >> 20, imp_all >> 20, line);
}

extern "C" void agx_mem_row(uint64_t t);
extern "C" void
agx_mem_row(uint64_t t)
{
	AGXDeviceUserClient::memRow(t);
}

/*
 * render1 (21 Nov), icerender=<s> (osfmk/arm64/hakios_memtel.c calls this every s seconds): one row per GPU client that
 * submitted or waited since the last row -- submissions and IBs, the time the submissions spent walking page attributes
 * (total, longest one, pages a submission), the fence waits (count, mean, the share that came by the 10 ms re-check),
 * the buffers (owned with a CPU view / owned / imported, MB) and the largest one with its metadata text -- and one
 * summary row. The question: where a frame's time goes in the kernel for WindowServer and the clients that draw.
 * agx_clients_lock, then each lock_ TRIED, as memRow. No state outside the connections.
 */
void
AGXDeviceUserClient::renderRows(void)
{
	uint32_t clients = 0, quiet = 0, busy = 0;

	if (agx_clients_lock == NULL) {
		return;
	}
	IOLockLock(agx_clients_lock);
	for (AGXDeviceUserClient * c = agx_clients; c != NULL; c = c->link_) {
		uint64_t own = 0, imp = 0, viewed = 0, big = 0, look_us = 0, max_us = 0, wait_us = 0;
		uint32_t bos = 0, views = 0, subs, waits, longw, ibs;
		char meta[24] = "";

		clients++;
		if (!IOLockTryLock(c->lock_)) {
			busy++;
			continue;
		}
		subs = c->submits_ - c->rSubs_;
		ibs = (uint32_t)c->ibs_ - c->rIbs_;
		waits = c->waits_ - c->rWaits_;
		longw = c->waitsLong_ - c->rWaitsLong_;
		absolutetime_to_nanoseconds(c->look_ - c->rLook_, &look_us);
		absolutetime_to_nanoseconds(c->lookMax_, &max_us);
		absolutetime_to_nanoseconds(c->waitAbs_ - c->rWaitAbs_, &wait_us);
		look_us /= 1000;
		max_us /= 1000;
		wait_us /= 1000;
		const uint64_t pages = c->pagesWin_;
		c->rSubs_ = c->submits_;
		c->rIbs_ = (uint32_t)c->ibs_;
		c->rWaits_ = c->waits_;
		c->rWaitsLong_ = c->waitsLong_;
		c->rLook_ = c->look_;
		c->rWaitAbs_ = c->waitAbs_;
		c->lookMax_ = 0;
		c->pagesWin_ = 0;
		for (uint32_t i = 0; i < c->cap_; i++) {
			const AGXBo * b = &c->bos_[i];

			if (b->handle == 0 || b->memory == NULL) {
				continue;
			}
			bos++;
			if (b->imported) {
				imp += b->bytes;
			} else {
				own += b->bytes;
				if (b->view != NULL) {
					views++;
					viewed += b->bytes;
				}
			}
			if (b->bytes > big) {
				big = b->bytes;
				snprintf(meta, sizeof(meta), "%.*s", (int)(b->meta_bytes < sizeof(meta) - 1 ? b->meta_bytes :
				    sizeof(meta) - 1), b->meta);
				for (char * m = meta; *m != 0; m++) {
					*m = (*m < 0x20 || *m > 0x7e) ? '.' : *m;
				}
			}
		}
		const uint32_t missed = c->missed_, audits = c->audits_;
		const uint32_t mode = c->wcscan_;
		/* KFP: the manifest submissions since the last row (methods 19 / 21) and what their ranges cost */
		const uint32_t man[5] = { c->mSubs_ - c->rMan_[0], c->mEntries_ - c->rMan_[1], c->mBad_ - c->rMan_[2],
			                  c->mSkips_ - c->rMan_[3], c->mUntagged_ - c->rMan_[4] };
		const uint64_t cleanKb = c->mCleanKb_ - c->rCleanKb_;
		c->rMan_[0] = c->mSubs_;
		c->rMan_[1] = c->mEntries_;
		c->rMan_[2] = c->mBad_;
		c->rMan_[3] = c->mSkips_;
		c->rMan_[4] = c->mUntagged_;
		c->rCleanKb_ = c->mCleanKb_;
		IOLockUnlock(c->lock_);
		if (man[0] != 0) {
			IOLog("icerender: agx %s(%d): kfp %u manifest subs, %u ranges: cleaned %llu KB, %u passed at their tag, %u "
			    "untagged (the client's), %u refused\n", c->name_, c->pid_, man[0], man[1], cleanKb, man[3], man[4], man[2]);
		}
		/* (name_ and pid_ are set once at birth; the connection stays linked while agx_clients_lock is held) */
		if (subs != 0 || waits != 0) {
			IOLog("icerender: agx %s(%d): %u subs %u IBs; walk %llu us (max %llu, %llu pages a sub%s, audits %u missed %u); "
			    "waits %u (%llu us mean, %u >= 9 ms)\n", c->name_, c->pid_, subs, ibs, look_us, max_us,
			    subs ? pages / subs : 0, mode == 1 ? ", viewed only" : mode == 2 ? ", per-BO state" : "", audits, missed,
			    waits, waits ? wait_us / waits : 0, longw);
		} else {
			quiet++;
		}
		/* the buffers of a client that drew, and of a quiet one that holds 32 MB or more (the RAM question) */
		if (subs != 0 || waits != 0 || own + imp >= (32ull << 20)) {
			IOLog("icerender: agx %s(%d): bos %u: viewed %u = %llu MB of own %llu MB, imported %llu MB; largest %llu KB "
			    "'%s'\n", c->name_, c->pid_, bos, views, viewed >> 20, own >> 20, imp >> 20, big >> 10, meta);
		}
	}
	IOLockUnlock(agx_clients_lock);
	if (clients != 0) {
		IOLog("icerender: agx clients %u: %u quiet, %u busy (not read)\n", clients, quiet, busy);
	}
}

extern "C" void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);

static volatile uint32_t gAgxRtNc = 1u; /* 1=treat VM_WIMG_RT (0x17/0x16) as CPU non-cacheable (zero dc civac) */

extern "C" void opd2515_agx_set_rt_nc(uint32_t on);
extern "C" uint32_t opd2515_agx_get_rt_nc(void);
extern "C" void
opd2515_agx_set_rt_nc(uint32_t on)
{
	__atomic_store_n(&gAgxRtNc, on ? 1u : 0u, __ATOMIC_RELEASE);
}
extern "C" uint32_t
opd2515_agx_get_rt_nc(void)
{
	return __atomic_load_n(&gAgxRtNc, __ATOMIC_ACQUIRE);
}

__attribute__((noinline))
void
AGXDeviceUserClient::usbconDump(void)
{
	if (agx_clients_lock == NULL) {
		sm8845_usbcon_printf("\r\n[agx] no clients\r\n");
		return;
	}
	uint32_t total = 0, busy = 0;
	uint64_t bhSync = __atomic_load_n(&agx_retire_q.sync_freed, __ATOMIC_RELAXED);
	uint64_t bhDef = 0, bhRet = 0, bhPend = 0, bhRearm = 0;
	uint64_t bhFail = __atomic_load_n(&agx_retire_q.init_fail, __ATOMIC_RELAXED);
	if (agx_retire_lock != NULL) {
		IOSimpleLockLock(agx_retire_lock);
		bhDef   = agx_retire_q.deferred;
		bhRet   = agx_retire_q.retired;
		bhPend  = agx_retire_q.pending;
		bhRearm = agx_retire_q.rearmed;
		IOSimpleLockUnlock(agx_retire_lock);
	}
	sm8845_usbcon_printf("\r\n[agx] nolock=%u impclean=%u impinval=%u rtnc=%u boHold=sync:%llu,def:%llu,ret:%llu,pend:%llu,rearm:%llu,fail:%llu\r\n",
	    agx_nolock() ? 1u : 0u, agx_impclean() ? 1u : 0u, agx_impinval() ? 1u : 0u,
	    __atomic_load_n(&gAgxRtNc, __ATOMIC_ACQUIRE),
	    (unsigned long long)bhSync, (unsigned long long)bhDef, (unsigned long long)bhRet,
	    (unsigned long long)bhPend, (unsigned long long)bhRearm, (unsigned long long)bhFail);
	IOLockLock(agx_clients_lock);
	for (AGXDeviceUserClient * c = agx_clients; c != NULL; c = c->link_) {
		total++;
		if (!IOLockTryLock(c->lock_)) {
			busy++;
			continue;
		}
		const uint32_t subs = c->submits_;
		const uint32_t waits = c->waits_;
		const uint32_t longw = c->waitsLong_;
		const uint32_t wc = c->wcscan_;
		const uint32_t kfp = c->kfp_;
		const uint32_t msubs = c->mSubs_;
		const uint32_t mskips = c->mSkips_;
		const uint32_t csubs = c->cleanSubs_;
		const uint32_t invw = c->invWalks_;
		const uint64_t mckb = c->mCleanKb_;
		uint64_t lookNs = 0, lookMaxNs = 0, waitNs = 0, cleanNs = 0, cleanMaxNs = 0;
		absolutetime_to_nanoseconds(c->look_, &lookNs);
		absolutetime_to_nanoseconds(c->lookMax_, &lookMaxNs);
		absolutetime_to_nanoseconds(c->waitAbs_, &waitNs);
		absolutetime_to_nanoseconds(c->cleanAbs_, &cleanNs);
		absolutetime_to_nanoseconds(c->cleanMax_, &cleanMaxNs);
		IOLockUnlock(c->lock_);
		if (subs == 0 && waits == 0) {
			continue;
		}
		sm8845_usbcon_printf(
		    "[agx] %s(%d): wc=%u kfp=%u subs=%u walk=%lluus(max=%llu) clean=%u(%lluus/max=%llu) inv=%u wait=%u(%lluus,>=9ms=%u) man=%u(skip=%u,kb=%llu)\r\n",
		    c->name_, c->pid_, wc, kfp, subs,
		    (unsigned long long)(subs ? (lookNs / 1000ull) / subs : 0ull),
		    (unsigned long long)(lookMaxNs / 1000ull),
		    csubs,
		    (unsigned long long)(csubs ? (cleanNs / 1000ull) / csubs : 0ull),
		    (unsigned long long)(cleanMaxNs / 1000ull),
		    invw, waits,
		    (unsigned long long)(waits ? (waitNs / 1000ull) / waits : 0ull),
		    longw, msubs, mskips, (unsigned long long)mckb);
	}
	IOLockUnlock(agx_clients_lock);
	sm8845_usbcon_printf("[agx] END clients=%u busy=%u\r\n", total, busy);
}

extern "C" void opd2515_agx_usbcon_dump(void);
extern "C" void
opd2515_agx_usbcon_dump(void)
{
	AGXDeviceUserClient::usbconDump();
}

extern "C" void agx_render_rows(void);
extern "C" void
agx_render_rows(void)
{
	AGXDeviceUserClient::renderRows();
}

AGXDeviceUserClient *
AGXDeviceUserClient::make(task_t task, void * securityID, UInt32 type, OSDictionary * properties)
{
	AGXDeviceUserClient * uc = new AGXDeviceUserClient;

	if (uc != NULL && !uc->initWithTask(task, securityID, type, properties)) {
		OSSafeReleaseNULL(uc);
	}
	return uc;
}

/*
 * The connection's GPU: the A840's when its API serves, the stand-in for the self-test's own kernel connections under
 * iceagx_selftest=3, else none (the skeleton). A GPU space each (the kit has 32 on macOS, ASID 2..33); none free: refused busy, as
 * Adreno740's mount (NativeAdrenoPublish.cpp:464-531, 1224) and piano's slots (gpu-userspace.md:226).
 */
IOReturn
AGXDeviceUserClient::mount(void)
{
	IOReturn r = kIOReturnSuccess;

	if (agx_clients_lock_get() == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(agx_clients_lock);
	if (agx_a840.up()) {
		gpu_ = &agx_a840;
	} else if (agx_soft_on && task_ == kernel_task) {
		gpu_ = &agx_softgpu;
	}
	if (gpu_ != NULL) {
		if (agx_stopping) {
			r = kIOReturnNotReady;
		} else if (gpu_->space_create(&space_) != 0) {
			r = kIOReturnBusy;
		} else {
			bos_ = IONewZero(AGXBo, 64);
			cap_ = bos_ != NULL ? 64 : 0;
			if (bos_ == NULL) {
				gpu_->space_destroy(space_);
				r = kIOReturnNoMemory;
			}
		}
		if (r == kIOReturnSuccess) {
			next_ = 1;
			queues_ = 1;
			live_ = true;
			link_ = agx_clients;
			agx_clients = this;
		}
	}
	IOLockUnlock(agx_clients_lock);
	return r;
}

uint64_t
AGXDeviceUserClient::maxBytes(void)
{
	uint32_t chip;
	uint64_t base, trap, start, size;

	gpu_->facts(&chip, &base, &trap, &start, &size);
	/* the window, as UniXNU (NativeAdrenoUserClient.h:53-54), at most 4 GiB less a page (piano gpu-userspace.md:760) */
	return size < 0xfffff000ull ? size : 0xfffff000ull;
}

AGXBo *
AGXDeviceUserClient::find(uint64_t handle)
{
	for (uint32_t i = 0; handle != 0 && i < cap_; i++) {
		if (bos_[i].handle == handle) {
			return &bos_[i];
		}
	}
	return NULL;
}

/* a free slot, the table grown when full (lock_ held) */
AGXBo *
AGXDeviceUserClient::slot(void)
{
	for (uint32_t i = 0; i < cap_; i++) {
		if (bos_[i].handle == 0) {
			return &bos_[i];
		}
	}
	if (cap_ >= 0x100000) {
		return NULL;
	}
	AGXBo * made = IONewZero(AGXBo, 2 * cap_);
	if (made == NULL) {
		return NULL;
	}
	memcpy(made, bos_, cap_ * sizeof(AGXBo));
	IODelete(bos_, AGXBo, cap_);
	bos_ = made;
	cap_ *= 2;
	return &bos_[cap_ / 2];
}

/* KINV: the list without its stale entries (a slot freed, reused or unmapped since it was listed); lock_ held */
void
AGXDeviceUserClient::invCompact(void)
{
	uint32_t keep = 0;

	for (uint32_t i = 0; i < invN_; i++) {
		const AGXInv e = inv_[i];
		AGXBo * b = e.slot < cap_ ? &bos_[e.slot] : NULL;

		if (b == NULL || b->handle != e.handle) {
			continue;
		}
		if (!b->ilisted || b->iova == 0 || b->memory == NULL) {
			b->ilisted = false;
			continue;
		}
		inv_[keep++] = e;
	}
	invN_ = keep;
}

/* KINV: a writable import the GPU sees non-cacheable, listed once (A740 NativeAdrenoVm.cpp:520-537 enlist); lock_ held */
void
AGXDeviceUserClient::invEnlist(AGXBo * bo)
{
	if (bo->ilisted) {
		return;
	}
	if (invN_ == invCap_) {
		invCompact();
	}
	if (invN_ == invCap_) {
		const uint32_t cap = invCap_ != 0 ? 2 * invCap_ : 16;
		AGXInv * made = cap <= 0x100000 ? IONewZero(AGXInv, cap) : NULL;

		if (made == NULL) {
			static volatile SInt32 told;

			if (OSIncrementAtomic(&told) < 4) {
				IOLog("agx: %s: iceagx_impinval: no room to list import %llu: it is not invalidated after completion\n",
				    name_, bo->handle);
			}
			return;
		}
		if (inv_ != NULL) {
			memcpy(made, inv_, invN_ * sizeof(AGXInv));
			IODelete(inv_, AGXInv, invCap_);
		}
		inv_ = made;
		invCap_ = cap;
	}
	inv_[invN_].slot = (uint32_t)(bo - bos_);
	inv_[invN_].handle = bo->handle;
	invN_++;
	bo->ilisted = true;
}

/*
 * KINV: the fences waiting in the ring that the GPU has done are retired; if any was, every listed import's lines are
 * cleaned and invalidated once (A740 NativeAdrenoSubmit.cpp:512-524 release -> NativeAdrenoVm.cpp:596-619 acquireImported),
 * or with `fold` left to KFIX's clean that the caller (Submit) runs at once over the same imports. lock_ held.
 */
void
AGXDeviceUserClient::invRetire(bool fold)
{
	uint32_t done = 0;

	if (gpu_ == NULL) {
		return;
	}
	while (ipN_ != 0 && gpu_->done(ipend_[ipHead_])) {
		ipHead_ = (ipHead_ + 1) % kInvPend;
		ipN_--;
		done++;
	}
	if (done == 0) {
		return;
	}
	if (fold) {
		invNote(0, 0, done);
		return;
	}
	const uint64_t began = mach_absolute_time();
	uint64_t pages = 0;
	uint32_t keep = 0;

	__asm__ volatile ("dsb sy" ::: "memory");
	for (uint32_t i = 0; i < invN_; i++) {
		const AGXInv e = inv_[i];
		AGXBo * b = e.slot < cap_ ? &bos_[e.slot] : NULL;

		if (b == NULL || b->handle != e.handle) {
			continue;
		}
		if (!b->ilisted || b->iova == 0 || b->memory == NULL) {
			b->ilisted = false;
			continue;
		}
		pages += agx_import_clean(b->memory, b->from, b->bytes, true);
		inv_[keep++] = e;
	}
	invN_ = keep;
	__asm__ volatile ("dsb sy" ::: "memory");
	invNote(pages, mach_absolute_time() - began, 0);
}

/* KINV: the counter (lock_ held): at the connection's first walk or fold, then at most once per 10 s */
void
AGXDeviceUserClient::invNote(uint64_t pages, uint64_t took, uint32_t folded)
{
	uint64_t ten = 0;
	const uint64_t now = mach_absolute_time();

	if (folded != 0) {
		winFold_ += folded;
	} else {
		invWalks_++;
		invPages_ += pages;
		winWalks_++;
		winPages_ += pages;
		winAbs_ += took;
		winMax_ = took > winMax_ ? took : winMax_;
	}
	nanoseconds_to_absolutetime(10000000000ull, &ten);
	if (winStart_ != 0 && now - winStart_ < ten) {
		return;
	}
	if (!hakios_icequiet(0x02u)) {
		uint64_t us = 0, max = 0, span = 0;

		absolutetime_to_nanoseconds(winAbs_, &us);
		absolutetime_to_nanoseconds(winMax_, &max);
		absolutetime_to_nanoseconds(winStart_ != 0 ? now - winStart_ : 0, &span);
		IOLog("agx: %s: imports invalidated after GPU completion (iceagx_impinval=1): %u walks, %llu pages in %llu us "
		    "(longest %llu us) over %llu s; %u completions left to the pre-submit clean; %u writable imports listed; %u walks, "
		    "%llu pages so far\n", name_, winWalks_, winPages_, us / 1000, max / 1000, span / 1000000000ull, winFold_, invN_,
		    invWalks_, invPages_);
	}
	winStart_ = now;
	winWalks_ = winFold_ = 0;
	winPages_ = winAbs_ = winMax_ = 0;
}

/* this connection's views of one buffer taken down (Adreno740 NativeAdrenoPublish.cpp:532-555; never with lock_ held) */
void
AGXDeviceUserClient::dropViews(IOMemoryDescriptor * memory)
{
	IOMemoryMap * map;

	while ((map = removeMappingForDescriptor(memory)) != NULL) {
		map->release();
	}
}

/*
 * A buffer's memory given back (never with lock_ held; the GPU no longer maps it): its CPU view's mappings in this
 * connection are taken down first. For an AGXBoView (hold != NULL), backing pages stay wired until BOTH this BO slot
 * releases its hold reference AND XNU's iokit_physical_descriptor_close_notify (device_close) confirms zero user
 * mappings, mach_vm_remap aliases, memory entries, or corpse vm_map_entries remain (preventing pmap_assert_free).
 */
bool
AGXDeviceUserClient::releaseBo(IOMemoryDescriptor * memory, IOMemoryDescriptor * view, AgxBoHoldNode * hold, uint64_t bytes, bool owned, bool cc)
{
	if (view != NULL) {
		dropViews(view);
		view->release();
	}
	if (hold != NULL) {
		if (agx_bo_hold_drop_bo(hold)) {
			__atomic_add_fetch(&agx_retire_q.sync_freed, 1, __ATOMIC_RELAXED);
			agx_bo_hold_free_memory(hold);
		}
		return true;
	}
	if (owned && agx_wc_explicit() && !cc) {
		IOBufferMemoryDescriptor * b = OSDynamicCast(IOBufferMemoryDescriptor, memory);

		(void)agx_bo_attr(memory, round_page_64(bytes), VM_WIMG_USE_DEFAULT, false);
		if (b != NULL && b->getBytesNoCopy() != NULL) {
			agx_push(b->getBytesNoCopy(), (size_t)round_page_64(bytes));   /* (no line of it outlives it) */
		} else {
			agx_clean_range(memory, 0, round_page_64(bytes), true);
		}
	}
	memory->complete();
	memory->release();
	return true;
}

/*
 * Every buffer out of the GPU's space and the space given back (lock_ held): after this connection's last fence, waited up
 * to 2 s when `wait`. A fence that never comes (a hang) leaves the buffers mapped and wired and the space kept: nothing the
 * GPU may still touch goes back to the VM (Adreno740 clientClose, NativeAdrenoPublish.cpp:577-583).
 */
void
AGXDeviceUserClient::unmapAll(bool wait)
{
	bool idle;

	if (stopped_ || gpu_ == NULL) {
		return;
	}
	if (made_ != 0 || submits_ != 0) {
		uint64_t ns = 0;

		/* what the process did with the GPU, once, where the connection gives it back (a close, or the GPU's way down) */
		absolutetime_to_nanoseconds(look_, &ns);
		IOLog("agx: %s: used space %u: %u buffers made (%u imported), %u submissions (%llu IBs; %llu us looking at page "
		    "attributes), last fence %u\n", name_, space_, made_, imports_, submits_, ibs_, ns / 1000, last_);
	}
	if (wait && last_ != 0 && !gpu_->done(last_)) {
		(void)gpu_->wait(last_, 2000);
	}
	idle = last_ == 0 || gpu_->done(last_);
	if (idle) {
		invRetire(false);       /* KINV: the writable imports' lines after the last completion, before the unmap (A740 :448-455) */
	}
	for (uint32_t i = 0; idle && i < cap_; i++) {
		if (bos_[i].handle != 0 && bos_[i].iova != 0) {
			if (gpu_->unmap(space_, bos_[i].iova, bos_[i].bytes) != 0 && opd2515_gpu_tlbkeep()) {
				/*
				 * PUD-G2 (pudding fc83e188), icegpu_tlbkeep=1: the TLB did not say it had forgotten them: the
				 * pages stay the GPU's (leaked on purpose, wired), not given back with the rest at shut()
				 */
				IOLog("agx: %s: BO %llu (%llu bytes at %#llx): the unmap's TLB sync did not finish: its pages are kept "
				    "(icegpu_tlbkeep)\n", name_, bos_[i].handle, bos_[i].bytes, bos_[i].iova);
				bos_[i].memory = NULL;
				bos_[i].view = NULL;
				bos_[i].hold = NULL;
			}
			bos_[i].iova = 0;
		}
	}
	if (idle) {
		gpu_->space_destroy(space_);
	} else {
		IOLog("agx: %s: fence %u never came: its buffers and GPU space are kept\n", name_, last_);
		for (uint32_t i = 0; i < cap_; i++) {
			bos_[i].memory = NULL;  /* (leaked on purpose: wired, still in the GPU's tables) */
			bos_[i].view = NULL;
			bos_[i].hold = NULL;
			bos_[i].handle = 0;
		}
		count_ = 0;
	}
	stopped_ = true;
}

/* the GPU's way down (agx_clients_lock held): this connection gives the GPU back now; its calls answer not ready from here */
void
AGXDeviceUserClient::stop(void)
{
	IOLockLock(lock_);
	if (live_ && !closed_) {
		unmapAll(true);
	}
	IOLockUnlock(lock_);
}

/* the connection's end, once (close, or free without one): its GPU state given back, its buffers released, unlisted */
bool
AGXDeviceUserClient::shut(void)
{
	AGXBo * gone = NULL;
	uint32_t n = 0, cap = 0;

	IOLockLock(lock_);
	if (closed_) {
		IOLockUnlock(lock_);
		return false;
	}
	closed_ = true;
	if (live_) {
		unmapAll(true);
		cap = cap_;
		gone = cap != 0 ? IONewZero(AGXBo, cap) : NULL;
		for (uint32_t i = 0; i < cap_; i++) {
			if (bos_[i].handle != 0 && bos_[i].memory != NULL && gone != NULL) {
				gone[n++] = bos_[i];
			}
			if (gone != NULL) {
				bzero(&bos_[i], sizeof(bos_[i]));
			}
		}
		count_ = 0;
	}
	IOLockUnlock(lock_);
	for (uint32_t i = 0; i < n; i++) {
		(void)releaseBo(gone[i].memory, gone[i].view, gone[i].hold, gone[i].bytes, !gone[i].imported, gone[i].cc);
	}
	if (gone != NULL) {
		IODelete(gone, AGXBo, cap);
	}
	if (live_) {
		IOLockLock(agx_clients_lock);
		for (AGXDeviceUserClient ** at = &agx_clients; *at != NULL; at = &(*at)->link_) {
			if (*at == this) {
				*at = link_;
				break;
			}
		}
		IOLockUnlock(agx_clients_lock);
	}
	return true;
}

IOReturn
AGXDeviceUserClient::clientClose(void)
{
	if (lock_ == NULL || !shut()) {
		return kIOReturnNotOpen;        /* (a second close: refused, nothing done) */
	}
	if (getProvider() != NULL) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
AGXDeviceUserClient::free(void)
{
	if (lock_ != NULL) {
		(void)shut();                   /* (released without a close: given back here) */
	}
	if (bos_ != NULL) {
		/* (closed: every slot is empty; never opened past mount: nothing was made) */
		IODelete(bos_, AGXBo, cap_);
		bos_ = NULL;
	}
	if (inv_ != NULL) {
		IODelete(inv_, AGXInv, invCap_);        /* KINV */
		inv_ = NULL;
	}
	if (lock_ != NULL) {
		IOLockFree(lock_);
		lock_ = NULL;
	}
	IOUserClient::free();
}

/* a CPU-map token's buffer for IOConnectMapMemory64 (and its unmap): only while a BoCpuMap lease is held */
IOReturn
AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn r = kIOReturnNotFound;

	if (memory == NULL || options == NULL) {
		return kIOReturnBadArgument;
	}
	*memory = NULL;
	if (!live_) {
		return kIOReturnUnsupported;
	}
	if (type == kAGXStatType) {
		/* KFP: the status page, read-only whatever the caller asks (Adreno740 a8a41de NativeAdrenoPublish.cpp:809-815) */
		IOBufferMemoryDescriptor * page = (kfp_ & 1) != 0 && gpu_ == &agx_a840 && !closed_ ? agx_stat_page() : NULL;

		if (page == NULL) {
			return kIOReturnUnsupported;
		}
		page->retain();
		*memory = page;
		*options = kIOMapReadOnly;
		if (!(refused_ & (1u << 31))) {
			/* once a connection (refused_ is the skeleton's: its bit 31 marks this line, as bit 8 marks GetStatus's) */
			refused_ |= 1u << 31;
			IOLog("agx: %s: the status page handed out, read-only (agx-kfp)\n", name_);
		}
		return kIOReturnSuccess;
	}
	IOLockLock(lock_);
	if (closed_) {
		r = kIOReturnNotReady;
	} else if (type != 0 && type <= cap_ && bos_[type - 1].handle != 0 && !bos_[type - 1].imported &&
	    bos_[type - 1].leases != 0 && bos_[type - 1].view != NULL) {
		/* the CPU view (made at BoCpuMap), one descriptor per token so that an unmap finds its mapping (kIOMapReference) */
		agx_bo_view_event(&bos_[type - 1]);     /* render1: a mapping of the view is coming */
		bos_[type - 1].view->retain();
		*memory = bos_[type - 1].view;
		*options = 0;                   /* the view's own mode, write-combined (any other is made so: AGXBoView) */
		r = kIOReturnSuccess;
	}
	IOLockUnlock(lock_);
	return r;
}

IOReturn
AGXDeviceUserClient::run(uint32_t method, const void * in, uint32_t inSize, void * out, uint32_t * outSize)
{
	if (closed_) {
		return kIOReturnNotReady;
	}
	if (live_) {
		IOReturn r;

		if (method >= mSubmitManifest && method <= mSubmitManifestFlex && (kfp_ & 2) != 0) {
			return manifest(method, in, inSize, out, outSize);      /* KFP: its own size rules */
		}
		/* exact records both ways; an unknown method is unsupported (NativeAdrenoUserClient.cpp:562-565) */
		if (method < 1 || method > kAGXMethods) {
			return kIOReturnUnsupported;
		}
		if (inSize != agx_in[method] || *outSize != agx_out[method] || (agx_in[method] != 0 && in == NULL) ||
		    (agx_out[method] != 0 && out == NULL)) {
			return kIOReturnBadArgument;
		}
		r = live(method, in, out);
		if (r == kIOReturnSuccess) {
			*outSize = agx_out[method];
		}
		return r;
	}
	/* no GPU: g6b-0's skeleton, unchanged */
	if (method < 1 || method > kAGXMethods || inSize != agx_in[method] || *outSize < agx_out[method] ||
	    (agx_in[method] != 0 && in == NULL) || (agx_out[method] != 0 && out == NULL)) {
		return kIOReturnBadArgument;
	}
	if (method == mQuery) {
		AGXAbiParams p = { .abi_version = kAGXAbiVersion, .input_bits = 48, .output_bits = 36, .flags = 0,
			           .max_bo_bytes = 256ULL << 20 };

		memcpy(out, &p, sizeof(p));
		*outSize = sizeof(p);
		IOLog("agx: %s: Query: ABI v2 (skeleton)\n", name_);
		return kIOReturnSuccess;
	}
	if (!(refused_ & (1u << method))) {
		refused_ |= 1u << method;
		IOLog("agx: %s: method %u refused (skeleton)\n", name_, method);
	}
	return kIOReturnUnsupported;
}

/*
 * The methods over the GPU half (in and out are exact records, checked). Answers as Adreno740's NativeAdrenoUserClient
 * (a8fa18f .cpp:203-784) and as Turnip's darwin backend reads them (UniXNU 9248bdac patches/mesa/turnip-darwin-kmd.patch).
 */
IOReturn
AGXDeviceUserClient::live(uint32_t method, const void * in, void * out, const AGXSubmitView * view)
{
	IOReturn r = kIOReturnSuccess;
	AGXBo * bo;

	switch (method) {
	case mQuery: {
		/* the space's input range is the SMMU bank's 39 bits, its output 36 (hakios_iceland_gpu.c TCR_39 / TCR2_36) */
		AGXAbiParams p = { kAGXAbiVersion, 39, 36, kAGXParamsHostImport | (agx_owned_coherent() ? kAGXParamsOwnedCoherent : 0u),
			           maxBytes() };

		/* KFP: what agx-kfp lets this connection use (NativeMetal turns each path on by its flag: lib.rs query_params) */
		if ((kfp_ & 2) != 0) {
			p.flags |= kAGXParamsSubmitManifest | kAGXParamsManifestSeed | kAGXParamsManifestFlex;
		}
		if ((kfp_ & 1) != 0 && gpu_ == &agx_a840 && agx_stat_page() != NULL) {
			p.flags |= kAGXParamsStatusPage;
		}

		memcpy(out, &p, sizeof(p));
		return kIOReturnSuccess;
	}
	case mGetDeviceInfo: {
		AGXAbiDeviceInfo d;

		bzero(&d, sizeof(d));
		gpu_->facts(&d.chip_id, &d.gmem_base, &d.uche_trap_base, &d.va_start, &d.va_size);
		/* Linux a2e1ea44d3c3: GMEM 18 MiB (a8xx_catalog.c:1062-1069); kaanapali's UBWC 6.0, highest bank bit 16
		 * (drivers/soc/qcom/ubwc_config.c:81-83, 123); swizzle levels 2+3 and the 8-channel macrotile, as Fedora's msm
		 * reports them (the kit's GET_PARAM answers, hakios_iceland_gpu.c ice_gpu_parameter) */
		d.gmem_bytes = 2432u * 1024u;  /* Adreno 829 (gen80900): 2,432 KiB GMEM */
		d.highest_bank_bit = 16;
		d.ubwc_swizzle = 6;
		d.macrotile_mode = 1;
		d.ubwc_version = 6;
		d.flags = kAGXDeviceClientIova;
		if (d.chip_id == 0) {
			return kIOReturnNotReady;
		}
		memcpy(out, &d, sizeof(d));
		return kIOReturnSuccess;
	}
	case mGetStatus: {
		/*
		 * With agx-getstatus=0: "no counters", which Turnip accepts (turnip-darwin-kmd.patch :1745; piano e76e8079
		 * gpu-userspace.md:211), said once a connection. Otherwise (NMK; KERN: built in =1, agx_getstatus above) the GPU
		 * half's counts; one line per connection at its first answer and at each change (refused_ is the skeleton's alone,
		 * so its bit 8 marks the first answer here). The line keeps its "(agx-getstatus=1)": the value in force.
		 */
		uint32_t * said = statusSaid_;
		uint32_t c[4] = { 0, 0, 0, 0 };
		AGXAbiStatus st;

		if (!agx_getstatus()) {
			if (!(refused_ & (1u << mGetStatus))) {
				refused_ |= 1u << mGetStatus;
				IOLog("agx: %s: GetStatus refused (agx-getstatus=0): no counters\n", name_);
			}
			return kIOReturnUnsupported;
		}
		if (gpu_ == &agx_a840) {
			opd2515_gpu_agx_status(&c[0], &c[1], &c[2], &c[3]);
		}
		st.faults = c[0];
		st.suspends = c[1];
		memcpy(out, &st, sizeof(st));
		if (!(refused_ & (1u << mGetStatus)) || said[0] != c[0] || said[1] != c[1]) {
			refused_ |= 1u << mGetStatus;
			said[0] = c[0];
			said[1] = c[1];
			IOLog("agx: %s: GetStatus (agx-getstatus=1): faults %u (restarts failed), suspends %u (restarts done); fences "
			    "%u issued, %u retired\n", name_, c[0], c[1], c[2], c[3]);
		}
		return kIOReturnSuccess;
	}
	case mSetMetadata: {
		const AGXAbiMetadata * m = (const AGXAbiMetadata *)in;
		char line[65];
		uint32_t n = m->bytes < 64 ? m->bytes : 64;

		/* the userland GPU test reports its result this way, text first, handle second (AdrenoMetal c1351337
		 * NativeAdrenoUserTest.h:104-113, Adreno740 NativeAdrenoPublish.cpp:755-764): the first 16 lines go to the log */
		if (said_ < 16) {
			said_++;
			for (uint32_t i = 0; i < n; i++) {
				line[i] = m->text[i] >= 0x20 && m->text[i] < 0x7f ? m->text[i] : '.';
			}
			line[n] = 0;
			IOLog("agx: %s says \"%s\"\n", name_, line);
		}
		break;
	}
	case mSetPriority: {
		const AGXAbiPriority * p = (const AGXAbiPriority *)in;

		/* MTLGPUPriority 0..5, 3 (disabled) refused in the foreground (NativeAdrenoUserClient.cpp:397-400); one ring here */
		if (p->foreground > 5 || p->background > 5 || p->foreground == 3) {
			return kIOReturnBadArgument;
		}
		break;
	}
	case mNote: {
		const AGXAbiNote * note = (const AGXAbiNote *)in;

		if ((note->kind != 1 && note->kind != 2) || note->count > 30) {
			return kIOReturnBadArgument;
		}
		OSIncrementAtomic((volatile SInt32 *)&notes_);
		return kIOReturnSuccess;
	}
	case mBoAlloc: {
		const AGXAbiBoAlloc * a = (const AGXAbiBoAlloc *)in;
		IOBufferMemoryDescriptor * md;
		const bool cc = (agx_cc_now() & 1) != 0;        /* CHX (G2): IO-coherent: the pages stay write-back */

		if (a->bytes == 0 || (a->bytes & 4095) || a->bytes > maxBytes() || a->align_log2 < 12 || a->align_log2 > 24 ||
		    a->contiguous > 1) {
			return kIOReturnBadArgument;
		}
		if (a->contiguous) {
			return kIOReturnUnsupported;    /* (one physical span: not offered; Turnip asks contiguous 0, kmd patch :1093) */
		}
		/* made before the lock (Adreno740 NativeAdrenoPublish.cpp:840-842): wired kernel memory, default-cacheable, below the
		 * SMMU's 36-bit output, zeroed, its lines cleaned and invalidated, then write-combined before anything else maps it
		 * (c0e3199 NativeAdrenoMemory.cpp:127-152, :228-237; the attribute: above AGXBo) */
		if (!agx_wc_explicit()) {
			/* iceagx_wc=0: g6b-1's (c114a2b): pageable write-combined memory, zeroed through a passing kernel view */
			IOMemoryMap * passing = NULL;

			md = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable |
			    kIOMapWriteCombineCache, (vm_size_t)round_page_64(a->bytes), PAGE_SIZE);
			if (md != NULL && md->prepare() != kIOReturnSuccess) {
				OSSafeReleaseNULL(md);
			}
			if (md != NULL && (passing = md->map(kIOMapAnywhere | kIOMapDefaultCache)) == NULL) {
				md->complete();
				OSSafeReleaseNULL(md);
			}
			if (md == NULL) {
				IOLog("agx: %s: mBoAlloc(wc=0) FAILED bytes=%llu (count=%u cap=%u)\n",
				    name_, a->bytes, count_, cap_);
				return kIOReturnNoMemory;
			}
			bzero((void *)passing->getVirtualAddress(), (size_t)round_page_64(a->bytes));
			agx_push((const void *)passing->getVirtualAddress(), (size_t)round_page_64(a->bytes));
			passing->release();
		} else if (!agx_bo_use_kva()) {
			const uint64_t span = round_page_64(a->bytes);

			md = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable |
			    kIOMapDefaultCache, (vm_size_t)span, PAGE_SIZE);
			if (md != NULL && md->prepare() != kIOReturnSuccess) {
				OSSafeReleaseNULL(md);
			}
			if (md == NULL || !agx_zero_and_push_phys(md, span, !cc)) {
				IOLog("agx: %s: mBoAlloc(nokva) FAILED bytes=%llu (count=%u cap=%u)\n",
				    name_, a->bytes, count_, cap_);
				if (md != NULL) {
					md->complete();
					md->release();
				}
				return kIOReturnNoMemory;
			}
			if (!cc) {
				(void)agx_bo_attr(md, span, VM_WIMG_WCOMB, false);
			} else if (OSIncrementAtomic((volatile SInt32 *)&agx_cc_counts[0]) == 0) {
				IOLog("agx: %s: the first IO-coherent owned buffer (%llu bytes): pages write-back, CPU view copyback, GPU PTEs "
				    "write-back inner-shareable, no write-combine walk (iceagx_cc=2, the probe passed)\n", name_, a->bytes);
			}
		} else {
			md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryMapperNone,
			    (vm_size_t)round_page_64(a->bytes), ((1ull << 36) - 1) & ~(uint64_t)PAGE_MASK);
			if (md != NULL && md->prepare() != kIOReturnSuccess) {
				OSSafeReleaseNULL(md);
			}
			if (md == NULL || md->getBytesNoCopy() == NULL) {
				IOLog("agx: %s: mBoAlloc FAILED bytes=%llu (count=%u cap=%u)\n",
				    name_, a->bytes, count_, cap_);
				if (md != NULL) {
					md->complete();
					md->release();
				}
				return kIOReturnNoMemory;
			}
			bzero(md->getBytesNoCopy(), (size_t)round_page_64(a->bytes));
			if (!cc) {
				agx_push(md->getBytesNoCopy(), (size_t)round_page_64(a->bytes));
			}
			if (!cc) {
				(void)agx_bo_attr(md, round_page_64(a->bytes), VM_WIMG_WCOMB, false);
			} else if (OSIncrementAtomic((volatile SInt32 *)&agx_cc_counts[0]) == 0) {
				IOLog("agx: %s: the first IO-coherent owned buffer (%llu bytes): pages write-back, CPU view copyback, GPU PTEs "
				    "write-back inner-shareable, no write-combine walk (iceagx_cc=2, the probe passed)\n", name_, a->bytes);
			}
		}
		IOLockLock(lock_);
		bo = closed_ || stopped_ ? NULL : slot();
		if (bo != NULL) {
			bo->handle = next_++;
			bo->bytes = a->bytes;
			bo->memory = md;
			bo->cc = cc && agx_wc_explicit();
			count_++;
			made_++;
			((AGXAbiHandle *)out)->handle = bo->handle;
		}
		IOLockUnlock(lock_);
		if (bo == NULL) {
			(void)releaseBo(md, NULL, NULL, a->bytes, true, cc && agx_wc_explicit());
			return closed_ || stopped_ ? kIOReturnNotReady : kIOReturnNoMemory;
		}
		return kIOReturnSuccess;
	}
	case mBoImport: {
		const AGXAbiBoImport * i = (const AGXAbiBoImport *)in;
		mach_vm_address_t start = trunc_page_64(i->address), end = round_page_64(i->address + i->bytes);
		IOMemoryDescriptor * md;
		bool read_only = false;

		if (i->address == 0 || ((i->address | i->bytes) & 4095) || i->bytes == 0 || i->bytes > maxBytes() ||
		    end <= start) {
			return kIOReturnBadArgument;
		}
		/* the owning task's own pages (RedwoodGPU.cpp hostBuffer's way; NativeAdrenoABI.h:56-62); read-only ones read only */
		md = agx_import_range(start, end - start, kIODirectionInOut, task_);
		if (md != NULL && md->prepare() != kIOReturnSuccess) {
			OSSafeReleaseNULL(md);
			md = agx_import_range(start, end - start, kIODirectionOut, task_);
			read_only = true;
			if (md != NULL && md->prepare() != kIOReturnSuccess) {
				OSSafeReleaseNULL(md);
			}
		}
		if (md == NULL) {
			return kIOReturnVMError;
		}
		IOLockLock(lock_);
		bo = closed_ || stopped_ ? NULL : slot();
		if (bo != NULL) {
			bo->handle = next_++;
			bo->bytes = i->bytes;
			bo->from = i->address - start;
			bo->memory = md;
			bo->imported = true;
			bo->read_only = read_only;
			count_++;
			made_++;
			imports_++;
			((AGXAbiHandle *)out)->handle = bo->handle;
		}
		IOLockUnlock(lock_);
		if (bo == NULL) {
			md->complete();
			md->release();
			return closed_ || stopped_ ? kIOReturnNotReady : kIOReturnNoMemory;
		}
		return kIOReturnSuccess;
	}
	case mWaitFence: {
		const AGXAbiWaitFence * w = (const AGXAbiWaitFence *)in;
		uint32_t f = (uint32_t)w->fence, ms;

		if (w->fence == 0 || w->fence > 0xffffffffull) {
			return kIOReturnBadArgument;
		}
		IOLockLock(lock_);
		r = closed_ || stopped_ ? kIOReturnNotReady : last_ == 0 || (int32_t)(f - last_) > 0 ? kIOReturnBadArgument :
		    kIOReturnSuccess;
		IOLockUnlock(lock_);
		if (r != kIOReturnSuccess) {
			return r;
		}
		if (!gpu_->done(f)) {
			/* outside the lock (NativeAdrenoPublish.cpp:770-778); Turnip asks in slices of at most 100 ms (kmd patch :537-543) */
			ms = w->timeout_ns == 0 ? 0 : w->timeout_ns >= 0xffffffffull * 1000000 ? 0xffffffffu :
			    (uint32_t)((w->timeout_ns + 999999) / 1000000);
			/* render1: how long the client stood here (icerender= rows) */
			const uint64_t began = mach_absolute_time();
			const int k = gpu_->wait(f, ms);

			noteWait(mach_absolute_time() - began);
			if (k != 0) {
				return gpu_->up() ? kIOReturnTimeout : kIOReturnNotReady;
			}
		}
		if (impinval_) {
			/* KINV: the fence is done: the writable imports' lines before the client reads them (A740 wait -> release) */
			IOLockLock(lock_);
			if (!closed_ && !stopped_) {
				invRetire(false);
			}
			IOLockUnlock(lock_);
		}
		return kIOReturnSuccess;
	}
	case mGetTimestamp: {
		uint64_t t = gpu_->up() ? gpu_->ticks() : 0;

		if (t == 0) {
			return kIOReturnNotReady;
		}
		((AGXAbiU64 *)out)->value = t;
		return kIOReturnSuccess;
	}
	default:
		break;
	}

	/* the rest: the connection's own objects, under its lock */
	IOMemoryDescriptor * drop = NULL;
	IOMemoryDescriptor * freed = NULL, * freedView = NULL;
	AgxBoHoldNode * freedHold = NULL;
	uint64_t freedBytes = 0;
	bool freedOwned = false;
	bool freedCc = false;

	IOLockLock(lock_);
	if (closed_ || (stopped_ && method != mBoFree && method != mBoCpuUnmap)) {
		IOLockUnlock(lock_);
		return kIOReturnNotReady;
	}
	switch (method) {
	case mSetMetadata: {
		const AGXAbiMetadata * m = (const AGXAbiMetadata *)in;

		if (m->reserved != 0 || m->bytes > 64) {
			r = kIOReturnBadArgument;
		} else if ((bo = find(m->handle)) == NULL) {
			r = kIOReturnBadArgument;
		} else {
			memcpy(bo->meta, m->text, m->bytes);
			bo->meta_bytes = m->bytes;
		}
		break;
	}
	case mGetMetadata: {
		const AGXAbiMetadata * m = (const AGXAbiMetadata *)in;
		AGXAbiMetadata reply;

		if (m->reserved != 0 || m->bytes > 64 || (bo = find(m->handle)) == NULL || m->bytes < bo->meta_bytes) {
			r = kIOReturnBadArgument;
		} else {
			bzero(&reply, sizeof(reply));
			reply.handle = bo->handle;
			reply.bytes = bo->meta_bytes;
			memcpy(reply.text, bo->meta, bo->meta_bytes);
			memcpy(out, &reply, sizeof(reply));
		}
		break;
	}
	case mSetPriority: {
		const AGXAbiPriority * p = (const AGXAbiPriority *)in;

		fg_ = (int32_t)p->foreground;
		bg_ = (int32_t)p->background;
		break;
	}
	case mCreateQueue: {
		uint32_t q = 1;

		if (((const AGXAbiU64 *)in)->value != 0) {
			r = kIOReturnBadArgument;
			break;
		}
		while (q < kAGXQueues && (queues_ & (1u << q))) {
			q++;
		}
		if (q == kAGXQueues) {
			r = kIOReturnNoResources;
		} else {
			queues_ |= 1u << q;
			qfence_[q] = 0;
			((AGXAbiU64 *)out)->value = q;
		}
		break;
	}
	case mCloseQueue: {
		uint64_t q = ((const AGXAbiU64 *)in)->value;

		if (q == 0 || q >= kAGXQueues || !(queues_ & (1u << q))) {
			r = kIOReturnBadArgument;
		} else if (qfence_[q] != 0 && !gpu_->done(qfence_[q])) {
			r = kIOReturnBusy;      /* (a queue is drained by its caller first: NativeAdrenoUserClient.cpp:739-741) */
		} else {
			queues_ &= ~(1u << q);
		}
		break;
	}
	case mBoMap: {
		const AGXAbiBoMap * m = (const AGXAbiBoMap *)in;
		uint32_t chip, pages;
		uint64_t base, trap, start, size, end, * pa;
		bool ro;
		uint8_t kclean = 0;     /* KFIX */

		if (!(m->permissions & 1) || (m->permissions & ~3u) || m->writeback > 1 || (m->shareability != 2 &&
		    m->shareability != 3) || m->reserved != 0 || (m->iova & 4095)) {
			r = kIOReturnBadArgument;
			break;
		}
		if ((bo = find(m->handle)) == NULL) {
			r = kIOReturnBadArgument;
			break;
		}
		if (bo->iova != 0) {
			r = kIOReturnBusy;
			break;
		}
		/*
		 * kit2 g-gpu (Adreno740 2962e289's class, MIT: a failed map on a connection without an address space read through
		 * the null space and panicked): a connection here has a space from mount() until stop() (stopped_, refused above
		 * this switch); the GPU half re-checks the space under its own lock (hakios_iceland_gpu.c space_map / unmap /
		 * submit_ex) and the hang restart keeps every space. This answers "not ready" if one is ever missing anyway.
		 */
		if (space_ == ~0u) {
			r = kIOReturnNotReady;
			break;
		}
		gpu_->facts(&chip, &base, &trap, &start, &size);
		end = m->iova + bo->bytes;
		if (m->iova < start || end < m->iova || end > start + size) {
			r = kIOReturnBadArgument;
			break;
		}
		for (uint32_t i = 0; i < cap_ && r == kIOReturnSuccess; i++) {
			if (bos_[i].handle != 0 && bos_[i].iova != 0 && m->iova < bos_[i].iova + bos_[i].bytes && bos_[i].iova < end) {
				r = kIOReturnBadArgument;       /* (the client's addresses must not overlap: one PTE each) */
			}
		}
		if (r != kIOReturnSuccess) {
			break;
		}
		pages = (uint32_t)(bo->bytes / 4096);
		pa = IONewData(uint64_t, pages);
		if (pa == NULL) {
			r = kIOReturnNoMemory;
			break;
		}
		for (uint32_t i = 0; i < pages && r == kIOReturnSuccess; i++) {
			IOByteCount got = 0;

			pa[i] = bo->memory->getPhysicalSegment(bo->from + 4096ull * i, &got, kIOMemoryMapperNone);
			if (pa[i] == 0 || (pa[i] & 4095) || (pa[i] >> 36) != 0) {
				r = kIOReturnNoResources;       /* (outside the SMMU's 36-bit output) */
			} else if (agx_nolock()) {
				/* KIT3 G6: the rest of this contiguous run filled from the one lookup (elden 66da4ff's one-pass walk) */
				for (uint64_t at = 4096; at + 4096 <= got && i + 1 < pages; at += 4096) {
					if (((pa[i] + 4096) >> 36) != 0) {
						break;          /* (the next page alone answers it: the check above) */
					}
					pa[i + 1] = pa[i] + 4096;
					i++;
				}
			}
		}
		/* Read-only: what the caller asked, or what an import could only pin for reading. Write-back and shareability are
		 * checked, not used: every page is the kit's normal non-cacheable PTE (NativeAdrenoUserClient.cpp:329-338). */
		ro = !(m->permissions & 2) || bo->read_only;
		{
			/*
			 * CHX (G2): write-back inner-shareable PTEs for an IO-coherent owned BO, and (iceagx_rosnoop=1, the probe passed)
			 * for an import the GPU only reads whose every page is ordinary write-back RAM (pmap_cache_attributes: the
			 * default; a write-combined or device page keeps the non-cacheable PTE), caihong padGpuSnoopsReadImport's rule
			 */
			bool cached = false;
			bool allCpuNc = false;
			uint32_t firstWimg = 0;

			if (r == kIOReturnSuccess && gpu_ == &agx_a840) {
				if (!bo->imported) {
					cached = bo->cc;
				} else {
					bool allWb = true;
					ppnum_t prevPn = 0;
					uint32_t prevWimg = 0;
					bool havePrev = false;

					allCpuNc = true;
					for (uint32_t i = 0; i < pages && (allWb || allCpuNc); i++) {
						const ppnum_t pn = (ppnum_t)atop_64(pa[i]);
						const uint32_t wimg = (havePrev && pn == prevPn)
						    ? prevWimg
						    : (pmap_cache_attributes(pn) & VM_WIMG_MASK);

						prevPn = pn;
						prevWimg = wimg;
						havePrev = true;
						if (i == 0) {
							firstWimg = wimg;
						}
#ifdef VM_WIMG_INNERWBACK
						if (wimg != VM_WIMG_DEFAULT && wimg != VM_WIMG_INNERWBACK) {
#else
						if (wimg != VM_WIMG_DEFAULT) {
#endif
							allWb = false;
						}
						bool isCpuNc = (wimg == VM_WIMG_WCOMB || wimg == VM_WIMG_IO);
#ifdef VM_WIMG_RT
						if (!isCpuNc && __atomic_load_n(&gAgxRtNc, __ATOMIC_RELAXED) != 0u) {
							/* VM_WIMG_RT (0x17 or 0x16) includes VM_MEM_NOT_CACHEABLE (memory_types.h:43-47):
							 * 100% CPU non-cacheable, used by macOS 27 CAMetalLayer drawables. */
							if (wimg == VM_WIMG_RT
#ifdef VM_MEM_RT
							    || wimg == (VM_WIMG_WCOMB | VM_MEM_RT)
							    || wimg == (VM_WIMG_IO | VM_MEM_RT)
#endif
							    ) {
								isCpuNc = true;
							}
						}
#endif
						if (!isCpuNc) {
							allCpuNc = false;
						}
					}
					if (!ro && (agx_cc_now() & 4) != 0 && allWb) {
						/*
						 * KIT3 G3 (iceagx_rwsnoop=1, the probe passed): a GPU-writable import of write-back RAM, the same page rule
						 * (yzddmr6 8e45c11 piano-gpu-cohtest level 2; sheng 9a69dc2d GpuPowerProbe.cpp:1154)
						 */
						static volatile UInt32 agx_rw_counts[2];        /* writable imports snooped, their pages */

						cached = true;
						UInt32 n = (UInt32)OSIncrementAtomic((volatile SInt32 *)&agx_rw_counts[0]);

						OSAddAtomic((SInt32)pages, (volatile SInt32 *)&agx_rw_counts[1]);
						if (n < 4 || (n & (n - 1)) == 0) {
							IOLog("agx: %s: writable import %u (%u pages) snooped: write-back inner-shareable PTEs; %u pages "
							    "so far (iceagx_rwsnoop=1)\n", name_, (unsigned)n + 1, pages, (unsigned)agx_rw_counts[1]);
						}
					} else if (ro && (agx_cc_now() & 2) != 0 && allWb) {
						cached = true;
						UInt32 n = (UInt32)OSIncrementAtomic((volatile SInt32 *)&agx_cc_counts[1]);

						OSAddAtomic((SInt32)pages, (volatile SInt32 *)&agx_cc_counts[2]);
						if (n < 4 || (n & (n - 1)) == 0) {
							IOLog("agx: %s: read-only import %u (%u pages) snooped: write-back inner-shareable PTEs; %u pages "
							    "so far (iceagx_rosnoop=1)\n", name_, (unsigned)n + 1, pages, (unsigned)agx_cc_counts[2]);
						}
					} else if (allCpuNc) {
						/*
						 * Display scanout IOSurfaces are allocated VM_WIMG_WCOMB (CPU non-cacheable):
						 * GPU keeps non-cacheable PTEs to match CPU, and CPU has zero cache lines to clean/invalidate.
						 */
						static volatile UInt32 agx_nc_counts[2];
						UInt32 n = (UInt32)OSIncrementAtomic((volatile SInt32 *)&agx_nc_counts[0]);

						OSAddAtomic((SInt32)pages, (volatile SInt32 *)&agx_nc_counts[1]);
						if (n < 8 || (n & (n - 1)) == 0) {
							IOLog("agx: %s: non-cacheable import %u (%u pages, wimg=0x%x): GPU NC PTEs, zero dc civac; %u pages so far\n",
							    name_, (unsigned)n + 1, pages, firstWimg, (unsigned)agx_nc_counts[1]);
						}
					} else if (opd2515_gpu_say_nth((uint32_t)OSIncrementAtomic((volatile SInt32 *)&agx_cc_counts[3]) + 1)) {
						IOLog("agx: %s: mixed/other import (%u pages, firstWimg=0x%x, ro=%d): falling back to dc civac\n",
						    name_, pages, firstWimg, ro ? 1 : 0);
					}
				}
			}
			if (r == kIOReturnSuccess && bo->imported && !cached && !allCpuNc && impclean_) {
				/* KFIX: before the GPU can see it, once (piano NativeAdrenoVm.cpp:510-518); then before each submission */
				kclean = ro ? 1 : 2;
				__asm__ volatile ("dsb sy" ::: "memory");
				(void)agx_import_clean(bo->memory, bo->from, bo->bytes, kclean == 2);
				__asm__ volatile ("dsb sy" ::: "memory");
			} else if (r == kIOReturnSuccess && bo->imported && allCpuNc) {
				__asm__ volatile ("dsb sy" ::: "memory");
			}
			if (r == kIOReturnSuccess && (cached ? opd2515_gpu_agx_map_cc(space_, m->iova, pa, pages, ro, true) :
			    gpu_->map(space_, m->iova, pa, pages, ro)) != 0) {
				r = gpu_->up() ? kIOReturnNoResources : kIOReturnNotReady;
			}
			bo->snooped = bo->imported && (cached || allCpuNc);   /* KFP: snooped WB or already CPU-NC: zero dc civac */
		}
		IODeleteData(pa, uint64_t, pages);
		if (r == kIOReturnSuccess) {
			bo->iova = m->iova;
			bo->ktag = 0;                   /* KFP: nothing cleaned at this mapping yet */
			bo->klo = bo->khi = 0;
			bo->clean = kclean;             /* KFIX */
			if (impinval_ && bo->imported && !bo->snooped && !ro) {
				invEnlist(bo);          /* KINV: the GPU may write it through a non-cacheable PTE */
			}
			((AGXAbiU64 *)out)->value = m->iova;
		}
		break;
	}
	case mBoFree: {
		if ((bo = find(((const AGXAbiHandle *)in)->handle)) == NULL) {
			r = kIOReturnBadArgument;
		} else if (bo->leases != 0) {
			r = kIOReturnBusy;              /* (a CPU view still leased: NativeAdrenoUserClient.cpp:359) */
		} else if (bo->iova != 0 && bo->fence != 0 && !gpu_->done(bo->fence)) {
			r = kIOReturnBusy;              /* (later: the GPU may still read it; piano gpu-userspace.md:185) */
		} else {
			if (bo->ilisted && bo->iova != 0 && !stopped_ && bo->memory != NULL) {
				/* KINV: a writable import's lines once more before it leaves the GPU (A740 NativeAdrenoVm.cpp:448-455) */
				const uint64_t began = mach_absolute_time();
				const uint64_t pages = agx_import_clean(bo->memory, bo->from, bo->bytes, true);

				invNote(pages, mach_absolute_time() - began, 0);
			}
			if (bo->iova != 0 && !stopped_ && gpu_->unmap(space_, bo->iova, bo->bytes) != 0) {
				if (gpu_->up() && opd2515_gpu_tlbkeep()) {
					/*
					 * PUD-G2 (pudding fc83e188), icegpu_tlbkeep=1: its PTEs are gone but the TLB did not say it had
					 * forgotten them; a second free would find no PTE, sync nothing and give the pages back. So the
					 * buffer leaves the table now and its pages stay the GPU's (leaked on purpose, wired).
					 */
					IOLog("agx: %s: BoFree %llu (%llu bytes at %#llx): the TLB sync did not finish: its pages are kept "
					    "(icegpu_tlbkeep)\n", name_, bo->handle, bo->bytes, bo->iova);
					bzero(bo, sizeof(*bo));
					count_--;
					break;
				}
				r = gpu_->up() ? kIOReturnIOError : kIOReturnNotReady;
				break;
			}
			freed = bo->memory;
			freedView = bo->view;
			freedHold = bo->hold;
			freedBytes = bo->bytes;
			freedOwned = !bo->imported;
			freedCc = bo->cc;
			bzero(bo, sizeof(*bo));
			count_--;
		}
		break;
	}
	case mBoCpuMap: {
		if ((bo = find(((const AGXAbiHandle *)in)->handle)) == NULL) {
			r = kIOReturnBadArgument;
		} else if (bo->imported) {
			r = kIOReturnUnsupported;       /* (an import is the caller's own mapping: NativeAdrenoUserClient.cpp:700-701) */
		} else if (bo->leases == 0xffffffffu) {
			r = kIOReturnNoResources;
		} else {
			if (bo->view == NULL && agx_wc_explicit()) {
				bo->view = AGXBoView::make(bo->memory, round_page_64(bo->bytes), bo->cc, !bo->imported, &bo->hold);
			} else if (bo->view == NULL) {
				bo->memory->retain();   /* iceagx_wc=0: g6b-1's view, the buffer's own descriptor (a reference of its own) */
				bo->view = bo->memory;
				bo->hold = NULL;
			}
			if (bo->view == NULL) {
				r = kIOReturnNoMemory;
			} else {
				AGXAbiCpuMapReply reply = { (uint32_t)(bo - bos_) + 1, 0, bo->bytes };

				agx_bo_view_event(bo);          /* render1 */
				bo->leases++;
				memcpy(out, &reply, sizeof(reply));
			}
		}
		break;
	}
	case mBoCpuUnmap: {
		const AGXAbiCpuUnmap * u = (const AGXAbiCpuUnmap *)in;

		if (u->reserved != 0 || (bo = find(u->handle)) == NULL || u->token != (uint32_t)(bo - bos_) + 1) {
			r = kIOReturnBadArgument;
		} else if (bo->leases == 0) {
			r = kIOReturnBusy;
		} else if (--bo->leases == 0 && bo->view != NULL) {
			drop = bo->view;                /* the last lease takes the views down (NativeAdrenoPublish.cpp:966-977) */
			drop->retain();
			agx_bo_view_event(bo);          /* render1: the reap that follows resets the pages */
		}
		break;
	}
	case mSubmit: {
		const AGXAbiSubmit * wire = (const AGXAbiSubmit *)in;
		AGXSubmitView plain;
		const AGXSubmitView * s = view;
		uint32_t fence = 0;
		int k;

		if (s == NULL) {
			/* method 5's record (KFP: methods 19 and 21 come with their view, AGXDeviceUserClient::manifest) */
			bzero(&plain, sizeof(plain));
			plain.buffer_count = wire->buffer_count;
			plain.reserved = wire->reserved;
			plain.queue = wire->queue;
			plain.wait_fence = wire->wait_fence;
			plain.wait_timeout_ns = wire->wait_timeout_ns;
			plain.buffers = wire->buffers;
			s = &plain;
		}

		if (s->buffer_count == 0 || s->buffer_count > kAGXMaxBuffers || s->reserved != 0 || s->queue >= kAGXQueues ||
		    !(queues_ & (1u << s->queue))) {
			r = kIOReturnBadArgument;
			break;
		}
		if (s->wait_fence != 0) {
			uint32_t wf = (uint32_t)s->wait_fence;

			if (s->wait_fence > 0xffffffffull || last_ == 0 || (int32_t)(wf - last_) > 0) {
				r = kIOReturnBadArgument;
				break;
			}
			if (!gpu_->done(wf)) {
				uint32_t ms = s->wait_timeout_ns == 0 ? 0 : s->wait_timeout_ns >= 0xffffffffull * 1000000 ? 0xffffffffu :
				    (uint32_t)((s->wait_timeout_ns + 999999) / 1000000);

				IOLockUnlock(lock_);
				{
					const uint64_t began = mach_absolute_time();

					k = gpu_->wait(wf, ms);
					noteWait(mach_absolute_time() - began);         /* render1 */
				}
				IOLockLock(lock_);
				if (closed_ || stopped_) {
					r = kIOReturnNotReady;
					break;
				}
				if (k != 0) {
					r = gpu_->up() ? kIOReturnTimeout : kIOReturnNotReady;
					break;
				}
			}
		}
		for (uint32_t i = 0; i < s->buffer_count && r == kIOReturnSuccess; i++) {
			const AGXAbiSubmitBuffer * b = &s->buffers[i];

			bo = find(b->handle);
			if (bo == NULL || bo->iova == 0 || b->bytes == 0 || (b->bytes & 3) || b->bytes / 4 > 0xfffff ||
			    b->iova < bo->iova || b->iova + b->bytes < b->iova || b->iova + b->bytes > bo->iova + bo->bytes) {
				r = kIOReturnBadArgument;
			} else {
				ib_[i] = b->iova;
				dw_[i] = (uint32_t)(b->bytes / 4);
			}
		}
		if (r != kIOReturnSuccess) {
			break;
		}
		{
			/* every owned buffer in the space write-combined again where a view took the attribute away (c0e3199
			 * NativeAdrenoSubmit.cpp:127-131 over NativeAdrenoVm.cpp:374-381) */
			static volatile SInt32 told;
			uint32_t reset = 0, bos = 0, views = 0, unviewed = 0;
			unsigned int had = 0;
			uint64_t began = mach_absolute_time(), pages = 0;
			/*
			 * render1, iceagx_wcscan=1 (default 0: every owned buffer, as above): only the buffers with a CPU view are
			 * walked. Only a view's pager sets a page's attribute (AGXBo's comment; bo->view stays set from the first
			 * BoCpuMap to the free), and every "write-combined again" line of the gains runs counted the BOs found back
			 * as all with a CPU view; the walk costs one pmap call a page of EVERY owned buffer each submission (gains2 g3:
			 * WindowServer 11977507 us over 2619 submissions, ~4.6 ms each, under lock_). Every 64th submission (and the
			 * first) still walks them all, as an audit: a page found back in a buffer WITHOUT a view is put right and
			 * counted ("audit" lines, first 8; the icerender rows' "missed"), so the switch shows its own safety.
			 */
			/*
			 * render1, iceagx_wcscan=2: per-buffer state (the r1 tablet run: every WindowServer buffer has a view, so
			 * mode 1 still walked 71297 pages, ~5.4 ms, a submission). A buffer is walked only while it is not known
			 * clean (agx_bo_view_event above); a walk that finds nothing counts as quiet once 250 ms have passed since
			 * the event, and two quiet walks make it clean. The audit walks every owned buffer at every 64th
			 * submission and at least once a second; pages found back in a buffer held clean (or, in mode 1, without
			 * a view) are put right, counted as "missed" and said (first 8), and the buffer goes back to being walked.
			 */
			const uint64_t now0 = began;
			uint64_t quiet_abs = 0, second_abs = 0;
			nanoseconds_to_absolutetime(250000000ull, &quiet_abs);
			nanoseconds_to_absolutetime(1000000000ull, &second_abs);
			const bool audit = wcscan_ != 0 && ((submits_ & 63) == 0 || now0 - lastAudit_ >= second_abs);
			const bool filtered = wcscan_ != 0 && !audit;

			for (uint32_t i = 0; i < cap_ && agx_wc_explicit(); i++) {
				AGXBo * b = &bos_[i];

				if (b->handle != 0 && b->iova != 0 && !b->imported && !b->cc) {    /* (CHX: a coherent BO is never WC) */
					if (filtered && (wcscan_ == 1 ? b->view == NULL : b->wc_clean)) {
						continue;
					}
					const bool held_clean = wcscan_ == 1 ? b->view == NULL : b->wc_clean;
					uint64_t span = round_page_64(b->bytes);
					uint32_t n = agx_bo_attr(b->memory, span, VM_WIMG_WCOMB, true, &had);

					pages += span / PAGE_SIZE;
					reset += n;
					bos += n != 0;
					views += n != 0 && b->view != NULL;
					unviewed += held_clean ? n : 0;
					if (wcscan_ == 2) {
						if (n != 0) {
							agx_bo_view_event(b);
						} else if (!b->wc_clean && now0 - b->wc_event >= quiet_abs && ++b->wc_quiet >= 2) {
							b->wc_clean = true;
						}
					}
				}
			}
			if (audit) {
				lastAudit_ = now0;
			}
			{
				const uint64_t took = mach_absolute_time() - began;

				look_ += took;
				lookMax_ = took > lookMax_ ? took : lookMax_;
				pagesWin_ += pages;
			}
			if (audit) {
				audits_++;
				if (unviewed != 0) {
					missed_ += unviewed;
					if (missedSaid_++ < 8) {
						IOLog("agx: %s: iceagx_wcscan=%u audit %u: %u pages of BOs held %s were back at %#x (put right; "
						    "the filtered walk would not have seen them)\n", name_, wcscan_, audits_, unviewed,
						    wcscan_ == 1 ? "without a view" : "clean", had);
					}
				}
			}
			if (reset != 0 && OSIncrementAtomic(&told) < 8) {
				IOLog("agx: %s: %u pages of %u BOs (%u with a CPU view) were back at attribute %#x: write-combined again\n",
				    name_, reset, bos, views, had);
			}
		}
		if (view != NULL) {
			mSubs_++;
			if (s->scoped && s->acc_count != 0) {
				scopedClean(s);         /* KFP: the manifest's ranges, before the GPU reads or writes them */
			}
		}
		if (impinval_) {
			/* KINV: the completions found since the last walk (A740 retireCompleted at every submission); with KFIX's clean
			 * on, its walk below cleans and invalidates the same imports at once, so none of their own */
			invRetire(impclean_);
		}
		if (impclean_) {
			/* KFIX: every import of this connection the GPU sees non-cacheable, its lines to memory before the ring
			 * (piano NativeAdrenoVm.cpp:782-796 from NativeAdrenoSubmit.cpp:225-226; agx_import_clean above) */
			const uint64_t began = mach_absolute_time();
			uint64_t pages = 0, took, ns = 0;
			uint32_t n = 0;

			__asm__ volatile ("dsb sy" ::: "memory");
			for (uint32_t i = 0; i < cap_; i++) {
				AGXBo * b = &bos_[i];

				if (b->handle != 0 && b->iova != 0 && b->imported && b->clean != 0) {
					pages += agx_import_clean(b->memory, b->from, b->bytes, b->clean == 2);
					n++;
				}
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			if (n != 0) {
				took = mach_absolute_time() - began;
				cleanSubs_++;
				cleanPages_ += pages;
				cleanAbs_ += took;
				cleanMax_ = took > cleanMax_ ? took : cleanMax_;
				/* the cost, at a low rate: the 1st, 4th, 16th, 64th, 256th, 1024th cleaning submission, then every 4096th */
				if ((cleanSubs_ <= 1024 && (cleanSubs_ & (cleanSubs_ - 1)) == 0 && (__builtin_ctz(cleanSubs_) & 1) == 0) ||
				    (cleanSubs_ & 4095) == 0) {
					uint64_t mean = 0, max = 0;

					absolutetime_to_nanoseconds(took, &ns);
					absolutetime_to_nanoseconds(cleanAbs_ / cleanSubs_, &mean);
					absolutetime_to_nanoseconds(cleanMax_, &max);
					IOLog("agx: %s: imports cleaned before submission %u (iceagx_impclean=1): %u imports, %llu pages in %llu us; "
					    "%u submissions so far: %llu pages, mean %llu us, longest %llu us\n", name_, submits_ + 1, n, pages,
					    ns / 1000, cleanSubs_, cleanPages_, mean / 1000, max / 1000);
				}
			}
		}
		k = gpu_->submit(space_, ib_, dw_, s->buffer_count, &fence);
		if (k != 0) {
			/* -2: the ring stays full, Turnip waits for its oldest fence and tries again (kmd patch :1578-1608) */
			r = k == -2 ? kIOReturnBusy : gpu_->up() ? kIOReturnIOError : kIOReturnNotReady;
			break;
		}
		last_ = fence;
		if (impinval_ && invN_ != 0) {
			/* KINV: its completion walks the list (the ring full: the oldest goes, a later fence's walk covers it) */
			if (ipN_ == kInvPend) {
				ipHead_ = (ipHead_ + 1) % kInvPend;
				ipN_--;
			}
			ipend_[(ipHead_ + ipN_) % kInvPend] = fence;
			ipN_++;
		}
		submits_++;
		ibs_ += s->buffer_count;
		qfence_[s->queue] = fence;
		for (uint32_t i = 0; i < s->buffer_count; i++) {
			if ((bo = find(s->buffers[i].handle)) != NULL) {
				bo->fence = fence;
			}
		}
		((AGXAbiU64 *)out)->value = fence;
		break;
	}
	default:
		r = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(lock_);
	if (drop != NULL) {
		dropViews(drop);
		drop->release();
	}
	if (freed != NULL) {
		(void)releaseBo(freed, freedView, freedHold, freedBytes, freedOwned, freedCc);
	}
	return r;
}

/*
 * KFP (6 Dec): methods 19 (SubmitManifest), 20 (GetSurfaceGen) and 21 (SubmitManifestFlex), NativeMetal's numbers, with
 * agx-kfp (built in =1). A manifest names the imported buffers a submission touches (handle, 4 KiB page range, read / write, a
 * CPU-write tag); the checks and the wire are sheng's (Adreno740 a8a41de NativeAdrenoUserClient.cpp submitManifest; PR #33
 * 2e63cfe :491-535 submitManifestFlex, the same wire caihong 53670d2 serves and NativeMetal b17c4b7 sends: lib.rs
 * submit_ibs_with_manifest tries 21, then 19, then 5). The IBs then go the way of method 5 (live's mSubmit), with the
 * manifest's ranges cleaned first (scopedClean). Method 20 answers generation 0, "not tracked" (sheng's answer for a
 * surface it has no write record of; no caller in NativeMetal b17c4b7).
 * Method 21 was left out on 4 Dec (nmprep PREP-PLAN.md D5: wait for PR #33 to merge). It has not merged, but the wire is
 * fixed in both shipped readers above, and a NativeMetal submission with more than method 19's 40 accesses otherwise
 * goes without a manifest; served.
 */
IOReturn
AGXDeviceUserClient::manifest(uint32_t method, const void * in, uint32_t inSize, void * out, uint32_t * outSize)
{
	AGXSubmitView v;
	uint32_t flags;
	IOReturn r;

	if (in == NULL || out == NULL || *outSize != sizeof(AGXAbiU64)) {
		return kIOReturnBadArgument;
	}
	if (method == mGetSurfaceGen) {
		if (inSize != sizeof(AGXAbiHandle)) {
			return kIOReturnBadArgument;
		}
		if (closed_ || stopped_) {
			return kIOReturnNotReady;
		}
		((AGXAbiU64 *)out)->value = 0;
		return kIOReturnSuccess;
	}
	bzero(&v, sizeof(v));
	if (method == mSubmitManifest) {
		const AGXAbiSubmit * s = (const AGXAbiSubmit *)in;
		const uint8_t * tail = (const uint8_t *)in + sizeof(AGXAbiSubmit);
		uint32_t head[2];

		if (inSize != kAGXManifestBytes) {
			return kIOReturnBadArgument;
		}
		memcpy(head, tail, sizeof(head));       /* manifest_flags, access_count (then manifest_seq) */
		flags = head[0];
		v.acc_count = head[1];
		v.acc_stride = (flags & kAGXManifestCpuTags) ? 24 : 16;
		if (v.acc_count > ((flags & kAGXManifestCpuTags) ? 40u : 60u) || (flags & ~(uint32_t)kAGXManifestKnown) != 0) {
			return kIOReturnBadArgument;
		}
		v.buffer_count = s->buffer_count;
		v.reserved = s->reserved;
		v.queue = s->queue;
		v.wait_fence = s->wait_fence;
		v.wait_timeout_ns = s->wait_timeout_ns;
		v.buffers = s->buffers;
		v.acc = tail + 16;
	} else {
		const AGXAbiFlexHdr * h = (const AGXAbiFlexHdr *)in;

		if (inSize < sizeof(*h) || inSize > kAGXManifestBytes) {
			return kIOReturnBadArgument;
		}
		flags = h->manifest_flags;
		if (h->buffer_count == 0 || h->buffer_count > kAGXFlexBuffers || h->access_count > kAGXFlexAccesses ||
		    h->buffer_count + h->access_count > kAGXFlexEntries || h->reserved != 0 ||
		    (flags & ~(uint32_t)kAGXManifestKnown) != 0 || inSize != sizeof(*h) + 24 * (h->buffer_count + h->access_count)) {
			return kIOReturnBadArgument;
		}
		v.buffer_count = h->buffer_count;
		v.queue = h->queue;
		v.wait_fence = h->wait_fence;
		v.wait_timeout_ns = h->wait_timeout_ns;
		v.buffers = (const AGXAbiSubmitBuffer *)(h + 1);
		v.acc = (const uint8_t *)(h + 1) + 24 * h->buffer_count;
		v.acc_count = h->access_count;
		v.acc_stride = 24;
	}
	v.tags = (flags & kAGXManifestCpuTags) != 0;
	v.scoped = (flags & (kAGXManifestHas | kAGXManifestComplete)) == (kAGXManifestHas | kAGXManifestComplete) &&
	    (flags >> 8 & 0xff) == 0;
	r = live(mSubmit, in, out, &v);
	if (r == kIOReturnSuccess) {
		*outSize = sizeof(AGXAbiU64);
		if (!(refused_ & (1u << 30))) {
			/* once a connection: which method its client chose (bit 30, as above) */
			refused_ |= 1u << 30;
			IOLog("agx: %s: first manifest submission: method %u, %u IB(s), %u range(s), flags %#x%s (agx-kfp)\n", name_,
			    method, v.buffer_count, v.acc_count, flags, v.scoped ? "" : ": not complete, nothing cleaned");
		}
	}
	return r;
}

/*
 * KFP: a complete manifest's ranges made the GPU's to read or write (under lock_, before the submission is queued).
 * sheng's rule (Adreno740 a8a41de NativeAdrenoVm.cpp:706-790 publishMappedScoped), on our buffers: an owned buffer needs
 * nothing here (write-combined, or IO-coherent); an import whose GPU PTEs are write-back (iceagx_rosnoop / rwsnoop) is
 * read through the CPU's lines; any other import has non-cacheable GPU PTEs over the client's cached pages, so the named
 * range is cleaned (the GPU reads) or cleaned and invalidated (it writes) -- unless its tag is the one the range was last
 * cleaned at: the client's promise that no CPU wrote it since (the IOSurface's seed and NativeMetal's own write count).
 * An untagged range (tag 0) is NativeMetal's own cleaning's (a non-IOSurface import: metal-plan/src/sync.rs:70-98 cleans it
 * in the client before the call), left alone as before this change; agx-kfp=5 cleans those here too, sheng's "tag 0
 * always cleans". An entry that names no mapped buffer of the connection or runs past it is counted and ignored (sheng
 * then falls back to cleaning every mapping; before this change nothing was cleaned, so ignoring loses nothing).
 */
void
AGXDeviceUserClient::scopedClean(const AGXSubmitView * s)
{
	for (uint32_t i = 0; i < s->acc_count; i++) {
		AGXAbiAccess a;
		AGXBo * bo;
		uint32_t pages, acc;
		uint64_t lo, len, tag;

		bzero(&a, sizeof(a));
		memcpy(&a, s->acc + (size_t)i * s->acc_stride, s->acc_stride);
		pages = a.pages_and_flags & 0x3fffffffu;
		acc = a.pages_and_flags >> 30;
		tag = s->tags ? a.cpu_tag : 0;
		lo = (uint64_t)a.offset_pages << 12;
		len = (uint64_t)pages << 12;
		mEntries_++;
		bo = find(a.handle);
		if (bo == NULL || bo->iova == 0 || bo->memory == NULL || pages == 0 || acc == 0 || lo > bo->bytes ||
		    len > bo->bytes - lo) {
			mBad_++;
			continue;
		}
		if (!bo->imported || bo->snooped) {
			continue;
		}
		if (tag == 0) {
			if ((kfp_ & 4) == 0) {
				mUntagged_++;
				continue;
			}
		} else if (tag == bo->ktag && a.offset_pages >= bo->klo && a.offset_pages + pages <= bo->khi &&
		    ((acc & 2) == 0 || bo->kinv)) {
			/* (a range the GPU writes is passed only if it was invalidated at this tag, not merely cleaned) */
			mSkips_++;
			continue;
		}
		agx_clean_range(bo->memory, bo->from + lo, len, (acc & 2) != 0);
		mCleanKb_ += len >> 10;
		/* what is now known clean, as sheng keeps it (NativeAdrenoVm.cpp:771-781): one range a buffer, never a gap claimed */
		if (tag == 0) {
			bo->ktag = 0;
			bo->klo = bo->khi = 0;
		} else if (tag != bo->ktag || a.offset_pages > bo->khi || a.offset_pages + pages < bo->klo ||
		    ((acc & 2) != 0 && !bo->kinv)) {
			/* another tag, a range apart, or the first write into a range only cleaned so far: this range alone */
			bo->ktag = tag;
			bo->klo = a.offset_pages;
			bo->khi = a.offset_pages + pages;
			bo->kinv = (acc & 2) != 0;
		} else {
			bo->kinv = bo->kinv && (acc & 2) != 0;
			bo->klo = a.offset_pages < bo->klo ? a.offset_pages : bo->klo;
			bo->khi = a.offset_pages + pages > bo->khi ? a.offset_pages + pages : bo->khi;
		}
	}
}

IOReturn
AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * arguments, IOExternalMethodDispatch * dispatch,
    OSObject * target, void * reference)
{
#pragma unused(dispatch, target, reference)
	const uint32_t * header;
	uint32_t outSize;
	IOReturn r;

	if (arguments == NULL || arguments->structureInputDescriptor != NULL || arguments->structureOutputDescriptor != NULL) {
		return kIOReturnBadArgument;    /* (every v2 record is inline: the largest, Submit's, is 3104 bytes) */
	}
	outSize = arguments->structureOutputSize;
	header = (const uint32_t *)arguments->structureInput;
	if (header != NULL && arguments->structureInputSize >= 8 && header[0] == kAGXTunnelMagic) {
		if (header[1] == kAGXTunnelProbe) {
			return kIOReturnSuccess;
		}
		r = run(header[1], (const uint8_t *)arguments->structureInput + 8, arguments->structureInputSize - 8,
		    arguments->structureOutput, &outSize);
	} else {
		r = run(selector, arguments->structureInput, arguments->structureInputSize, arguments->structureOutput, &outSize);
	}
	if (r == kIOReturnSuccess) {
		arguments->structureOutputSize = outSize;
	}
	return r;
}

/*
 * Progress markers (g6b-2): an open of type 0x4147xxxx, xxxx nonzero, is not a connection but one step of a process's
 * progress, refused as Adreno740 refuses it (a8fa18f NativeAdrenoPublish.cpp:1103-1151), so that a process the sandbox
 * admits to no selector or mapping, or that crashes, still leaves a trace. Adreno740 keeps them in its board's memory; here
 * they become kernel log lines:
 *   xxxx < 0x7000, or 0x7100..0x7ffd    "agx: <process> mark 0x<xxxx>" (1: the process starts)
 *   0x7fff (0x7ffe), then 0x70cc ...     one text line of characters cc: "agx: <process> text (report): <line>"
 *   0xc000 + r, then 0x8000..0xbfff      row r, two 7-bit characters a marker: "agx: <process> row <r>: <line>"
 * A pending line is written out when another starts, at a numeric marker, or at 63 characters. At most 32 lines a second
 * (those over it counted, and the count written once the second is over); not counted among the 24 opens logged.
 * Text and report lines are a client's results, so they are always written (and counted in the second's lines): on
 * ladder-1 the probe daemon's 32 test markers filled the second, its Turnip phase ended inside it, and its "T s.. r.."
 * line and the count were both lost (no marker came after to write the count).
 */
static IOLock * agx_marks_lock;
static struct {
	char proc[20];
	char line[64];
	uint32_t length;
	int kind;                       /* 0 none, 1 text, 2 report, 3 row */
	uint32_t row;
	uint64_t window;                /* the second (mach_absolute_time) the counts below are for */
	uint32_t lines, dropped;
} agx_marks;

static void
agx_mark_say(bool result, const char * fmt, ...) __printflike(2, 3);

static void
agx_mark_say(bool result, const char * fmt, ...)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	va_list ap;

	absolutetime_to_nanoseconds(now - agx_marks.window, &ns);
	if (agx_marks.window == 0 || ns >= 1000000000ull) {
		if (agx_marks.dropped != 0) {
			IOLog("agx: %u marker lines not logged (over 32 a second)\n", agx_marks.dropped);
		}
		agx_marks.window = now;
		agx_marks.lines = 0;
		agx_marks.dropped = 0;
	}
	if (agx_marks.lines >= 32 && !result) {
		agx_marks.dropped++;
		return;
	}
	agx_marks.lines++;
	va_start(ap, fmt);
	IOLogv(fmt, ap);
	va_end(ap);
}

static void
agx_mark_flush(void)
{
	if (agx_marks.length == 0) {
		/* (an empty line says nothing) */
	} else if (agx_marks.kind == 3) {
		agx_mark_say(false, "agx: %s row %u: %s\n", agx_marks.proc, agx_marks.row, agx_marks.line);
	} else if (agx_marks.kind != 0) {
		agx_mark_say(true, "agx: %s text%s: %s\n", agx_marks.proc, agx_marks.kind == 2 ? " (report)" : "", agx_marks.line);
	}
	agx_marks.kind = 0;
	agx_marks.length = 0;
	agx_marks.line[0] = 0;
}

static void
agx_mark_char(char c)
{
	agx_marks.line[agx_marks.length++] = c >= 0x20 && c < 0x7f ? c : '.';
	agx_marks.line[agx_marks.length] = 0;
	if (agx_marks.length >= sizeof(agx_marks.line) - 1) {
		int kind = agx_marks.kind;

		agx_mark_flush();
		agx_marks.kind = kind;          /* (the line goes on in the next) */
	}
}

static void
agx_mark(uint32_t value)
{
	char proc[20] = {};

	if (agx_marks_lock == NULL) {
		IOLock * lock = IOLockAlloc();

		if (!OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&agx_marks_lock)) {
			IOLockFree(lock);
		}
	}
	if (agx_marks_lock == NULL) {
		return;
	}
	proc_selfname(proc, sizeof(proc));
	IOLockLock(agx_marks_lock);
	if (agx_marks.kind != 0 && strncmp(agx_marks.proc, proc, sizeof(proc)) != 0) {
		agx_mark_flush();               /* (another process's line ends here) */
	}
	if (value >= 0xc000) {
		agx_mark_flush();
		agx_marks.kind = 3;
		agx_marks.row = value & 0x3f;
	} else if (value >= 0x8000) {
		if (agx_marks.kind == 3) {
			for (uint32_t c = (value >> 7) & 0x7f, i = 0; i < 2; i++, c = value & 0x7f) {
				if (c != 0) {
					agx_mark_char((char)c);
				}
			}
		}
	} else if (value == 0x7fff || value == 0x7ffe) {
		agx_mark_flush();
		agx_marks.kind = value == 0x7fff ? 1 : 2;
	} else if (value >= 0x7000 && value < 0x7100) {
		if (agx_marks.kind == 1 || agx_marks.kind == 2) {
			agx_mark_char((char)(value & 0xff));
		}
	} else {
		agx_mark_flush();
		agx_mark_say(false, "agx: %s mark %#x%s\n", proc, value, value == 1 ? " (start)" : "");
	}
	if (agx_marks.kind != 0) {
		strlcpy(agx_marks.proc, proc, sizeof(agx_marks.proc));
	}
	IOLockUnlock(agx_marks_lock);
}

/* is name one of list's comma-separated names (compared whole) */
static bool
agx_list_has(const char * list, const char * name)
{
	size_t n = strnlen(name, 64);

	for (const char * at = list; n != 0 && *at != '\0';) {
		const char * end = at;

		while (*end != '\0' && *end != ',') {
			end++;
		}
		if ((size_t)(end - at) == n && strncmp(at, name, n) == 0) {
			return true;
		}
		at = *end == ',' ? end + 1 : end;
	}
	return false;
}

/*
 * NMR (b) (5 Dec), agx-nmfb (built in =1; agx-nmfb=0 on a line: strikes are counted and logged, nothing is turned off):
 * the way back to AdrenoMetal when the render server cannot start on NativeMetal. Run wsnm1 is the case: WindowServer
 * aborted 14 times ("Metal failed to build render pipeline", 0.7 s apart) until the watchdog's panic at 514 s; an
 * installed system would do that at every boot.
 * Sheng's way first: UniXNU-sheng has one plug-in and no way back to another; what it has is the shape, the kernel sees
 * the failure, counts it and keeps the older path (package/LegacyDisplayProbe.cpp:293-295 at 2ba1857,
 * native_legacy_gpu_fallback_observed; BSD-2-Clause-Patent, the method only). Ours:
 *   told    the render server is given NativeMetal's names (agx_note_read / serializeProperties): its pid and the
 *           display's accepted swaps are kept
 *   strike  that process ends (bsd/kern/kern_exit.c exit_with_reason -> agx_nm_left) and the display accepted no swap
 *           since it was told; an end after a swap clears the count (a later crash is another fault, not this one)
 *   off     the second strike in a row: agx_nmv2() answers false for every process until the next boot, so the next
 *           WindowServer launchd starts reads the registry's names, AdrenoMetal's. Nothing is stored: each boot tries
 *           NativeMetal again.
 * Two strikes take about 2 s in wsnm1's pattern; the watchdog waits 120 s. 20 bytes of __bss (the strong kernel's __DATA
 * had 6871 bytes of slack at db6b4ece).
 */
struct agx_nmfb {
	volatile SInt32 pid;    /* the render server that was told NativeMetal's names; 0: none */
	uint32_t swaps;         /* the display's accepted swaps then */
	uint32_t strikes;       /* ends before a swap, in a row */
	uint32_t off;           /* 1: agx-nmv2 is off for this boot */
	uint32_t said;          /* the "armed" line is out */
};
enum { kAGXNmfbNone = 0, kAGXNmfbCleared, kAGXNmfbStrike, kAGXNmfbOff };

static struct agx_nmfb agx_nmfb_live;

static uint32_t agx_nm_one(void);     /* NMP2, below */

/*
 * KERN (7 Dec, owner: NativeMetal is THE route, no silent way back). With agx-nmone on (built in: the default) the
 * fallback is never armed: a render server that dies on NativeMetal before its first swap is logged loudly (each
 * strike, "agx: NM-ONLY: ... no fallback"), the routing stays NativeMetal and AdrenoMetal stays installed but unused.
 * agx-nmone=0 (the off word) restores the code before it, agx-nmfb=1 from the built-in list arming the fallback again.
 */
static bool
agx_nmfb_armed(void)
{
	uint32_t v = 0;         /* (default 0 here; built in =1) */

	return agx_nm_one() == 0 && PE_parse_boot_argn("agx-nmfb", &v, sizeof(v)) && v != 0;
}

static void
agx_nmfb_told(struct agx_nmfb * s, int pid, uint32_t swaps)
{
	if (pid != 0 && s->pid != pid) {
		s->swaps = swaps;
		s->pid = pid;
	}
}

static int
agx_nmfb_left(struct agx_nmfb * s, int pid, uint32_t swaps, bool armed)
{
	if (pid == 0 || s->pid != pid) {
		return kAGXNmfbNone;
	}
	s->pid = 0;
	if (swaps != s->swaps) {
		s->strikes = 0;
		return kAGXNmfbCleared;
	}
	s->strikes++;
	if (armed && s->strikes >= 2 && s->off == 0) {
		s->off = 1;
		return kAGXNmfbOff;
	}
	return kAGXNmfbStrike;
}

/* the same steps on a counter of its own (the kernel client's self-test calls it: QEMU has no render server that swaps) */
static bool
agx_nmfb_selftest(void)
{
	struct agx_nmfb t = {}, u = {};
	bool ok;

	agx_nmfb_told(&t, 100, 5);
	ok = agx_nmfb_left(&t, 99, 5, true) == kAGXNmfbNone && agx_nmfb_left(&t, 100, 5, true) == kAGXNmfbStrike && t.off == 0;
	agx_nmfb_told(&t, 101, 5);
	ok = ok && agx_nmfb_left(&t, 101, 6, true) == kAGXNmfbCleared && t.strikes == 0;
	agx_nmfb_told(&t, 102, 6);
	ok = ok && agx_nmfb_left(&t, 102, 6, true) == kAGXNmfbStrike && agx_nmfb_left(&t, 102, 6, true) == kAGXNmfbNone;
	agx_nmfb_told(&t, 103, 6);
	ok = ok && agx_nmfb_left(&t, 103, 6, true) == kAGXNmfbOff && t.off == 1 && t.strikes == 2;
	agx_nmfb_told(&u, 104, 0);
	ok = ok && agx_nmfb_left(&u, 104, 0, false) == kAGXNmfbStrike;
	agx_nmfb_told(&u, 105, 0);
	ok = ok && agx_nmfb_left(&u, 105, 0, false) == kAGXNmfbStrike && u.off == 0 && u.strikes == 2;
	return ok;
}

/* the render server is being told NativeMetal's names */
static void
agx_nm_told(void)
{
	struct agx_nmfb * s = &agx_nmfb_live;

	agx_nmfb_told(s, proc_selfpid(), native_gop_swaps_accepted());
	if (s->said == 0) {
		s->said = 1;
		if (agx_nm_one() != 0) {
			IOLog("agx: NM-ONLY (agx-nmone=1): %s is on NativeMetal with no fallback; ends before its first swap are "
			    "logged, the route stays (agx-nmone=0 brings the AdrenoMetal fallback back)\n", kRenderServer);
		} else {
			IOLog("agx: nm fallback %s: 2 ends of %s before its first swap %s\n", agx_nmfb_armed() ? "armed (agx-nmfb=1)" :
			    "not armed (agx-nmfb=0)", kRenderServer, agx_nmfb_armed() ? "turn agx-nmv2 off for this boot" :
			    "are counted, agx-nmv2 stays");
		}
	}
}

void
agx_nm_left(int pid)
{
	struct agx_nmfb * s = &agx_nmfb_live;
	bool armed;

	if (s->pid == 0 || s->pid != pid) {
		return;
	}
	armed = agx_nmfb_armed();
	switch (agx_nmfb_left(s, pid, native_gop_swaps_accepted(), armed)) {
	case kAGXNmfbCleared:
		IOLog("agx: nm: %s[%d] left after its swaps: no strike\n", kRenderServer, pid);
		break;
	case kAGXNmfbStrike:
		if (agx_nm_one() != 0) {
			/* KERN: loud, every time (no silence, no switch): NativeMetal failed the render server */
			IOLog("agx: NM-ONLY FAILURE %u: %s[%d] left before its first swap on NativeMetal; no fallback (agx-nmone=1), "
			    "the route stays NativeMetal\n", s->strikes, kRenderServer, pid);
			break;
		}
		IOLog("agx: nm strike %u%s: %s[%d] left before its first swap\n", s->strikes, armed ? " of 2" : " (not armed)",
		    kRenderServer, pid);
		break;
	case kAGXNmfbOff:
		IOLog("agx: nm strike %u of 2: %s[%d] left before its first swap\n", s->strikes, kRenderServer, pid);
		IOLog(agx_nm_one() == 0 ? "agx: nm fallback: agx-nmv2 is off for this boot, every process reads AdrenoMetal's names\n" :
		    native_gpu_nm_kind == 2 ? "agx: nm fallback: this image's one plug-in is NativeMetal: the way back is the "
		    "AdrenoMetal image\n" : "agx: nm fallback: agx-nmone routing is off for this boot, every process reads the "
		    "registry's names (AdrenoMetal)\n");
		break;
	default:
		break;
	}
}

/*
 * NMPREP P4 (NMPLAN M5), boot-arg agx-nmv2=<proc>[,<proc>...] (absent: nothing changes): the processes named (proc_selfname,
 * compared whole, as iceagx_clients) are told MetalPluginName NMAdrenoMetal and MetalPluginClassName NMAdrenoMetalDevice,
 * NativeMetal's renamed bundle and class (runs/nmprep/nm0b 2afc9f0; NMPORT B1, B3), installed beside our AdrenoMetal plug-in,
 * which every other process keeps (the registry's values). Both ways user space reads properties are answered: by key
 * (IORegistryEntryCreateCFProperty / SearchCFProperty -> copyProperty, the three overloads below: how WindowServer reads
 * MetalPluginName here, the "reads MetalPluginName" line, and how iPadOS Metal reads both keys, UniXNU 2026-11-25
 * scripts/audit-target-metal-discovery.py:197-200) and the whole table (IORegistryEntryCreateCFProperties ->
 * serializeProperties, below). They also pass iceagx_clients. Read at each use, up to 191 bytes (no static: __DATA is full).
 *
 * NMR (a) (5 Dec), NMALL (6 Dec), agx-nmv2=/ : every process. Sheng's way first: UniXNU-sheng has no list at all, its
 * accelerator carries one MetalPluginName for every process (package/GpuPowerProbe.cpp:1405-1409 at 2ba1857,
 * BSD-2-Clause-Patent; the method only). Here the list that is exactly "/" names everyone; a list of names is compared
 * whole as before. "/" is the one byte no process name can hold (the name is a path's last component), so it stands for
 * no real process, and the kit builder passes it: UniXNU's payload.py check_args takes [A-Za-z0-9_.,/-:=] in a value
 * and refused NMR (a)'s first spelling "*" before any boot, so "*" is gone (a name like any other now: it matches
 * nobody). Still off unless the line has the word: nothing is built in. 10 bytes on the line, not the 21 of
 * agx-nmv2=WindowServer.
 */
__attribute__((noinline)) static bool
agx_nmv2(const char * name)
{
	char list[192];

	return agx_nmfb_live.off == 0 && name[0] != '\0' && PE_parse_boot_arg_str("agx-nmv2", list, sizeof(list)) &&
	       ((list[0] == '/' && list[1] == '\0') || agx_list_has(list, name));      /* (off: NMR (b), above) */
}

/*
 * NMP2 (6 Dec; NMWAY item 1), agx-nmone (on unless the line says agx-nmone=0; the variable's default, so the built-in list
 * is unchanged): ONE plug-in for every process, the image's. Sheng's way first: UniXNU-sheng's accelerator carries one
 * MetalPluginName for all (package/GpuPowerProbe.cpp:1405-1409 at 2ba1857, BSD-2-Clause-Patent, the method only), and
 * UniXNU / huanmeng choose NativeMetal or m2v when the image is built (gpu_backend), the other image being the way back.
 * The image here is this boot's addon (native_gpu_nm_kind, kern_exec.c): kind 1 (NMAdrenoMetal.bundle): every process is
 * told NativeMetal's names until agx-nmfb turns them off; kind 2 (NativeMetal under NativeAdrenoMetal): the registry's
 * names ARE NativeMetal's, nothing is overridden; kind 0 / -1 (an AdrenoMetal image): the registry's, as before. With the
 * word on agx-nmv2 is not read (the addon replaces it); agx-nmone=0 is the code before it: agx_nmv2(), the list or "/".
 * 0: the registry's names (AdrenoMetal), 1: NMAdrenoMetal's, 2: the registry's, which are NativeMetal's.
 */
static uint32_t
agx_nm_one(void)
{
	uint32_t one = 1;

	PE_parse_boot_argn("agx-nmone", &one, sizeof(one));
	return one;
}

static int
agx_nm_route(const char * name)
{
	if (agx_nm_one() == 0) {
		return agx_nmv2(name) ? 1 : 0;
	}
	if (native_gpu_nm_kind == 2) {
		return 2;
	}
	return native_gpu_nm_kind == 1 && agx_nmfb_live.off == 0 && name[0] != '\0' ? 1 : 0;
}

/* agx-nmone on: every answer counted; a summary at 4, 16, 64, 256 and 1024 answers, then every 4096th (no silence) */
static volatile SInt32 agx_route_nm, agx_route_am;

static void
agx_nm_count(int route, const char * name, const char * key)
{
	SInt32 n;

	if (agx_nm_one() == 0) {
		return;
	}
	OSIncrementAtomic(route != 0 ? &agx_route_nm : &agx_route_am);
	n = agx_route_nm + agx_route_am;        /* (two answers at once may share a count: a summary is then early or late) */
	if ((n >= 4 && n <= 1024 && (n & (n - 1)) == 0 && (n & 0x555) != 0) || (n & 4095) == 0) {
		IOLog("agx: routing: %d answers: %d NativeMetal, %d AdrenoMetal (image %d%s; last %s, %s)\n", (int)n,
		    (int)agx_route_nm, (int)agx_route_am, native_gpu_nm_kind, agx_nmfb_live.off ? ", fallen back" : "", name, key);
	}
}

/*
 * w3-agxclients, boot-arg iceagx_clients=NAME[,NAME...] (absent: every process, as before): only the processes named (their
 * name as proc_selfname gives it, compared whole) get the device user client of type 0x4147; any other process is refused as
 * when the GPU spaces run out (kIOReturnBusy), so the plugin makes it no Metal device ("no-device ... VkResultCode(-3)") and it
 * draws on the CPU. The only tablet login whose Dock, menu bar and widgets drew (runs/w3-power-ds/20261115-170130, 8 spaces)
 * had 11 clients refused that way; with 32 spaces every client got a device and iconservicesagent aborted under Core Image.
 * macos-uke gives only WindowServer a device unless uke-metal-clients= names more (gpu/plugin/0001-macos-windowserver.patch).
 * The kernel's own clients (the self-tests) are never refused. Read once, at the first open. The agx-nmv2 processes are
 * listed too (NMPREP P4: no need to name them twice on the line).
 */
static bool
agx_client_listed(const char * name)
{
	static char list[256];
	static int state = -1;          /* -1: not read yet, 0: no list (everyone), 1: a list */

	if (state < 0) {
		state = PE_parse_boot_arg_str("iceagx_clients", list, sizeof(list)) && list[0] != '\0' ? 1 : 0;
	}
	return state == 0 || agx_list_has(list, name) || agx_nm_route(name) != 0;     /* (agx-nmone=0: agx_nmv2) */
}

/* type 0x4147 with iceagx_client=1: the ABI v2 client (its GPU space when the GPU serves); every other open refused, named */
IOReturn
AGXAccelerator::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	uint32_t client = 1;
	AGXDeviceUserClient * uc = NULL;
	IOUserClient * made = NULL;
	IOReturn r = kIOReturnUnsupported;
	char name[20] = {};
	bool listed = true;

	if (handler != NULL) {
		*handler = NULL;
	}
	(void)PE_parse_boot_argn("iceagx_client", &client, sizeof(client));
	if (client != 0 && (type >> 16) == kAGXOpenType && (type & 0xffff) != 0) {
		agx_mark(type & 0xffff);        /* a progress marker, refused (above agx_mark) */
		return kIOReturnUnsupported;
	}
	if (client != 0 && type == kAGXOpenType && handler != NULL && owningTask != kernel_task) {
		char who[33] = {};

		proc_selfname(who, sizeof(who));
		listed = agx_client_listed(who);
		if (!listed) {
			static volatile SInt32 agx_unlisted;
			SInt32 n = OSIncrementAtomic(&agx_unlisted);

			/* the first 32, then every 256th with the count */
			if (n < 32) {
				IOLog("agx: %s: not on iceagx_clients: no device\n", who);
			} else if ((n & 255) == 0) {
				IOLog("agx: %s: not on iceagx_clients: no device (%d refused so far)\n", who, (int)n + 1);
			}
			r = kIOReturnBusy;      /* (as no free GPU space: mount's answer) */
		}
	}
	if (client != 0 && type == kAGXOpenType && handler != NULL && listed) {
		uc = AGXDeviceUserClient::make(owningTask, securityID, type, properties);
		if (uc != NULL && uc->attach(this)) {
			if (uc->start(this) && (r = uc->mount()) == kIOReturnSuccess) {
				made = uc;
			} else {
				uc->detach(this);
			}
		}
		if (made == NULL) {
			OSSafeReleaseNULL(uc);
		}
	}
	if (OSIncrementAtomic(&agx_opens) < 24) {
		proc_selfname(name, sizeof(name));
		IOLog("agx: %s opens type %#x: %s%s\n", name, (unsigned)type, made == NULL ? (!listed ? "refused (not on iceagx_clients)" : r == kIOReturnBusy ? "refused (no GPU space)" :
		    "refused") : uc->isLive() ? "ABI v2 client" : "ABI v2 client (skeleton)",
		    agx_is_render_server(name, sizeof(name)) ? " [render server]" : "");
	}
	if (made == NULL) {
		return r == kIOReturnSuccess ? kIOReturnUnsupported : r;
	}
	*handler = made;
	return kIOReturnSuccess;
}

/*
 * who looks for the plug-in: Metal's discovery reads MetalPluginName in every process that asks for a device. For an agx-nmv2
 * process (above) the answer to MetalPluginName / MetalPluginClassName is NativeMetal's (returned, retained), and the line
 * says so for both keys; NULL: the registry's value.
 */
static OSObject *
agx_note_read(const char * key)
{
	char name[33] = {};
	bool plugin, routed;
	const char * nm;
	int route;

	if (key == NULL) {
		return NULL;
	}
	plugin = strcmp(key, "MetalPluginName") == 0;
	if (!plugin && strcmp(key, "MetalPluginClassName") != 0) {
		return NULL;
	}
	nm = plugin ? "NMAdrenoMetal" : "NMAdrenoMetalDevice";
	proc_selfname(name, sizeof(name));
	route = agx_nm_route(name);     /* NMP2: agx-nmone=0: agx_nmv2(name) as before */
	routed = route == 1;
	if (route != 0 && agx_is_render_server(name, sizeof(name))) {
		agx_nm_told();
	}
	agx_nm_count(route, name, key);
	/* (as before for everyone else: MetalPluginName only, the line unchanged; kind 2 names NativeMetal's registry name) */
	if ((route != 0 || plugin) && OSIncrementAtomic(&agx_reads) < 24) {
		IOLog("agx: %s reads %s%s%s%s%s\n", name, key, route != 0 ? ": " : "", routed ? nm : route == 2 ? (plugin ?
		    kAGXPluginName : kAGXPluginClassName) : "", route == 2 ? " (NativeMetal)" : "",
		    agx_is_render_server(name, sizeof(name)) ? " [render server]" : "");
	}
	return routed ? const_cast<OSSymbol *>(OSSymbol::withCStringNoCopy(nm)) : NULL;
}

OSObject *
AGXAccelerator::copyProperty(const OSSymbol * key) const
{
	OSObject * nm = agx_note_read(key != NULL ? key->getCStringNoCopy() : NULL);

	return nm != NULL ? nm : IOService::copyProperty(key);
}

OSObject *
AGXAccelerator::copyProperty(const OSString * key) const
{
	OSObject * nm = agx_note_read(key != NULL ? key->getCStringNoCopy() : NULL);

	return nm != NULL ? nm : IOService::copyProperty(key);
}

OSObject *
AGXAccelerator::copyProperty(const char * key) const
{
	OSObject * nm = agx_note_read(key);

	return nm != NULL ? nm : IOService::copyProperty(key);
}

/* the whole table (IORegistryEntryCreateCFProperties): an agx-nmv2 process gets a copy with NativeMetal's two names */
bool
AGXAccelerator::serializeProperties(OSSerialize * s) const
{
	char name[33] = {};
	OSDictionary * table;
	bool ok;
	int route;

	proc_selfname(name, sizeof(name));
	route = agx_nm_route(name);     /* NMP2: agx-nmone=0: agx_nmv2(name) as before */
	agx_nm_count(route, name, "all properties");
	if (route == 2 && agx_is_render_server(name, sizeof(name))) {
		agx_nm_told();
	}
	if (route != 1 || (table = dictionaryWithProperties()) == NULL) {
		return IOService::serializeProperties(s);
	}
	if (agx_is_render_server(name, sizeof(name))) {
		agx_nm_told();
	}
	ok = agx_set(table, "MetalPluginName", "NMAdrenoMetal") && agx_set(table, "MetalPluginClassName", "NMAdrenoMetalDevice") &&
	    table->serialize(s);
	OSSafeReleaseNULL(table);
	/* (agx_note_read's line, so its format is shared) */
	if (ok && OSIncrementAtomic(&agx_reads) < 24) {
		IOLog("agx: %s reads %s%s%s%s\n", name, "all properties", ": ", "NMAdrenoMetal", "");
	}
	return ok;
}

/* ---- publication ----------------------------------------------------------------------------------------------------- */

static IOLock * agx_lock;
static NativeAdrenoGpuPublished * agx_nub;
static bool agx_personality_added;

static IOLock *
agx_lock_get(void)
{
	if (agx_lock == NULL) {
		IOLock * lock = IOLockAlloc();

		if (!OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&agx_lock)) {
			IOLockFree(lock);
		}
	}
	return agx_lock;
}

/* IOGraphicsFamily's IOAccelerator: its metaclass, by name; the kext is loaded first if nothing has loaded it yet */
static const OSMetaClass *
agx_base_find(void)
{
	const OSSymbol * name = OSSymbol::withCStringNoCopy(kAGXBaseName);
	const OSMetaClass * base = name != NULL ? OSMetaClass::getMetaClassWithName(name) : NULL;

	if (name != NULL && base == NULL) {
		OSReturn r = OSKextLoadKextWithIdentifier(kAGXBaseKext);

		base = OSMetaClass::getMetaClassWithName(name);
		IOLog("agx: %s loaded now (%#x): %s %s\n", kAGXBaseKext, r, kAGXBaseName, base != NULL ? "found" : "MISSING");
	}
	OSSafeReleaseNULL(name);
	return base;
}

/* the late class (agx_lock held) */
static bool
agx_class_register(void)
{
	const OSMetaClass * base;
	const OSSymbol * kext;
	AGXAccelerator::MetaClass * meta;
	void * handle;
	OSReturn r;

	if (AGXAccelerator::gMeta != NULL) {
		return true;
	}
	base = agx_base_find();
	if (base == NULL) {
		IOLog("agx: no %s class: no accelerator\n", kAGXBaseName);
		return false;
	}
	kext = base->getKmodName();
	/* the shape UniXNU audited in this collection (ioaccelerator-base-abi-26C5035r.json): IOService's, 136 bytes */
	if (base->getSuperClass() != IOService::metaClass || base->getClassSize() != sizeof(IOService) ||
	    sizeof(AGXAccelerator) != sizeof(IOService)) {
		IOLog("agx: %s (%s, %u B) is not IOService's direct subclass of %u B: refused\n", kAGXBaseName,
		    kext != NULL ? kext->getCStringNoCopy() : "?", base->getClassSize(), (unsigned)sizeof(IOService));
		return false;
	}
	handle = OSMetaClass::preModLoad(kOSKextKernelIdentifier);
	if (handle == NULL) {
		IOLog("agx: preModLoad failed\n");
		return false;
	}
	static bool static_ctors_ran = false;
	if (!static_ctors_ran) {
		static_ctors_ran = true;
		opd2515_agx_static_init();
	}
	meta = ::new (agx_meta_storage) AGXAccelerator::MetaClass(base);     /* (the global placement form: OSMetaClass hides new) */
	r = OSMetaClass::postModLoad(handle);
	if (r != kOSReturnSuccess) {
		/* (the metaclass stays in its storage, unregistered and unused) */
		IOLog("agx: %s not registered (%#x)\n", kAGXClassName, r);
		return false;
	}
	AGXAccelerator::gMeta = meta;
	IOLog("agx: %s registered late: super %s (%s, %u B) < %s\n", kAGXClassName, kAGXBaseName,
	    kext != NULL ? kext->getCStringNoCopy() : "?", base->getClassSize(), base->getSuperClass()->getClassName());
	return true;
}

/* one string property of the personality (OSPtr is a plain retained pointer in this file) */
static bool
agx_set(OSDictionary * dictionary, const char * key, const char * value)
{
	const OSSymbol * v = OSSymbol::withCString(value);
	bool ok = v != NULL && dictionary->setObject(key, v);

	OSSafeReleaseNULL(v);
	return ok;
}

/* the personality, in IOKit's catalogue (agx_lock held): matched when the nub is registered */
static bool
agx_personality_add(void)
{
	OSDictionary * personality;
	OSArray * array = NULL;
	bool ok = false;

	if (agx_personality_added) {
		return true;
	}
	personality = OSDictionary::withCapacity(8);
	if (personality != NULL &&
	    agx_set(personality, kIOClassKey, kAGXClassName) &&
	    agx_set(personality, kIOProviderClassKey, kAGXNubName) &&
	    agx_set(personality, kIOMatchCategoryKey, kAGXMatchCategory) &&
	    agx_set(personality, kCFBundleIdentifierKey, kOSKextKernelIdentifier) &&
	    agx_set(personality, "MetalPluginName", kAGXPluginName) &&
	    agx_set(personality, "MetalPluginClassName", kAGXPluginClassName)) {
		const OSObject * objects[1] = { personality };
		uint32_t glbundle = 0;

		/*
		 * K2 D8 (wave 1129b), boot-arg agx-glbundle=1 (default 0: no key, today's personality): the accelerator names
		 * the desktop OpenGL renderer bundle, IOGLBundleName (idea: ios-hotdogg 0046 a8735cbc, MIT, where every GL
		 * context was nil without it; its value there, NativeAdrenoMetal, is the iOS one). The value is the only desktop
		 * GL renderer in the 26C5035r /System/Library/Extensions, AppleMetalOpenGLRenderer.bundle (local strings, GPU2
		 * lane). That renderer may need AGX-only SPI: owner-present runs only.
		 */
		if (PE_parse_boot_argn("agx-glbundle", &glbundle, sizeof(glbundle)) && glbundle == 1) {
			bool set = agx_set(personality, "IOGLBundleName", "AppleMetalOpenGLRenderer");

			IOLog("agx: agx-glbundle=1: IOGLBundleName AppleMetalOpenGLRenderer%s\n", set ? "" : " NOT SET");
		}

		array = OSArray::withObjects(objects, 1);
		ok = array != NULL && gIOCatalogue->addDrivers(array, false);
	}
	OSSafeReleaseNULL(array);
	OSSafeReleaseNULL(personality);
	agx_personality_added = ok;
	IOLog("agx: personality %s on %s (%s; %s / %s): %s\n", kAGXClassName, kAGXNubName, kAGXMatchCategory, kAGXPluginName,
	    kAGXPluginClassName, ok ? "added" : "NOT ADDED");
	return ok;
}

/*
 * g6b, iceagx_selftest=1 (with iceagx_client=1): a kernel client drives the skeleton's wire once, right after the publish, in
 * the order of Turnip's first calls (piano 613a209 gpu-userspace.md:129-131): open 0x4147, the tunnel's probe, Query directly
 * and through the tunnel, a record of the wrong size, a refused method, close. The QEMU proof of the wire with no Metal
 * client, and g6b-1's harness for the back ends. One line: "agx: selftest PASS ..." or "agx: selftest FAIL at <step> (<ret>)".
 */
static IOReturn
agx_selftest_call(IOUserClient * uc, uint32_t selector, const void * in, uint32_t inSize, void * out, uint32_t * outSize)
{
	IOExternalMethodArguments a;
	IOReturn r;

	bzero(&a, sizeof(a));
	a.version = kIOExternalMethodArgumentsCurrentVersion;
	a.selector = selector;
	a.structureInput = in;
	a.structureInputSize = inSize;
	a.structureOutput = out;
	a.structureOutputSize = *outSize;
	r = uc->externalMethod(selector, &a, NULL, NULL, NULL);
	*outSize = a.structureOutputSize;
	return r;
}

static void
agx_selftest(AGXAccelerator * agx)
{
	const char * step = "open";
	IOUserClient * uc = NULL;
	uint32_t tunnel[2] = { kAGXTunnelMagic, kAGXTunnelProbe };
	uint8_t zero[8] = {};
	uint64_t stamp = 0;
	AGXAbiParams q;
	uint32_t n = 0;
	IOReturn r;

	r = agx->newUserClient(kernel_task, NULL, kAGXOpenType, NULL, &uc);
	if (r != kIOReturnSuccess || uc == NULL) {
		goto fail;
	}
	step = "probe";
	r = agx_selftest_call(uc, 0, tunnel, sizeof(tunnel), NULL, &n);
	if (r != kIOReturnSuccess) {
		goto fail;
	}
	step = "Query";
	bzero(&q, sizeof(q));
	n = sizeof(q);
	r = agx_selftest_call(uc, 1, NULL, 0, &q, &n);
	if (r != kIOReturnSuccess || n != sizeof(q) || q.abi_version != kAGXAbiVersion) {
		goto fail;
	}
	step = "tunnel Query";
	tunnel[1] = 1;
	bzero(&q, sizeof(q));
	n = sizeof(q);
	r = agx_selftest_call(uc, 0, tunnel, sizeof(tunnel), &q, &n);
	if (r != kIOReturnSuccess || n != sizeof(q) || q.abi_version != kAGXAbiVersion) {
		goto fail;
	}
	step = "size check";            /* BoAlloc takes 16 bytes: 8 must be refused as a bad argument */
	n = sizeof(stamp);
	r = agx_selftest_call(uc, 2, zero, sizeof(zero), &stamp, &n);
	if (r != kIOReturnBadArgument) {
		goto fail;
	}
	step = "refusal";               /* GetTimestamp's record is right, the method is not in this slice */
	n = sizeof(stamp);
	r = agx_selftest_call(uc, 7, NULL, 0, &stamp, &n);
	if (r != kIOReturnUnsupported) {
		goto fail;
	}
	uc->clientClose();
	uc->release();
	IOLog("agx: selftest PASS: open %#x, probe, Query x2 (ABI %u, %u/%u bits), size check, refusal, close\n",
	    (unsigned)kAGXOpenType, q.abi_version, q.input_bits, q.output_bits);
	return;
fail:
	if (uc != NULL) {
		uc->clientClose();
		uc->release();
	}
	IOLog("agx: selftest FAIL at %s (%#x)\n", step, r);
}

/*
 * g6b-1, iceagx_selftest=2 (with iceagx_client=1): a kernel client drives every method of ABI v2 through the client's own
 * entry (externalMethod, through the 'NTNL' tunnel on selector 0 as Turnip and the plugin call it), in the order of the
 * plugin's userland test (AdrenoMetal c1351337 NativeAdrenoUserTest.h:117-180): open, Query, GetDeviceInfo, BoAlloc,
 * BoMap, BoCpuMap and IOConnectMapMemory64's own path (mapClientMemory64, write-combined), an IB of CP_MEM_WRITEs written
 * through the CPU view, Submit, WaitFence, the values read back; then an import, a second queue, the timestamp, metadata,
 * priority, notes, the refusals (bad handles, out of range, wrong sizes, busy, double free, double close), close, and
 * two connections at once. With the GPU up (the tablet: the probe's window, agx_probe_window) it runs on the A840; with
 * no GPU (QEMU, iceagx=1) the client is the skeleton and the test checks its clean refusals. iceagx_selftest=3: the live
 * test on the software stand-in (QEMU). One line: "agx: selftest PASS 2 ..." or "agx: selftest FAIL 2 at <step> (<ret>)".
 */
static uint8_t * agx_wire;              /* the tunnel's record: 8 bytes + the largest record (Submit's) */

static IOReturn
agx_call(IOUserClient * uc, uint32_t method, const void * in, uint32_t inSize, void * out, uint32_t outSize)
{
	uint32_t n = outSize, header[2] = { kAGXTunnelMagic, method };

	if (inSize > kAGXManifestBytes) {
		return kIOReturnBadArgument;
	}
	memcpy(agx_wire, header, sizeof(header));
	if (inSize != 0) {
		memcpy(agx_wire + 8, in, inSize);
	}
	return agx_selftest_call(uc, 0, agx_wire, 8 + inSize, out, &n);
}

/* the open userland makes (IOServiceOpen -> newUserClient); with no accelerator (before the root), the same client unattached */
static IOReturn
agx_open(AGXAccelerator * agx, IOUserClient ** uc)
{
	AGXDeviceUserClient * d;
	IOReturn r;

	*uc = NULL;
	if (agx != NULL) {
		return agx->newUserClient(kernel_task, NULL, kAGXOpenType, NULL, uc);
	}
	d = AGXDeviceUserClient::make(kernel_task, NULL, kAGXOpenType, NULL);
	if (d == NULL) {
		return kIOReturnNoMemory;
	}
	if ((r = d->mount()) != kIOReturnSuccess) {
		d->release();
		return r;
	}
	*uc = d;
	return kIOReturnSuccess;
}

static void
agx_close(IOUserClient ** uc)
{
	if (*uc != NULL) {
		(void)(*uc)->clientClose();
		(*uc)->release();
		*uc = NULL;
	}
}

static uint32_t
agx_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

/* PM4 CP_MEM_WRITE (type 7, opcode 0x3d): address, one value (the kit's api_selftest and the plugin's test write it so) */
static uint32_t *
agx_mem_write(uint32_t * w, uint64_t at, uint32_t value)
{
	w[0] = 7u << 28 | 3 | agx_parity(3) << 15 | 0x3du << 16 | agx_parity(0x3d) << 23;
	w[1] = (uint32_t)at;
	w[2] = (uint32_t)(at >> 32);
	w[3] = value;
	return w + 4;
}

#define AGX_EXPECT(what, call, want) do { step = (what); r = (call); if (r != (want)) { goto fail; } if ((want) != \
	        kIOReturnSuccess) { refused++; } } while (0)

static void
agx_selftest2(AGXAccelerator * agx, uint32_t mode)
{
	static const uint32_t V[6] = { 0x0adc0de1u, 0xfeed0002u, 0x600d0003u, 0x0b16b0b3u, 0x1a9071edu, 0x5ec0d005u };
	const char * step = "open";
	IOUserClient * uc = NULL, * b = NULL, * c = NULL;
	IOMemoryMap * view[3] = { NULL, NULL, NULL };
	volatile uint32_t * w[3] = { NULL, NULL, NULL };
	uint32_t * host = NULL, refused = 0, i, live, ok = 0;
	uint64_t at[3], t[2] = { 0, 0 }, st[2] = { 0, 0 }, ns = 0, began;
	struct SelftestBuf {
		AGXAbiMetadata meta;
		AGXAbiDeviceInfo info;
		uint32_t words[24];
	};
	AGXAbiParams q;
	AGXAbiHandle h[3] = {}, imp = {}, h2 = {}, bh = {};
	AGXAbiCpuMapReply cr[3];
	AGXAbiU64 u = {}, f1 = {}, f2 = {}, queue = {};
	AGXAbiSubmit * s = NULL;
	SelftestBuf * sb = NULL;
	uint8_t * m19 = NULL;           /* KFP: method 19's record */
	IOReturn r = kIOReturnSuccess;

	agx_wire = IONewData(uint8_t, 8 + kAGXManifestBytes);
	s = IONewZero(AGXAbiSubmit, 1);
	sb = IONewZero(SelftestBuf, 1);
	m19 = IONewZeroData(uint8_t, kAGXManifestBytes);
	if (agx_wire == NULL || s == NULL || sb == NULL || m19 == NULL) {
		r = kIOReturnNoMemory;
		goto fail;
	}
	agx_soft_on = mode == 3;
	AGX_EXPECT("open", agx_open(agx, &uc), kIOReturnSuccess);
	step = "probe";
	{
		uint32_t probe[2] = { kAGXTunnelMagic, kAGXTunnelProbe }, n = 0;

		if ((r = agx_selftest_call(uc, 0, probe, sizeof(probe), NULL, &n)) != kIOReturnSuccess ||
		    (r = agx_selftest_call(uc, 255, probe, sizeof(probe), NULL, &n)) != kIOReturnSuccess) {
			goto fail;
		}
	}
	bzero(&q, sizeof(q));
	AGX_EXPECT("Query", agx_call(uc, mQuery, NULL, 0, &q, sizeof(q)), kIOReturnSuccess);
	step = "Query's answer";
	if (q.abi_version != kAGXAbiVersion) {
		goto fail;
	}
	live = q.flags & kAGXParamsHostImport;
	if (!live) {
		/* no GPU: the skeleton; every method but Query refused cleanly, nothing reaches hardware */
		if (mode != 2) {
			step = "the stand-in (not live)";
			goto fail;
		}
		for (i = 2; i <= kAGXMethods; i++) {
			bzero(s, sizeof(*s));
			bzero(&sb->meta, sizeof(sb->meta));
			AGX_EXPECT("refused method", agx_call(uc, i, s, agx_in[i], &sb->meta, agx_out[i]), kIOReturnUnsupported);
		}
		AGX_EXPECT("size check", agx_call(uc, mBoAlloc, s, 8, h, 8), kIOReturnBadArgument);
		AGX_EXPECT("unknown method", agx_call(uc, kAGXMethods + 1, NULL, 0, NULL, 0), kIOReturnBadArgument);
		AGX_EXPECT("close", uc->clientClose(), kIOReturnSuccess);
		AGX_EXPECT("call after close", agx_call(uc, mQuery, NULL, 0, &q, sizeof(q)), kIOReturnNotReady);
		AGX_EXPECT("double close", uc->clientClose(), kIOReturnNotOpen);
		uc->release();
		uc = NULL;
		AGX_EXPECT("reopen", agx_open(agx, &b), kIOReturnSuccess);
		agx_close(&b);
		IOLog("agx: selftest PASS 2 (no GPU: the skeleton): open %#x, probe, Query (ABI %u, no HostImport), %u refusals "
		    "(methods 2..18, size, unknown, after close, double close), close, reopen\n", (unsigned)kAGXOpenType,
		    q.abi_version, refused);
		goto out;
	}

	/* the plugin's order: Query, GetDeviceInfo, two BOs, their maps, CPU views (NativeAdrenoUserTest.h:124-143) */
	step = "Query's live answer";
	if (q.input_bits != 39 || q.output_bits != 36 || q.max_bo_bytes == 0) {
		goto fail;
	}
	AGX_EXPECT("Query (direct selector)", agx_selftest_call(uc, mQuery, NULL, 0, &q, &(i = sizeof(q))), kIOReturnSuccess);
	bzero(&sb->info, sizeof(sb->info));
	AGX_EXPECT("GetDeviceInfo", agx_call(uc, mGetDeviceInfo, NULL, 0, &sb->info, sizeof(sb->info)), kIOReturnSuccess);
	step = "GetDeviceInfo's answer";
	if (sb->info.chip_id == 0 || sb->info.va_size == 0 || !(sb->info.flags & kAGXDeviceClientIova) || sb->info.gmem_bytes != 18u << 20) {
		goto fail;
	}
	at[0] = sb->info.va_start;                  /* the IB */
	at[1] = sb->info.va_start + 0x10000;        /* the target */
	at[2] = sb->info.va_start + 0x100000;       /* 64 KiB, several pages */
	for (i = 0; i < 3; i++) {
		AGXAbiBoAlloc a = { i == 2 ? 0x10000ull : 4096ull, 12, 0 };
		AGXAbiBoMap m = { 0, at[i], i == 0 ? 1u : 3u, 0, 2, 0 };

		AGX_EXPECT("BoAlloc", agx_call(uc, mBoAlloc, &a, sizeof(a), &h[i], sizeof(h[i])), kIOReturnSuccess);
		m.handle = h[i].handle;
		AGX_EXPECT("BoMap", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnSuccess);
		AGX_EXPECT("BoCpuMap", agx_call(uc, mBoCpuMap, &h[i], sizeof(h[i]), &cr[i], sizeof(cr[i])), kIOReturnSuccess);
		/* IOConnectMapMemory64's path (is_io_connect_map_memory_into_task -> mapClientMemory64), in the mode Turnip asks:
		 * cached with Query flag 2, else write-combined (turnip-darwin-kmd.patch :1246-1248); either way write-combined */
		step = "the CPU view";
		view[i] = uc->mapClientMemory64(cr[i].token, kernel_task, kIOMapAnywhere |
		    ((q.flags & kAGXParamsOwnedCoherent) ? kIOMapCopybackCache : kIOMapWriteCombineCache));
		if (view[i] != NULL && (view[i]->getMapOptions() & kIOMapCacheMask) != kIOMapWriteCombineCache) {
			step = "the CPU view (not write-combined)";
			r = kIOReturnVMError;
			goto fail;
		}
		if (view[i] == NULL || view[i]->getLength() < cr[i].bytes || cr[i].bytes != a.bytes) {
			r = kIOReturnVMError;
			goto fail;
		}
		w[i] = (volatile uint32_t *)view[i]->getVirtualAddress();
		{
			/* (what mapping the view did to the page's attribute: BoAlloc left it write-combined; a submission re-asserts) */
			IOByteCount len = 0;
			ppnum_t pn = (ppnum_t)atop_64(view[i]->getPhysicalSegment(0, &len, kIOMemoryMapperNone));

			w[i][0] = 0;
			IOLog("agx: selftest: BO %u's first page with its CPU view mapped and written: attribute %#x (write-combined %#x)\n",
			    i, pn != 0 ? pmap_cache_attributes(pn) : ~0u, (unsigned)VM_WIMG_WCOMB);
		}
	}
	/* an import: kernel pages of this (kernel) client's own, 4 KiB-aligned, written and pushed out first */
	step = "import's pages";
	host = (uint32_t *)IOMallocAligned(PAGE_SIZE, PAGE_SIZE);
	if (host == NULL) {
		r = kIOReturnNoMemory;
		goto fail;
	}
	for (i = 0; i < 1024; i++) {
		host[i] = 0x5a5a0000u | i;
	}
	agx_push(host, 4096);
	{
		AGXAbiBoImport im = { (uint64_t)(uintptr_t)host, 4096 };
		AGXAbiBoMap m = { 0, sb->info.va_start + 0x200000, 3, 0, 2, 0 };

		AGX_EXPECT("BoImport", agx_call(uc, mBoImport, &im, sizeof(im), &imp, sizeof(imp)), kIOReturnSuccess);
		m.handle = imp.handle;
		AGX_EXPECT("BoMap (import)", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnSuccess);
		AGX_EXPECT("BoCpuMap (import)", agx_call(uc, mBoCpuMap, &imp, sizeof(imp), &sb->meta, sizeof(cr[0])),
		    kIOReturnUnsupported);
	}
	/* the IB, written through its write-combined view (NativeAdrenoUserTest.h:145-157) */
	{
		uint32_t * words = sb->words, * p = words;

		for (i = 0; i < 1024; i++) {
			w[1][i] = 0xdeadbeef;
		}
		p = agx_mem_write(p, at[1] + 0, V[0]);
		p = agx_mem_write(p, at[1] + 4, V[1]);
		p = agx_mem_write(p, at[1] + 8, V[2]);
		p = agx_mem_write(p, at[2] + 0x4010, V[3]);             /* (the 64 KiB BO's second 16 KiB page) */
		p = agx_mem_write(p, sb->info.va_start + 0x200000 + 4, V[4]);       /* (into the import) */
		for (i = 0; i < 20; i++) {
			w[0][i] = words[i];
		}
		p = agx_mem_write(words, at[1] + 16, V[5]);             /* the second submission's IB, at +0x100 */
		for (i = 0; i < 4; i++) {
			w[0][64 + i] = words[i];
		}
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	bzero(s, sizeof(*s));
	s->buffer_count = 1;
	s->buffers[0] = { h[0].handle, at[0], 80 };
	began = mach_absolute_time();
	AGX_EXPECT("Submit", agx_call(uc, mSubmit, s, sizeof(*s), &f1, sizeof(f1)), kIOReturnSuccess);
	{
		AGXAbiWaitFence wf = { f1.value, 200000000ull };

		AGX_EXPECT("WaitFence", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnSuccess);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	__asm__ volatile ("dsb sy" ::: "memory");
	agx_push(host, 4096);                   /* (the import is cacheable for the CPU: its lines invalidated before the read) */
	ok = (w[1][0] == V[0]) + (w[1][1] == V[1]) + (w[1][2] == V[2]) + (w[1][3] == 0xdeadbeef) + (w[2][0x4010 / 4] == V[3]) +
	    (w[2][0] == 0) + (host[1] == V[4]) + (host[0] == 0x5a5a0000u);
	step = "the GPU's writes";
	if (ok != 8) {
		IOLog("agx: selftest read %#x %#x %#x %#x, %#x %#x, %#x %#x\n", w[1][0], w[1][1], w[1][2], w[1][3], w[2][0x4010 / 4],
		    w[2][0], host[1], host[0]);
		r = kIOReturnIOError;
		goto fail;
	}
	/* a second queue, its submission waiting on the first fence (Submit's wait_fence) */
	AGX_EXPECT("CreateQueue", agx_call(uc, mCreateQueue, &queue, sizeof(queue), &queue, sizeof(queue)), kIOReturnSuccess);
	s->queue = queue.value;
	s->wait_fence = f1.value;
	s->wait_timeout_ns = 100000000ull;
	s->buffers[0] = { h[0].handle, at[0] + 0x100, 16 };
	AGX_EXPECT("Submit (queue, wait)", agx_call(uc, mSubmit, s, sizeof(*s), &f2, sizeof(f2)), kIOReturnSuccess);
	{
		AGXAbiWaitFence wf = { f2.value, 100000000ull };

		AGX_EXPECT("WaitFence 2", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnSuccess);
	}
	step = "the second write";
	if ((int32_t)(uint32_t)(f2.value - f1.value) <= 0 || w[1][4] != V[5]) {
		r = kIOReturnIOError;
		goto fail;
	}
	AGX_EXPECT("CloseQueue", agx_call(uc, mCloseQueue, &queue, sizeof(queue), NULL, 0), kIOReturnSuccess);
	AGX_EXPECT("CloseQueue again", agx_call(uc, mCloseQueue, &queue, sizeof(queue), NULL, 0), kIOReturnBadArgument);
	AGX_EXPECT("GetTimestamp", agx_call(uc, mGetTimestamp, NULL, 0, &t[0], 8), kIOReturnSuccess);
	AGX_EXPECT("GetTimestamp 2", agx_call(uc, mGetTimestamp, NULL, 0, &t[1], 8), kIOReturnSuccess);
	step = "the timestamps";
	if (t[0] == 0 || t[1] < t[0]) {
		goto fail;
	}
	/* NMK: GetStatus answers the 16-byte record (0 / 0 on the stand-in; KERN: built in), agx-getstatus=0 "no counters" */
	AGX_EXPECT("GetStatus", agx_call(uc, mGetStatus, NULL, 0, st, sizeof(st)), agx_getstatus() ? kIOReturnSuccess :
	    kIOReturnUnsupported);
	step = "the status";
	if (agx_getstatus() && mode == 3 && (st[0] | st[1]) != 0) {
		goto fail;
	}
	bzero(&sb->meta, sizeof(sb->meta));
	sb->meta.handle = h[1].handle;
	sb->meta.bytes = 5;
	memcpy(sb->meta.text, "g6b-1", 5);
	AGX_EXPECT("SetMetadata", agx_call(uc, mSetMetadata, &sb->meta, sizeof(sb->meta), NULL, 0), kIOReturnSuccess);
	sb->meta.bytes = 64;
	bzero(sb->meta.text, sizeof(sb->meta.text));
	AGX_EXPECT("GetMetadata", agx_call(uc, mGetMetadata, &sb->meta, sizeof(sb->meta), &sb->meta, sizeof(sb->meta)), kIOReturnSuccess);
	step = "the metadata";
	if (sb->meta.bytes != 5 || memcmp(sb->meta.text, "g6b-1", 5) != 0) {
		goto fail;
	}
	{
		AGXAbiPriority p = { 0, 2 }, bad = { 3, 0 };
		AGXAbiNote note = { 1, 2, { 7, 9 } }, odd = { 9, 0, {} };

		AGX_EXPECT("SetPriority", agx_call(uc, mSetPriority, &p, sizeof(p), NULL, 0), kIOReturnSuccess);
		AGX_EXPECT("SetPriority 3", agx_call(uc, mSetPriority, &bad, sizeof(bad), NULL, 0), kIOReturnBadArgument);
		AGX_EXPECT("Note", agx_call(uc, mNote, &note, sizeof(note), NULL, 0), kIOReturnSuccess);
		AGX_EXPECT("Note kind", agx_call(uc, mNote, &odd, sizeof(odd), NULL, 0), kIOReturnBadArgument);
	}

	/* refusals: wrong sizes, bad handles, out of range, busy (NativeAdrenoUserClient.cpp's own checks) */
	{
		AGXAbiBoAlloc a = { 4097, 12, 0 }, z = { 0, 12, 0 };
		AGXAbiBoMap m = { 0xdead, sb->info.va_start + 0x300000, 3, 0, 2, 0 };
		AGXAbiWaitFence wf = { 0, 0 };
		AGXAbiCpuUnmap cu = { h[1].handle, cr[1].token + 1, 0 };

		AGX_EXPECT("size check", agx_call(uc, mBoAlloc, &a, 8, &h2, sizeof(h2)), kIOReturnBadArgument);
		AGX_EXPECT("size check out", agx_call(uc, mQuery, NULL, 0, &q, 16), kIOReturnBadArgument);
		AGX_EXPECT("BoAlloc 4097", agx_call(uc, mBoAlloc, &a, sizeof(a), &h2, sizeof(h2)), kIOReturnBadArgument);
		AGX_EXPECT("BoAlloc 0", agx_call(uc, mBoAlloc, &z, sizeof(z), &h2, sizeof(h2)), kIOReturnBadArgument);
		AGX_EXPECT("BoMap bad handle", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		m.handle = h[1].handle;
		AGX_EXPECT("BoMap twice", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBusy);
		a.bytes = 4096;
		AGX_EXPECT("BoAlloc 2", agx_call(uc, mBoAlloc, &a, sizeof(a), &h2, sizeof(h2)), kIOReturnSuccess);
		m.handle = h2.handle;
		m.iova = 0x1000;
		AGX_EXPECT("BoMap below the window", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		m.iova = sb->info.va_start + sb->info.va_size;
		AGX_EXPECT("BoMap past the window", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		m.iova = at[2] + 0x8000;
		AGX_EXPECT("BoMap overlapping", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		m.iova = at[1] + 0x1000;
		m.reserved = 1;
		AGX_EXPECT("BoMap reserved", agx_call(uc, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		AGX_EXPECT("BoFree 2", agx_call(uc, mBoFree, &h2, sizeof(h2), NULL, 0), kIOReturnSuccess);
		s->queue = 0;
		s->wait_fence = 0;
		s->buffer_count = 0;
		AGX_EXPECT("Submit none", agx_call(uc, mSubmit, s, sizeof(*s), &u, sizeof(u)), kIOReturnBadArgument);
		s->buffer_count = 1;
		s->buffers[0] = { h2.handle, at[0], 16 };
		AGX_EXPECT("Submit freed handle", agx_call(uc, mSubmit, s, sizeof(*s), &u, sizeof(u)), kIOReturnBadArgument);
		s->buffers[0] = { h[0].handle, at[0] + 4092, 8 };
		AGX_EXPECT("Submit past its BO", agx_call(uc, mSubmit, s, sizeof(*s), &u, sizeof(u)), kIOReturnBadArgument);
		s->buffers[0] = { h[0].handle, at[0], 16 };
		s->queue = 7;
		AGX_EXPECT("Submit closed queue", agx_call(uc, mSubmit, s, sizeof(*s), &u, sizeof(u)), kIOReturnBadArgument);
		AGX_EXPECT("WaitFence 0", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnBadArgument);
		wf.fence = f2.value + 1000;
		AGX_EXPECT("WaitFence ahead", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnBadArgument);
		AGX_EXPECT("BoCpuUnmap wrong token", agx_call(uc, mBoCpuUnmap, &cu, sizeof(cu), NULL, 0), kIOReturnBadArgument);
		AGX_EXPECT("BoFree leased", agx_call(uc, mBoFree, &h[1], sizeof(h[1]), NULL, 0), kIOReturnBusy);
		AGX_EXPECT("unknown method", agx_call(uc, mSubmitManifestFlex + 1, NULL, 0, NULL, 0), kIOReturnUnsupported);
		AGX_EXPECT("unknown selector", agx_selftest_call(uc, 40, NULL, 0, NULL, &(i = 0)), kIOReturnUnsupported);
	}

	/*
	 * KFP: the manifest methods as NativeMetal sends them (agx-kfp, built in): method 21 with one IB (the second
	 * submission's, written again) and two accesses -- the import read at a tag, an owned buffer written -- twice (the
	 * second passes the import at its tag), its refusals (a short record, reserved set, no IB), method 19 with the same IB
	 * and the import read and written at another tag, its size check, and method 20's "not tracked". With agx-kfp=0 or 2
	 * all three are unsupported.
	 */
	if ((q.flags & kAGXParamsManifestFlex) != 0) {
		struct {
			AGXAbiFlexHdr h;
			AGXAbiSubmitBuffer ib;
			AGXAbiAccess acc[2];
		} fx;
		AGXAbiSubmit * ms = (AGXAbiSubmit *)(void *)m19;
		AGXAbiAccess one = { imp.handle, 0, 1u | 3u << 30, 1ull << 63 | 8 };
		AGXAbiWaitFence wf = { 0, 200000000ull };
		AGXAbiU64 f3 = {}, gen = { 1 };
		uint32_t head[2] = { kAGXManifestHas | kAGXManifestComplete | kAGXManifestCpuTags, 1 };

		bzero(&fx, sizeof(fx));
		fx.h.buffer_count = 1;
		fx.h.access_count = 2;
		fx.h.manifest_flags = head[0];
		fx.ib = { h[0].handle, at[0] + 0x100, 16 };
		fx.acc[0] = { imp.handle, 0, 1u | 1u << 30, 1ull << 63 | 7 };
		fx.acc[1] = { h[1].handle, 0, 1u | 2u << 30, 0 };
		for (i = 0; i < 2; i++) {
			AGX_EXPECT("SubmitManifestFlex", agx_call(uc, mSubmitManifestFlex, &fx, sizeof(fx), &f3, sizeof(f3)),
			    kIOReturnSuccess);
			wf.fence = f3.value;
			AGX_EXPECT("WaitFence (flex)", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnSuccess);
		}
		AGX_EXPECT("SubmitManifestFlex short", agx_call(uc, mSubmitManifestFlex, &fx, sizeof(fx) - 24, &f3, sizeof(f3)),
		    kIOReturnBadArgument);
		fx.h.reserved = 1;
		AGX_EXPECT("SubmitManifestFlex reserved", agx_call(uc, mSubmitManifestFlex, &fx, sizeof(fx), &f3, sizeof(f3)),
		    kIOReturnBadArgument);
		fx.h.reserved = 0;
		fx.h.buffer_count = 0;
		fx.h.access_count = 3;
		AGX_EXPECT("SubmitManifestFlex no IB", agx_call(uc, mSubmitManifestFlex, &fx, sizeof(fx), &f3, sizeof(f3)),
		    kIOReturnBadArgument);
		ms->buffer_count = 1;
		ms->buffers[0] = { h[0].handle, at[0] + 0x100, 16 };
		memcpy(m19 + sizeof(AGXAbiSubmit), head, sizeof(head));
		memcpy(m19 + sizeof(AGXAbiSubmit) + 16, &one, sizeof(one));
		AGX_EXPECT("SubmitManifest", agx_call(uc, mSubmitManifest, m19, kAGXManifestBytes, &f3, sizeof(f3)), kIOReturnSuccess);
		wf.fence = f3.value;
		AGX_EXPECT("WaitFence (manifest)", agx_call(uc, mWaitFence, &wf, sizeof(wf), NULL, 0), kIOReturnSuccess);
		AGX_EXPECT("SubmitManifest size", agx_call(uc, mSubmitManifest, m19, sizeof(AGXAbiSubmit), &f3, sizeof(f3)),
		    kIOReturnBadArgument);
		AGX_EXPECT("GetSurfaceGen", agx_call(uc, mGetSurfaceGen, &imp, sizeof(imp), &gen, sizeof(gen)), kIOReturnSuccess);
		step = "the manifest submissions' write";
		if (gen.value != 0 || w[1][4] != V[5] || host[0] != 0x5a5a0000u) {
			r = kIOReturnIOError;
			goto fail;
		}
		IOLog("agx: selftest kfp PASS: method 21 twice (1 IB, 2 accesses) and 3 refusals, method 19 (fence %llu), method "
		    "20 (generation 0), Query flags %#x\n", f3.value, q.flags);
	} else {
		AGX_EXPECT("SubmitManifest off", agx_call(uc, mSubmitManifest, m19, kAGXManifestBytes, &u, sizeof(u)),
		    kIOReturnUnsupported);
	}

	/* the way back: views unmapped (IOConnectUnmapMemory64), leases given back, every BO freed, then once more */
	for (i = 0; i < 3; i++) {
		AGXAbiCpuUnmap cu = { h[i].handle, cr[i].token, 0 };
		IOByteCount len = 0;
		ppnum_t pn = (ppnum_t)atop_64(view[i]->getPhysicalSegment(0, &len, kIOMemoryMapperNone));

		/* an owned BO's page write-combined while it lives, the default attribute again once freed (AGXBo) */
		AGX_EXPECT("BO page write-combined", pn != 0 && (pmap_cache_attributes(pn) & VM_WIMG_MASK) == VM_WIMG_WCOMB ?
		    kIOReturnSuccess : kIOReturnInternalError, kIOReturnSuccess);
		view[i]->release();
		view[i] = NULL;
		w[i] = NULL;
		AGX_EXPECT("BoCpuUnmap", agx_call(uc, mBoCpuUnmap, &cu, sizeof(cu), NULL, 0), kIOReturnSuccess);
		AGX_EXPECT("BoCpuUnmap again", agx_call(uc, mBoCpuUnmap, &cu, sizeof(cu), NULL, 0), kIOReturnBusy);
		AGX_EXPECT("BoFree", agx_call(uc, mBoFree, &h[i], sizeof(h[i]), NULL, 0), kIOReturnSuccess);
		if (agx_wc_explicit()) {
			AGX_EXPECT("BO page default again", (pmap_cache_attributes(pn) & VM_WIMG_MASK) != VM_WIMG_WCOMB ?
			    kIOReturnSuccess : kIOReturnInternalError, kIOReturnSuccess);
		} else {
			IOLog("agx: selftest (iceagx_wc=0): a freed BO page at attribute %#x\n", pmap_cache_attributes(pn));
		}
		AGX_EXPECT("BoFree again", agx_call(uc, mBoFree, &h[i], sizeof(h[i]), NULL, 0), kIOReturnBadArgument);
	}
	AGX_EXPECT("BoFree (import)", agx_call(uc, mBoFree, &imp, sizeof(imp), NULL, 0), kIOReturnSuccess);
	AGX_EXPECT("close", uc->clientClose(), kIOReturnSuccess);
	AGX_EXPECT("call after close", agx_call(uc, mQuery, NULL, 0, &q, sizeof(q)), kIOReturnNotReady);
	AGX_EXPECT("double close", uc->clientClose(), kIOReturnNotOpen);
	uc->release();
	uc = NULL;
	/* two connections at once (a Metal process opens twice: enumeration, then the device), one closed with a BO left live */
	AGX_EXPECT("open b", agx_open(agx, &b), kIOReturnSuccess);
	AGX_EXPECT("open c", agx_open(agx, &c), kIOReturnSuccess);
	{
		AGXAbiBoAlloc a = { 8192, 12, 0 };
		AGXAbiBoMap m = { 0, sb->info.va_start, 3, 0, 2, 0 };

		AGX_EXPECT("b BoAlloc", agx_call(b, mBoAlloc, &a, sizeof(a), &bh, sizeof(bh)), kIOReturnSuccess);
		m.handle = bh.handle;
		AGX_EXPECT("b BoMap", agx_call(b, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnSuccess);
		AGX_EXPECT("c BoMap (b's handle)", agx_call(c, mBoMap, &m, sizeof(m), &u, sizeof(u)), kIOReturnBadArgument);
		AGX_EXPECT("c Query", agx_call(c, mQuery, NULL, 0, &q, sizeof(q)), kIOReturnSuccess);
	}
	AGX_EXPECT("close b (a BO live)", b->clientClose(), kIOReturnSuccess);
	AGX_EXPECT("close c", c->clientClose(), kIOReturnSuccess);
	b->release();
	c->release();
	b = c = NULL;
	/* progress markers (agx_mark): refused, logged ("mark 0x1 (start)", "text: g6b", "mark 0x2"), never opens */
	if (agx != NULL) {
		static const uint32_t marks[6] = { 0x1, 0x7fff, 0x7067, 0x7036, 0x7062, 0x2 };
		IOUserClient * m = NULL;
		SInt32 opens = agx_opens;

		for (i = 0; i < 6; i++) {
			AGX_EXPECT("marker", agx->newUserClient(kernel_task, NULL, ((uint32_t)kAGXOpenType << 16) | marks[i], NULL, &m),
			    kIOReturnUnsupported);
		}
		AGX_EXPECT("markers are no opens", agx_opens == opens && m == NULL ? kIOReturnSuccess : kIOReturnInternalError,
		    kIOReturnSuccess);
	}
	step = "nm fallback";
	AGX_EXPECT("nm fallback", agx_nmfb_selftest() ? kIOReturnSuccess : kIOReturnInternalError, kIOReturnSuccess);
	IOLog("agx: selftest nm fallback PASS: 1 end keeps NativeMetal, a swap clears, 2 ends turn it off, not armed never\n");
	/* KERN: NM-only (agx-nmone on, the default) never arms the fallback; agx-nmone=0 leaves agx-nmfb in charge */
	AGX_EXPECT("nm only", agx_nm_one() != 0 && agx_nmfb_armed() ? kIOReturnInternalError : kIOReturnSuccess, kIOReturnSuccess);
	IOLog("agx: selftest nm only PASS: agx-nmone=%u, fallback %s\n", agx_nm_one(), agx_nmfb_armed() ? "armed" : "not armed");
	IOLog("agx: selftest PASS %u (%s%s): open %#x, probe, Query (ABI %u, %u/%u bits, HostImport, max %llu MiB), DeviceInfo "
	    "(chip %#x, GMEM %u MiB at %#llx, va %#llx+%#llx), 3 BOs + 1 import (%s) mapped, BO pages write-combined (default "
	    "once freed), IB of 5 CP_MEM_WRITEs: fence %llu in %llu us, 8/8 words; queue %llu fence %llu, timestamps "
	    "%llu..%llu, metadata, priority, note; %u refusals; close, double close; 2 connections%s\n", mode,
	    mode == 3 ? "software stand-in" : "GPU", agx == NULL ? ", unpublished" : "", (unsigned)kAGXOpenType,
	    q.abi_version, q.input_bits, q.output_bits, q.max_bo_bytes >> 20, sb->info.chip_id, sb->info.gmem_bytes >> 20,
	    sb->info.gmem_base, sb->info.va_start, sb->info.va_size, agx_imports[0] != 0 ? "persistent" : "plain", f1.value, ns / 1000,
	    queue.value, f2.value, t[0], t[1], refused, agx != NULL ? "; 6 progress markers" : "");
	goto out;
fail:
	IOLog("agx: selftest FAIL %u at %s (%#x)%s\n", mode, step, r, agx == NULL ? " (unpublished)" : "");
out:
	for (i = 0; i < 3; i++) {
		OSSafeReleaseNULL(view[i]);
	}
	agx_close(&uc);
	agx_close(&b);
	agx_close(&c);
	if (host != NULL) {
		IOFreeAligned(host, PAGE_SIZE);
	}
	if (s != NULL) {
		IODelete(s, AGXAbiSubmit, 1);
	}
	if (sb != NULL) {
		IODelete(sb, SelftestBuf, 1);
	}
	if (agx_wire != NULL) {
		IODeleteData(agx_wire, uint8_t, 8 + kAGXManifestBytes);
		agx_wire = NULL;
	}
	if (m19 != NULL) {
		IODeleteData(m19, uint8_t, kAGXManifestBytes);
	}
	agx_soft_on = false;
}

/* the GPU's way down (agx_accelerator_withdraw): every live connection gives its GPU space back while the API still serves */
static void
agx_clients_stop(const char * why)
{
	uint32_t n = 0;

	if (agx_clients_lock_get() == NULL) {
		return;
	}
	IOLockLock(agx_clients_lock);
	agx_stopping = true;
	for (AGXDeviceUserClient * c = agx_clients; c != NULL; c = c->next()) {
		c->stop();
		n++;
	}
	IOLockUnlock(agx_clients_lock);
	if (n != 0) {
		IOLog("agx: %u connection(s) gave the GPU back (%s)\n", n, why);
	}
}

/*
 * The GPU is up (or iceagx=1 says to act as if): the class, the personality, then the nub, registered synchronously, so the
 * accelerator is matched, started and registered when this returns. Thread context; it may load IOGraphicsFamily.
 */
bool
opd2515_agx_publish(const char * why)
{
	return agx_accelerator_publish(why);
}
void
opd2515_agx_withdraw(const char * why)
{
	agx_accelerator_withdraw(why);
}
bool
agx_accelerator_publish(const char * why)
{
	IOLock * lock = agx_lock_get();
	NativeAdrenoGpuPublished * nub = NULL;
	OSDictionary * matching;
	IOService * found;
	uint32_t selftest = 0;
	bool ok = false;

	if (lock == NULL) {
		return false;
	}
	IOLockLock(lock);
	if (agx_nub != NULL) {
		IOLockUnlock(lock);
		return true;
	}
	IOLog("agx: publish (%s)\n", why);
	if (agx_clients_lock_get() != NULL) {
		IOLockLock(agx_clients_lock);
		agx_stopping = false;           /* (connections may mount again) */
		IOLockUnlock(agx_clients_lock);
	}
	if (!agx_class_register() || !agx_personality_add()) {
		goto out;
	}
	nub = new NativeAdrenoGpuPublished;
	if (nub == NULL || !nub->init() || !nub->attach(IOService::getPlatform())) {
		IOLog("agx: no %s\n", kAGXNubName);
		OSSafeReleaseNULL(nub);
		goto out;
	}
	{
		/*
		 * kit2 g-gpu D3 (piano 42bc1518, facts only): the PCI-style identity browsers read from the accelerator's provider.
		 * Chrome's ANGLE (GetIORegistryDevices: IOServiceMatching("AGXAccelerator"), the entry and its parents) lists no GPU
		 * without "vendor-id"; Dawn's Metal adapter reads "vendor-id" / "device-id" from the accelerator's parent upward and
		 * otherwise falls back to the MTLDevice's name, which an Adreno's does not pass (no WebGPU adapter). As 4-byte
		 * little-endian OSData (the PCI layout): vendor 0x5143 (Qualcomm, as Turnip names it), device = the chip id
		 * (hakios_iceland_gpu.c chip_id, 0x44050a31 here; Dawn's mask 0xff000000: 0x44, Adreno 8xx), left out while it is 0
		 * (no GPU: iceagx=1). Set before registerService, so the accelerator never exists without them; no Apple identity.
		 * iceagx_pciid=0 leaves both out (default 1, as piano ships it).
		 */
		uint32_t pciid = 1, chip = 0;
		uint64_t gmem, trap, start, size;

		PE_parse_boot_argn("iceagx_pciid", &pciid, sizeof(pciid));
		if (pciid != 0) {
			const uint8_t vendor[4] = { 0x43, 0x51, 0, 0 };
			OSData * data = OSData::withBytes(vendor, sizeof(vendor));

			agx_a840.facts(&chip, &gmem, &trap, &start, &size);
			if (data != NULL) {
				nub->setProperty("vendor-id", data);
				data->release();
			}
			if (chip != 0) {
				const uint8_t device[4] = { (uint8_t)chip, (uint8_t)(chip >> 8), (uint8_t)(chip >> 16), (uint8_t)(chip >> 24) };

				data = OSData::withBytes(device, sizeof(device));
				if (data != NULL) {
					nub->setProperty("device-id", data);
					data->release();
				}
			}
			IOLog("agx: %s: vendor-id 0x5143, device-id %#x%s\n", kAGXNubName, chip, chip != 0 ? "" : " (none: no chip id)");
		}
	}
	nub->registerService(kIOServiceSynchronous);
	agx_nub = nub;
	ok = true;

	/* what Metal's discovery does: IOServiceMatching("IOAccelerator") */
	matching = IOService::serviceMatching(kAGXBaseName);
	found = matching != NULL ? IOService::waitForMatchingService(matching, 5 * NSEC_PER_SEC) : NULL;
	IOLog("agx: IOServiceMatching(\"%s\") finds %s%s\n", kAGXBaseName, found != NULL ? found->getMetaClass()->getClassName() :
	    "nothing in 5 s", found != NULL && found->getMetaClass() == AGXAccelerator::gMeta ? ": PUBLISHED" : "");
	if (found != NULL && found->getMetaClass() == AGXAccelerator::gMeta &&
	    PE_parse_boot_argn("iceagx_selftest", &selftest, sizeof(selftest)) && selftest != 0) {
		if (selftest == 1) {
			agx_selftest(static_cast<AGXAccelerator *>(found));
		} else if (selftest == 2 || selftest == 3) {
			agx_selftest2(static_cast<AGXAccelerator *>(found), selftest);
		}
		agx_selftest_done = true;
	}
	OSSafeReleaseNULL(found);
	OSSafeReleaseNULL(matching);
out:
	IOLockUnlock(lock);
	return ok;
}

/* the GPU's way down: every connection gives its GPU space back, then the nub is terminated, the accelerator with it */
void
agx_accelerator_withdraw(const char * why)
{
	IOLock * lock = agx_lock_get();
	NativeAdrenoGpuPublished * nub;

	if (lock == NULL) {
		return;
	}
	agx_clients_stop(why);
	IOLockLock(lock);
	nub = agx_nub;
	agx_nub = NULL;
	IOLockUnlock(lock);
	if (nub != NULL) {
		nub->terminate(kIOServiceSynchronous);
		nub->release();
		IOLog("agx: withdrawn (%s)\n", why);
	}
}

static void
agx_boot_thread(void * parameter, wait_result_t result)
{
#pragma unused(parameter, result)
	(void)agx_accelerator_publish("iceagx=1, no GPU");
}

/* from redwood_input_init (bsd_init, before launchd): boot-arg iceagx=1 */
void
agx_accelerator_boot(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("iceagx", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (kernel_thread_start(agx_boot_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * g6b-1 on the tablet (icegpu=6 icegpu_early=1: icegpu_run calls this once the stage-6 API self-test passed, the API still
 * serving, before its way down). With iceagx_client=1 iceagx_selftest=2 the accelerator is published (the GPU is up), the
 * client's self-test runs on the A840 inside that publish, and the accelerator is withdrawn before the kit goes down. If
 * IOAccelerator's class cannot be had before the root, the same client is tested unattached. Nothing otherwise.
 */
void
agx_probe_window(void)
{
	uint32_t client = 0, selftest = 0;

	if (!PE_parse_boot_argn("iceagx_client", &client, sizeof(client)) || client == 0 ||
	    !PE_parse_boot_argn("iceagx_selftest", &selftest, sizeof(selftest)) || selftest != 2) {
		return;
	}
	agx_selftest_done = false;
	(void)agx_accelerator_publish("icegpu=6: the probe's window, the ABI v2 client's self-test");
	if (!agx_selftest_done) {
		agx_selftest2(NULL, 2);
	}
	agx_accelerator_withdraw("the probe's way down");
}

#endif /* XNU_TARGET_OS_OSX */
