#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>

extern "C" {
void houji_ioblock_static_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
void houji_native_ufs_static_init(void) __asm__("__GLOBAL__sub_I_NativeUfs.cpp");
void houji_native_ramblock_static_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
void houji_torch_static_init(void) __asm__("__GLOBAL__sub_I_HoujiTorch.cpp");
void houji_torch_service_start(void);
void houji_haptics_static_init(void) __asm__("__GLOBAL__sub_I_HoujiHaptics.cpp");
void houji_haptics_service_start(void);
bool houji_native_ufs_start(IOService *provider);
IOService *native_keyevents_allocate(void);
void houji_usb_probe(void);
void houji_iris33_start(void);
void houji_bluetooth_start(void);
void houji_camera_start(void);
void houji_hw_lock(void);
void houji_hw_unlock(void);
extern volatile uint32_t native_ufs_blocks_published;
extern volatile uint32_t native_ufs_publish_done;
extern volatile uint32_t native_ram_block_ready;
extern volatile uint64_t native_ram_block_bytes;
}

static const OSMetaClass *gOriginalBlockStorageMeta = nullptr;

extern "C" const OSMetaClass *native_source_storage_parent(void)
{
    return gOriginalBlockStorageMeta;
}

extern "C" void native_source_storage_start(void)
{
    static bool started = false;
    if (started) {
        return;
    }
    started = true;

    uint32_t probe = 0;
    uint32_t rootMode = 0;
    PE_parse_boot_argn("native-ufs-probe", &probe, sizeof(probe));
    PE_parse_boot_argn("native-ufs-root", &rootMode, sizeof(rootMode));
    if (!probe && !rootMode) {
        return;
    }

    IOLog("HoujiSourceStorage: loading IOStorageFamily and apfs (probe=%u root=%u)\n", probe, rootMode);
    OSReturn rcStorage = OSKext::loadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    OSReturn rcApfs = OSKext::loadKextWithIdentifier("com.apple.filesystems.apfs");
    IOLog("HoujiSourceStorage: load IOStorageFamily=%#x apfs=%#x\n",
          static_cast<unsigned>(rcStorage), static_cast<unsigned>(rcApfs));

    gOriginalBlockStorageMeta = OSMetaClass::getMetaClassWithName(
        OSSymbol::withCStringNoCopy("IOBlockStorageDevice"));
    if (!gOriginalBlockStorageMeta) {
        IOLog("HoujiSourceStorage: IOBlockStorageDevice metaclass missing\n");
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

    void *loadHandle = OSMetaClass::preModLoad("com.apple.iokit.IOStorageFamily");
    if (!loadHandle) {
        IOLog("HoujiSourceStorage: OSMetaClass::preModLoad failed\n");
        return;
    }
    houji_ioblock_static_init();
    houji_native_ufs_static_init();
    houji_native_ramblock_static_init();
    houji_torch_static_init();
    houji_haptics_static_init();
    OSReturn postRc = OSMetaClass::postModLoad(loadHandle);
    IOLog("HoujiSourceStorage: deferred metaclasses registered (postModLoad=%#x)\n",
          static_cast<unsigned>(postRc));
    if (postRc != kOSReturnSuccess) {
        return;
    }

    houji_torch_service_start();
    houji_haptics_service_start();
    IOPlatformExpert *pe = IOService::getPlatform();
    IOService *rootDev = pe ? pe->getProvider() : nullptr;
    if (!rootDev || !OSDynamicCast(IOPlatformExpertDevice, rootDev)) {
        IOLog("HoujiSourceStorage: IOPlatformExpertDevice not found (pe=%p rootDev=%p)\n", pe, rootDev);
        return;
    }

    bool ok = houji_native_ufs_start(rootDev);
    IOLog("HoujiSourceStorage: NativeUfs start ok=%d published=%u\n",
          ok ? 1 : 0, native_ufs_blocks_published);

    // Start NativeRamBlock (carries 100 GiB sparse APFS Data seed backed by UFS persist store)
    if (OSObject *obj = OSMetaClass::allocClassWithName("NativeRamBlock")) {
        IOService *ram = OSDynamicCast(IOService, obj);
        if (ram && ram->init(nullptr)) {
            if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
                if (OSString *ic = OSString::withCString("Apple Fabric")) {
                    proto->setObject("Physical Interconnect", ic);
                    ic->release();
                }
                if (OSString *loc = OSString::withCString("Internal")) {
                    proto->setObject("Physical Interconnect Location", loc);
                    loc->release();
                }
                ram->setProperty("Protocol Characteristics", proto);
                proto->release();
            }
            if (ram->attach(rootDev)) {
                bool ramOk = ram->start(rootDev);
                IOLog("HoujiSourceStorage: NativeRamBlock start ok=%d ready=%u bytes=%llu\n",
                      ramOk ? 1 : 0, native_ram_block_ready,
                      static_cast<unsigned long long>(native_ram_block_bytes));
                if (!ramOk) {
                    ram->detach(rootDev);
                }
            }
        }
        obj->release();
    }

    // Start AppleKeyStore software state service (answers libaks / keybagd when aks=1)
    if (IOService *aks = native_keyevents_allocate()) {
        if (aks->init(nullptr) && aks->attach(rootDev)) {
            bool aksOk = aks->start(rootDev);
            IOLog("HoujiSourceStorage: AppleKeyStore start ok=%d\n", aksOk ? 1 : 0);
            if (!aksOk) {
                aks->detach(rootDev);
            }
        }
        aks->release();
    }

    // Launch SM8650 USB DWC3 device bring-up thread (gated by boot-arg usb=1|2|3)
    houji_usb_probe();

    // Launch SM8650 Iris33 VPU3.3 hardware video codec bring-up thread (boot-arg houji-iris33=0 disables)
    houji_iris33_start();

    // Launch SM8650 WCN7850 Bluetooth bring-up thread (boot-arg houji-bt=0 disables)
    houji_bluetooth_start();

    // Launch SM8650 quad-camera bring-up thread (gated by boot-arg houji-cam=1..5, default 0=off)
    houji_camera_start();

    if (ok && rootMode && !probe) {
        unsigned waited = 0;
        while (waited < 2000 && !__atomic_load_n(&native_ufs_publish_done, __ATOMIC_ACQUIRE)) {
            IOSleep(20);
            waited += 20;
        }
        IOLog("HoujiSourceStorage: post-settle waited=%ums blocks_published=%u publish_done=%u ram_ready=%u\n",
              waited, native_ufs_blocks_published, native_ufs_publish_done, native_ram_block_ready);
    }
}

static volatile uint32_t gHoujiHwSpin = 0;
extern "C" void houji_hw_lock(void) {
    while (__atomic_exchange_n(&gHoujiHwSpin, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}
extern "C" void houji_hw_unlock(void) {
    __atomic_store_n(&gHoujiHwSpin, 0u, __ATOMIC_RELEASE);
}
