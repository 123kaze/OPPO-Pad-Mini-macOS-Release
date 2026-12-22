// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Authenticate /chosen/memory-map/RootPolicies (VROOTB01)
// against the compiled-in owner RSA-3072 trust anchor.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_kern_xnu.h>
#include <mach/mach_vm.h>
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#include "Opd2515RootPoliciesProto.h"

extern "C" {
extern const uint8_t verified_root_key[];
extern const struct vr_crypto vr_xnu_crypto;
NativeVerifiedBlockPolicy verified_root_policies[16];
uint64_t verified_root_policy_count;
static char gRootPoliciesSha256Hex[65] = "none";
static char gRootPoliciesContentSha256Hex[65] = "none";
static uint8_t gRootContentScratch[opd2515_vroot::kMaxCanonicalBytes];

const char *opd2515_root_policies_get_sha256(void)
{
    return gRootPoliciesSha256Hex;
}

const char *opd2515_root_policies_get_content_sha256(void)
{
    return gRootPoliciesContentSha256Hex;
}
}

namespace {
uint64_t read64Le(const uint8_t *p)
{
    uint64_t n = 0;
    for (unsigned i = 0; i != 8; ++i) n |= uint64_t(p[i]) << (i * 8);
    return n;
}

__attribute__((noinline))
void computePolicyDigests(const uint8_t *bytes, size_t length)
{
    uint8_t bundleDigest[32] = {};
    if (vr_xnu_crypto.sha256(bytes, length, bundleDigest) != 0) {
        opd2515_vroot::formatSha256Hex(bundleDigest, gRootPoliciesSha256Hex);
    }
    uint8_t contentDigest[32] = {};
    if (opd2515_vroot::computeBundleContentSha256(
            bytes, length, gRootContentScratch, sizeof(gRootContentScratch),
            vr_xnu_crypto.sha256, contentDigest)) {
        opd2515_vroot::formatSha256Hex(contentDigest, gRootPoliciesContentSha256Hex);
    }
}
}  // namespace

extern "C" bool opd2515_root_policies_load(void)
{
    if (verified_root_policy_count) return true;
    IORegistryEntry *entry = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!entry) {
        IOLog("OPD2515-VROOT: /chosen/memory-map missing\n");
        return false;
    }
    OSData *property = OSDynamicCast(OSData, entry->getProperty("RootPolicies"));
    uint64_t physical = 0, length = 0;
    if (property && property->getLength() == 16) {
        const auto *data = static_cast<const uint8_t *>(property->getBytesNoCopy());
        physical = read64Le(data);
        length = read64Le(data + 8);
    }
    entry->release();
    if (!physical || (physical & 4095) || length < 32 || length > 128ULL * 1024 * 1024 ||
        physical > UINT64_MAX - length) {
        IOLog("OPD2515-VROOT: no valid RootPolicies handoff (phys=0x%llx len=%llu)\n",
              (unsigned long long)physical, (unsigned long long)length);
        return false;
    }

    IOMemoryDescriptor *descriptor = IOMemoryDescriptor::withPhysicalAddress(physical, length, kIODirectionIn);
    if (!descriptor) return false;
    IOMemoryMap *mapping = descriptor->map();
    if (!mapping) {
        descriptor->release();
        return false;
    }
    vm_offset_t allocation = 0;
    const vm_size_t allocationBytes = round_page(static_cast<vm_size_t>(length));
    const kern_return_t allocated = kmem_alloc(
        kernel_map, &allocation, allocationBytes,
        static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY);
    if (allocated == KERN_SUCCESS) {
        memcpy(reinterpret_cast<void *>(allocation),
               reinterpret_cast<const void *>(mapping->getVirtualAddress()), length);
    }
    mapping->release();
    descriptor->release();
    if (allocated != KERN_SUCCESS) {
        IOLog("OPD2515-VROOT: kmem_alloc failed (%d)\n", allocated);
        return false;
    }
    // Lock down the copied bundle read-only before authenticating signatures.
    if (mach_vm_protect(kernel_map, allocation, allocationBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
        IOLog("OPD2515-VROOT: mach_vm_protect(RO) failed\n");
        return false;
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(allocation);
    if (memcmp(bytes, "VROOTB01", 8) || read64Le(bytes + 8) != 1 || read64Le(bytes + 24) != length) {
        IOLog("OPD2515-VROOT: invalid VROOTB01 bundle header\n");
        return false;
    }
    const uint64_t count = read64Le(bytes + 16);
    if (!count || count > 16 || 32 + count * 16 > length) {
        IOLog("OPD2515-VROOT: invalid policy count %llu\n", (unsigned long long)count);
        return false;
    }

    uint64_t cursor = 32 + count * 16;
    for (uint64_t i = 0; i != count; ++i) {
        const uint64_t offset = read64Le(bytes + 32 + i * 16);
        const uint64_t size = read64Le(bytes + 40 + i * 16);
        if (offset != cursor || size < VR_HEADER_BYTES + VR_SIGNATURE_BYTES || size > length - cursor) {
            IOLog("OPD2515-VROOT: policy[%llu] bounds invalid\n", (unsigned long long)i);
            return false;
        }
        struct vr_view view = {};
        const bool headerOnly = size == VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
        const int vr = headerOnly
            ? vr_open_header(bytes + offset, size, verified_root_key, 1, &vr_xnu_crypto, &view)
            : vr_open(bytes + offset, size, verified_root_key, 1, &vr_xnu_crypto, &view);
        if (vr != VR_OK) {
            IOLog("OPD2515-VROOT: policy[%llu] signature verification FAILED (vr=%d)\n",
                  (unsigned long long)i, vr);
            return false;
        }
        verified_root_policies[i] = {bytes + offset, size};
        cursor += size;
    }
    if (cursor != length) return false;
    computePolicyDigests(bytes, static_cast<size_t>(length));
    verified_root_policy_count = count;
    IOLog("OPD2515-VROOT: authenticated %llu owner root policies (%llu B, RO wired, sha256=%.16s content=%.16s)\n",
          (unsigned long long)count, (unsigned long long)length,
          gRootPoliciesSha256Hex, gRootPoliciesContentSha256Hex);
    return true;
}
