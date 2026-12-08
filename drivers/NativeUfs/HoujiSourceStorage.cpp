// SPDX-License-Identifier: BSD-2-Clause-Patent
// Houji arm64e deferred IOBlockStorageDevice adapter & NativeUfs launcher.

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

extern "C" {
void houji_ioblock_static_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
void houji_native_ufs_static_init(void) __asm__("__GLOBAL__sub_I_NativeUfs.cpp");
bool houji_native_ufs_start(IOService *platformDevice);
extern volatile uint32_t native_ufs_blocks_published;
}

static const OSMetaClass *gOriginalBlockStorageMeta = nullptr;

extern "C" const OSMetaClass *
native_source_storage_parent(void)
{
    return gOriginalBlockStorageMeta;
}

extern "C" void
native_source_storage_start(void)
{
    static bool started = false;
    if (started) {
        return;
    }
    started = true;

    unsigned probe = 0, rootMode = 0;
    PE_parse_boot_argn("native-ufs-probe", &probe, sizeof(probe));
    PE_parse_boot_argn("native-ufs-root", &rootMode, sizeof(rootMode));
    if (!probe && !rootMode) {
        IOLog("HoujiSourceStorage: disabled (pass native-ufs-probe=16 or native-ufs-root=1)\n");
        return;
    }

    IOLog("HoujiSourceStorage: loading IOStorageFamily and apfs (probe=%u root=%u)\n", probe, rootMode);
    OSReturn rcStorage = OSKext::loadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    OSReturn rcApfs = OSKext::loadKextWithIdentifier("com.apple.filesystems.apfs");
    IOLog("HoujiSourceStorage: load IOStorageFamily=%#x apfs=%#x\n",
          static_cast<unsigned>(rcStorage), static_cast<unsigned>(rcApfs));

    const OSSymbol *sym = OSSymbol::withCString("IOBlockStorageDevice");
    if (!sym) {
        IOLog("HoujiSourceStorage: failed to create IOBlockStorageDevice symbol\n");
        return;
    }
    gOriginalBlockStorageMeta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    if (!gOriginalBlockStorageMeta) {
        IOLog("HoujiSourceStorage: prelinked IOBlockStorageDevice metaclass not found\n");
        return;
    }

    const unsigned prelinkedSize = gOriginalBlockStorageMeta->getClassSize();
    const unsigned headerSize = static_cast<unsigned>(sizeof(IOBlockStorageDevice));
    IOLog("HoujiSourceStorage: IOBlockStorageDevice meta=%p prelinkedSize=%u headerSize=%u\n",
          gOriginalBlockStorageMeta, prelinkedSize, headerSize);
    if (prelinkedSize != headerSize) {
        IOLog("HoujiSourceStorage: ABI SIZE MISMATCH (%u != %u); refusing to register block device\n",
              prelinkedSize, headerSize);
        return;
    }

    void *loadHandle = OSMetaClass::preModLoad("com.unixnu.driver.HoujiSourceStorage");
    if (!loadHandle) {
        IOLog("HoujiSourceStorage: OSMetaClass::preModLoad failed\n");
        return;
    }
    houji_ioblock_static_init();
    houji_native_ufs_static_init();
    OSReturn postRc = OSMetaClass::postModLoad(loadHandle);
    IOLog("HoujiSourceStorage: deferred metaclasses registered (postModLoad=%#x)\n",
          static_cast<unsigned>(postRc));
    if (postRc != kOSReturnSuccess) {
        return;
    }

    IOPlatformExpert *pe = IOService::getPlatform();
    IOService *rootDev = pe ? pe->getProvider() : nullptr;
    if (!rootDev || !OSDynamicCast(IOPlatformExpertDevice, rootDev)) {
        IOLog("HoujiSourceStorage: IOPlatformExpertDevice not found (pe=%p rootDev=%p)\n", pe, rootDev);
        return;
    }

    bool ok = houji_native_ufs_start(rootDev);
    IOLog("HoujiSourceStorage: NativeUfs start ok=%d published=%u\n",
          ok ? 1 : 0, native_ufs_blocks_published);
    if (ok && rootMode && !probe) {
        IOSleep(2000);
        IOLog("HoujiSourceStorage: post-settle blocks_published=%u\n", native_ufs_blocks_published);
    }
}
