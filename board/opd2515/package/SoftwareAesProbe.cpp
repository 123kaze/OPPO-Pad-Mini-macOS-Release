// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): SoftwareAES probe (macOS 27.3).
// Registers NativeAES (IOAESAccelerator) so AppleImage4 finishes matching and IOKit settles.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
extern "C" volatile int opd2515_software_aes_state = 0;

namespace {

void fail(int step)
{
    opd2515_software_aes_state = -step;
    IOLog("OPD2515-AES: SoftwareAES failed at step %d\n", step);
    thread_terminate(current_thread());
}

void worker(void *, wait_result_t)
{
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) fail(1);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) fail(2);
    native_aes_static_init();
    if (OSMetaClass::postModLoad(handle)) fail(3);
    OSObject *object = OSMetaClass::allocClassWithName("NativeAES");
    IOService *aes = OSDynamicCast(IOService, object);
    IOService *parent = IOService::getResourceService();
    if (!aes || !parent || !aes->init()) { OSSafeReleaseNULL(object); fail(4); }
    if (!aes->attach(parent)) { aes->release(); fail(5); }
    // NativeAES::start runs the NIST known-answer tests and publishes IOAESAccelerator on pass.
    if (!aes->start(parent)) { aes->detach(parent); aes->release(); fail(6); }
    aes->release();
    opd2515_software_aes_state = 1;
    IOLog("OPD2515-AES: SoftwareAES IOAESAccelerator registered (NIST KAT passed)\n");
    thread_terminate(current_thread());
}

}  // namespace

extern "C" void opd2515_software_aes_probe(void)
{
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else opd2515_software_aes_state = -7;
}
