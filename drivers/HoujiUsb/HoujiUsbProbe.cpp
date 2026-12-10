// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) iOS 18.6.2 (22G100 arm64e) USB bring-up probe.
// Loads prelinked Apple USB device kexts, brings up SM8650 DWC3 hardware,
// registers deferred QcomDwc3Nub/QcomDwc3Xdci metaclasses, and publishes usb-drd0.

#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *kextIdentifier);
void houji_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_HoujiUsbDwc3.cpp");
bool houji_dwc3_bring_up(void);
void houji_dwc3_publish(void);
void houji_dwc3_diag(bool cycle);
void houji_usb_remote_start(void);
void *houji_remote_alloc(size_t bytes);
void houji_remote_free(void *ptr, size_t bytes);
extern volatile uint32_t native_usb_stats[54];
}

namespace {

volatile uint32_t gUsbStarted = 0;

void usbProbeWorker(void *arg, wait_result_t) {
    const uint32_t usbMode = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    uint32_t delayMs = 4000u;
    PE_parse_boot_argn("usb-delay", &delayMs, sizeof(delayMs));
    if (delayMs > 0 && delayMs <= 60000u) {
        IOSleep(delayMs);
    }

    IOLog("HOUJI USB: starting bring-up (mode=%u delay=%ums)\n", usbMode, delayMs);

    const kern_return_t rcFam = OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBDeviceFamily");
    const kern_return_t rcXdci = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    const kern_return_t rcMux = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBDeviceMux");
    native_usb_stats[21] = static_cast<uint32_t>(rcXdci);
    IOLog("HOUJI USB: kext loads IOUSBDeviceFamily=%#x AppleUSBXDCI=%#x AppleUSBDeviceMux=%#x\n",
          static_cast<unsigned>(rcFam), static_cast<unsigned>(rcXdci), static_cast<unsigned>(rcMux));

    if (rcXdci != KERN_SUCCESS) {
        IOLog("HOUJI USB: AppleUSBXDCI load failed (%#x); aborting\n", static_cast<unsigned>(rcXdci));
        thread_terminate(current_thread());
        return;
    }

    const OSSymbol *xdciSym = OSSymbol::withCString("AppleUSBXDCI");
    const OSMetaClass *meta = xdciSym ? OSMetaClass::getMetaClassWithName(xdciSym) : nullptr;
    OSSafeReleaseNULL(xdciSym);
    const uint32_t metaSize = meta ? meta->getClassSize() : 0u;
    IOLog("HOUJI USB: AppleUSBXDCI meta=%p classSize=%#x (expected 0x2440)\n", meta, metaSize);
    if (!meta || metaSize != 0x2440u) {
        IOLog("HOUJI USB: AppleUSBXDCI ABI mismatch; refusing to register subclass\n");
        thread_terminate(current_thread());
        return;
    }

    if (!houji_dwc3_bring_up()) {
        IOLog("HOUJI USB: hardware bring-up failed at stage=%d (rails=%#x gdsc=%#x/%#x smmu=%#x rep=%#x qmp=%#x id=%#x)\n",
              static_cast<int>(native_usb_stats[0]),
              native_usb_stats[9], native_usb_stats[5], native_usb_stats[6],
              native_usb_stats[7], native_usb_stats[8], native_usb_stats[33], native_usb_stats[1]);
        thread_terminate(current_thread());
        return;
    }

    void *loadHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!loadHandle) {
        IOLog("HOUJI USB: OSMetaClass::preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    houji_dwc3_static_init();
    const OSReturn postRc = OSMetaClass::postModLoad(loadHandle);
    IOLog("HOUJI USB: deferred metaclasses registered postModLoad=%#x\n", static_cast<unsigned>(postRc));
    if (postRc != kOSReturnSuccess) {
        thread_terminate(current_thread());
        return;
    }

    houji_dwc3_publish();
    IOLog("HOUJI USB: publish finished stage=%d start=%u pm=%#x\n",
          static_cast<int>(native_usb_stats[0]), native_usb_stats[19], native_usb_stats[20]);

    if (static_cast<int>(native_usb_stats[0]) == 12) {
        houji_usb_remote_start();
        if (usbMode >= 2u) {
            houji_dwc3_diag(usbMode == 3u);
        }
    }

    thread_terminate(current_thread());
}

}  // namespace

extern "C" void houji_usb_probe(void) {
    uint32_t usbMode = 0u;
    if (!PE_parse_boot_argn("usb", &usbMode, sizeof(usbMode)) || usbMode == 0u) {
        IOLog("HOUJI USB: disabled (boot-arg usb=0 or unset)\n");
        return;
    }
    if (__atomic_exchange_n(&gUsbStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(usbProbeWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(usbMode)), &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        IOLog("HOUJI USB: failed to spawn probe thread\n");
    }
}

extern "C" void *houji_remote_alloc(size_t bytes) {
    return IOMallocData(bytes);
}

extern "C" void houji_remote_free(void *ptr, size_t bytes) {
    if (ptr) IOFreeData(ptr, bytes);
}
