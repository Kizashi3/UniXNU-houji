#include "HoujiNativeTouch.h"
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/thread.h>
#include <mach/kmod.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/OSKextLib.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern "C" void thread_deallocate(thread_t);
extern "C" void houji_native_touch_static_init(void) __asm__("__GLOBAL__sub_I_HoujiNativeTouch.cpp");
extern "C" void houji_native_sensors_static_init(void) __asm__("__GLOBAL__sub_I_HoujiNativeSensors.cpp");
extern "C" void houji_pmic_buttons_start(void);
extern "C" void houji_panel_power_start(void);
extern "C" int houji_native_sensors_start(IOService *provider);
extern "C" void houji_dvfs_touch(void);

namespace {

/* The embedded Apple catalogue lacks a digitizer personality for this SPI
 * panel. Use the original event driver only on our device's HID interface. */
constexpr char kTouchPersonality[] =
    "<array><dict>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>IOParentMatch</key><dict>"
        "<key>IOProviderClass</key><string>HoujiNativeTouch</string>"
    "</dict>"
    "<key>HIDDefaultBehavior</key><string></string>"
    "<key>DeviceUsagePairs</key><array><dict>"
        "<key>DeviceUsagePage</key><integer size=\"32\">13</integer>"
        "<key>DeviceUsage</key><integer size=\"32\">4</integer>"
    "</dict></array>"
    "</dict></array>";

bool addTouchPersonality()
{
    auto properties = OSUnserializeXML(kTouchPersonality);
    auto drivers = OSDynamicCast(OSArray, properties);
    const bool added = drivers && gIOCatalogue && gIOCatalogue->addDrivers(drivers, false);
    OSSafeReleaseNULL(properties);
    IOLog("HOUJI-NATIVEHID: digitizer personality added=%d\n", added);
    return added;
}

void logTouchClients(IOService *device)
{
    auto interfaces = device->getClientIterator();
    if (!interfaces) {
        return;
    }
    while (auto child = OSDynamicCast(IOService, interfaces->getNextObject())) {
        IOLog("HOUJI-NATIVEHID: device client=%s\n", child->getMetaClass()->getClassName());
        auto clients = child->getClientIterator();
        if (!clients) {
            continue;
        }
        while (auto service = OSDynamicCast(IOService, clients->getNextObject())) {
            OSObject *sdObj = service->copyProperty("SurfaceDimensions");
            OSDictionary *sd = OSDynamicCast(OSDictionary, sdObj);
            uint32_t sdW = 0, sdH = 0;
            if (sd) {
                if (auto w = OSDynamicCast(OSNumber, sd->getObject("Width"))) sdW = w->unsigned32BitValue();
                if (auto h = OSDynamicCast(OSNumber, sd->getObject("Height"))) sdH = h->unsigned32BitValue();
            }
            OSSafeReleaseNULL(sdObj);
            IOLog("HOUJI-NATIVEHID: interface client=%s HIDServiceSupport=%d SurfaceDimensions=%u,%u\n",
                service->getMetaClass()->getClassName(),
                service->getProperty("HIDServiceSupport") == kOSBooleanTrue,
                sdW, sdH);
        }
        clients->release();
    }
    interfaces->release();
}

constexpr uint8_t kReportID = 3;
constexpr unsigned kContactBytes = 6;
constexpr unsigned kReportBytes = 2 + kContactBytes * kHoujiTouchContacts;

// Touch Screen application; each Finger reports Tip Switch, Confidence,
// Contact Identifier and 16-bit X/Y. The report ends with Contact Count.
#define HOUJI_FINGER_DESC                                                       \
    0x09, 0x22, 0xa1, 0x02,                                                     \
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,     \
    0x09, 0x47, 0x81, 0x02,                                                     \
    0x75, 0x06, 0x95, 0x01, 0x81, 0x03,                                         \
    0x09, 0x51, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x81, 0x02, \
    0x05, 0x01, 0x55, 0x0e, 0x65, 0x11,                                         \
    0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01,                       \
    0x35, 0x00, 0x46, 0x97, 0x02, 0x09, 0x30, 0x81, 0x02,                       \
    0x35, 0x00, 0x46, 0xc2, 0x05, 0x09, 0x31, 0x81, 0x02,                       \
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,                             \
    0x05, 0x0d, 0xc0,

constexpr uint8_t kTouchDescriptor[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, kReportID,
    HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC
    HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC HOUJI_FINGER_DESC
    0x09, 0x54, 0x15, 0x00, 0x25, kHoujiTouchContacts, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xc0,
    /* Report ID 2: Consumer Control (Power 0x30, Volume Up 0xE9, Volume Down 0xEA). */
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x02,
    0x09, 0x30, 0x09, 0xe9, 0x09, 0xea, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x03, 0xc0,
};
#undef HOUJI_FINGER_DESC

struct HoujiStrokePt { uint16_t dtMs; uint16_t x; uint16_t y; uint8_t act; uint8_t pad; };
constexpr unsigned kStrokeCap = 512;
HoujiStrokePt gStrokePts[kStrokeCap];

uint16_t normalize(uint16_t raw, unsigned max)
{
    return (raw < max ? raw : max) * 32767u / max;
}

void writeContact(uint8_t *field, HoujiTouchContact contact, bool down, bool toggleY)
{
    const uint16_t x = normalize(contact.x, 1199);
    uint16_t y = normalize(contact.y, 2669);
    if (down && toggleY) {
        y ^= 1u; /* 1/32767 (~0.027 pt) sub-pixel LSB toggle so IOHIDEventDriver emits Position(0x4) on stationary keepalives */
    }
    field[0] = down ? 3 : 2;
    field[1] = static_cast<uint8_t>((contact.identifier & 0x0f) + 1u);
    field[2] = x;
    field[3] = x >> 8;
    field[4] = y;
    field[5] = y >> 8;
}

} // namespace

class HoujiNativeTouch : public IOHIDDevice {
    OSDeclareDefaultStructors(HoujiNativeTouch)

public:
    bool start(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;
    OSString *newTransportString() const override;
    OSString *newProductString() const override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override;
    void submitFrame(const HoujiTouchContact *contacts, unsigned count, bool isHeartbeat = false);
    void submitHeartbeat();

private:
    IOWorkLoop *loop = nullptr;
    HoujiTouchContact previous[kHoujiTouchContacts] = {};
    unsigned previousCount = 0;
    unsigned reportCount = 0;
    uint32_t moveCount = 0;
    uint32_t dupCount = 0;
    uint32_t hbCount = 0;
    uint8_t stationaryToggle = 0;
    uint64_t strokeStartTicks = 0;
    unsigned strokeLen = 0;
    unsigned strokesLogged = 0;
    bool strokeRecording = false;
};

OSDefineMetaClassAndStructors(HoujiNativeTouch, IOHIDDevice)

bool HoujiNativeTouch::start(IOService *provider)
{
    loop = IOWorkLoop::workLoop();
    return loop && setProperty("Built-In", true) &&
        setProperty("DisplayIntegrated", true) &&
        setProperty("DigitizerCollectionDispatch", true) &&
        setProperty("HIDDefaultBehavior", true) && IOHIDDevice::start(provider);
}

void HoujiNativeTouch::free()
{
    // The base frees its work loop reference and report sources before ours.
    IOWorkLoop *owned = loop;
    IOHIDDevice::free();
    OSSafeReleaseNULL(owned);
}

IOWorkLoop *HoujiNativeTouch::getWorkLoop() const { return loop; }

OSString *HoujiNativeTouch::newTransportString() const { return OSString::withCString("SPI"); }

OSString *HoujiNativeTouch::newProductString() const { return OSString::withCString("Houji Touchscreen"); }

IOReturn HoujiNativeTouch::newReportDescriptor(IOMemoryDescriptor **out) const
{
    if (!out) {
        return kIOReturnBadArgument;
    }
    *out = IOBufferMemoryDescriptor::withBytes(kTouchDescriptor, sizeof(kTouchDescriptor), kIODirectionNone);
    return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

void HoujiNativeTouch::submitFrame(const HoujiTouchContact *contacts, unsigned count, bool isHeartbeat)
{
    if (count > kHoujiTouchContacts || (count == 0 && previousCount == 0)) {
        return;
    }
    if (reportCount == 0 || reportCount == 40) {
        logTouchClients(this);
    }
    bool sameCoords = (count > 0 && count == previousCount);
    if (sameCoords) {
        for (unsigned i = 0; i < count; ++i) {
            if (contacts[i].identifier != previous[i].identifier ||
                contacts[i].x != previous[i].x ||
                contacts[i].y != previous[i].y) {
                sameCoords = false;
                break;
            }
        }
    }
    if (sameCoords) {
        stationaryToggle ^= 1u;
        if (isHeartbeat) {
            hbCount++;
        } else {
            dupCount++;
        }
    } else {
        stationaryToggle = 0;
        if (count > 0) {
            moveCount++;
        }
    }
    /* Only apply sub-pixel dither on explicit heartbeat frames (when enabled via houji-touch-hb>0). */
    const bool toggleY = isHeartbeat && sameCoords && (stationaryToggle != 0);
    uint8_t report[kReportBytes] = {kReportID};
    unsigned slot = 0;
    unsigned active = 0;
    for (unsigned i = 0; i < count; ++i) {
        active |= 1u << (contacts[i].identifier & 0x0f);
        writeContact(report + 1 + kContactBytes * slot++, contacts[i], true, toggleY);
    }
    for (unsigned i = 0; i < previousCount && slot < kHoujiTouchContacts; ++i) {
        if (!(active & (1u << (previous[i].identifier & 0x0f)))) {
            writeContact(report + 1 + kContactBytes * slot++, previous[i], false, false);
        }
    }
    report[kReportBytes - 1] = slot;
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
    IOReturn status = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
    OSSafeReleaseNULL(buffer);
    ++reportCount;
    if (reportCount <= 8 || (status != kIOReturnSuccess && reportCount % 100 == 0)) {
        IOLog("HOUJI-NATIVEHID: report=%u active=%u slots=%u hb=%u status=0x%x\n",
            reportCount, count, slot, isHeartbeat ? 1u : 0u, status);
    } else if ((reportCount % 500u) == 0u) {
        IOLog("HOUJI-NATIVEHID: stats reports=%u moves=%u dups=%u hb=%u\n",
            reportCount, moveCount, dupCount, hbCount);
    }
    if (status == kIOReturnSuccess) {
        /* Record first 4 bottom-edge strokes (y >= 2600) in RAM and dump only after lift-off. */
        if (previousCount == 0 && count > 0 && strokesLogged < 4 && contacts[0].y >= 2600) {
            strokeRecording = true;
            strokeStartTicks = mach_absolute_time();
            strokeLen = 0;
        }
        if (strokeRecording) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - strokeStartTicks, &ns);
            uint32_t ms = static_cast<uint32_t>(ns / 1000000ULL);
            if (strokeLen < kStrokeCap) {
                gStrokePts[strokeLen++] = {
                    static_cast<uint16_t>(ms > 65535u ? 65535u : ms),
                    count > 0 ? contacts[0].x : previous[0].x,
                    count > 0 ? contacts[0].y : previous[0].y,
                    static_cast<uint8_t>(count),
                    0
                };
            }
            if (count == 0) {
                strokeRecording = false;
                strokesLogged++;
                IOLog("HOUJI-STROKE #%u: samples=%u dur_ms=%u\n", strokesLogged, strokeLen, ms);
                /* Dump start (first 8) and tail (last 24) samples so lift-off trajectory & velocity are exact. */
                for (unsigned i = 0; i < strokeLen; ++i) {
                    if (i < 8 || i + 24 >= strokeLen || (i % 8) == 0) {
                        IOLog("HOUJI-STROKE #%u[%u]: t=%ums x=%u y=%u act=%u\n",
                            strokesLogged, i, gStrokePts[i].dtMs, gStrokePts[i].x, gStrokePts[i].y, gStrokePts[i].act);
                    }
                }
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            previous[i] = contacts[i];
        }
        previousCount = count;
    }
}

void HoujiNativeTouch::submitHeartbeat()
{
    if (previousCount == 0 || previousCount > kHoujiTouchContacts) {
        return;
    }
    HoujiTouchContact cur[kHoujiTouchContacts];
    const unsigned count = previousCount;
    for (unsigned i = 0; i < count; ++i) {
        cur[i] = previous[i];
    }
    submitFrame(cur, count, true);
}


static IORegistryEntry *findHoujiEventDriver(IORegistryEntry *parent, unsigned depth)
{
    if (!depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver")) { found = entry; break; }
        if ((found = findHoujiEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}

static void houjiDigitizerPairGuard(void *context, wait_result_t)
{
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned stopAt = 180000;
    for (unsigned ms = 0; ms < stopAt; ms += 5) {
        if (IORegistryEntry *driver = findHoujiEventDriver(device, 4)) {
            OSObject *pVal = driver->copyProperty("PrimaryUsagePage");
            OSObject *uVal = driver->copyProperty("PrimaryUsage");
            OSNumber *pNum = OSDynamicCast(OSNumber, pVal);
            OSNumber *uNum = OSDynamicCast(OSNumber, uVal);
            const bool paired = pNum && uNum && pNum->unsigned32BitValue() == 0x0d && uNum->unsigned32BitValue() == 4;
            OSSafeReleaseNULL(uVal);
            OSSafeReleaseNULL(pVal);
            if (!paired) {
                driver->setProperty("Built-In", kOSBooleanTrue);
                driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
                driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
                driver->setProperty("PrimaryUsage", (unsigned long long)4, 32);
                if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
                    iface->setProperty("Built-In", kOSBooleanTrue);
                    iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
                    iface->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
                    iface->setProperty("PrimaryUsage", (unsigned long long)4, 32);
                }
                IOLog("HOUJI-NATIVEHID: digitizer usage pair published at +%u ms\n", ms);
            }
            IOService *svc = OSDynamicCast(IOService, driver);
            if (stopAt == 180000 && svc && (svc->getState() & kIOServiceRegisteredState) && ms + 10000 < stopAt) {
                stopAt = ms + 10000;
            }
        }
        IOSleep(5);
    }
    thread_terminate(current_thread());
}

static HoujiNativeTouch *touchDevice;
static IOLock *gTouchSubmitLock;

extern "C" int houji_native_touch_start(IOService *provider)
{
    if (!provider) {
        return kIOReturnBadArgument;
    }
    if (touchDevice) {
        return kIOReturnSuccess;
    }
    if (!gTouchSubmitLock) {
        gTouchSubmitLock = IOLockAlloc();
    }
    const kern_return_t hidRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    const kern_return_t drvRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
    IOLog("HOUJI-NATIVEHID: load IOHIDFamily=0x%x IOHIDEventDriver=0x%x\n", unsigned(hidRc), unsigned(drvRc));
    const OSSymbol *deviceName = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *base = deviceName ? OSMetaClass::getMetaClassWithName(deviceName) : nullptr;
    OSSafeReleaseNULL(deviceName);
    if (!base) {
        IOLog("HOUJI-NATIVEHID: original IOHIDDevice metaclass missing\n");
        return kIOReturnNotReady;
    }
    void *registration = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!registration) {
        return kIOReturnNoResources;
    }
    houji_native_touch_static_init();
    houji_native_sensors_static_init();
    const OSReturn registered = OSMetaClass::postModLoad(registration);
    IOLog("HOUJI-NATIVEHID: metaclass registration status=0x%x\n", registered);
    if (registered != kOSReturnSuccess) {
        return registered;
    }
    if (!addTouchPersonality()) {
        return kIOReturnNoResources;
    }
    auto device = OSTypeAlloc(HoujiNativeTouch);
    if (!device) {
        return kIOReturnNoMemory;
    }
    if (!device->init()) {
        IOLog("HOUJI-NATIVEHID: IOHIDDevice init failed\n");
        device->release();
        return kIOReturnUnsupported;
    }
    if (!device->attach(provider)) {
        IOLog("HOUJI-NATIVEHID: IOHIDDevice attach failed\n");
        device->release();
        return kIOReturnUnsupported;
    }
    if (!device->start(provider)) {
        IOLog("HOUJI-NATIVEHID: IOHIDDevice start failed\n");
        device->detach(provider);
        device->release();
        return kIOReturnNotReady;
    }
    touchDevice = device;
    IOLog("HOUJI-NATIVEHID: IOHIDDevice started\n");
    {
        thread_t t = nullptr;
        if (kernel_thread_start(houjiDigitizerPairGuard, device, &t) == KERN_SUCCESS) {
            thread_deallocate(t);
        }
    }
    houji_panel_power_start();
    houji_native_sensors_start(provider);
    houji_pmic_buttons_start();
    return kIOReturnSuccess;
}

extern "C" IOReturn houji_native_touch_consumer_report(uint8_t mask)
{
    if (!touchDevice) {
        return kIOReturnNotReady;
    }
    const uint8_t report[2] = {2, mask};
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(
        report, sizeof(report), kIODirectionNone);
    if (!buffer) {
        return kIOReturnNoMemory;
    }
    if (gTouchSubmitLock) IOLockLock(gTouchSubmitLock);
    const IOReturn status = touchDevice->handleReport(buffer, kIOHIDReportTypeInput, 0);
    if (gTouchSubmitLock) IOLockUnlock(gTouchSubmitLock);
    buffer->release();
    return status;
}

extern "C" void houji_native_touch_report(const uint8_t *frame, unsigned size)
{
    if (!touchDevice) {
        return;
    }
    HoujiTouchContact contacts[kHoujiTouchContacts] = {};
    unsigned count = 0;
    if (decodeHoujiTouchReport(frame, size, contacts, count)) {
        if (count > 0) {
            houji_dvfs_touch();
        }
        if (gTouchSubmitLock) IOLockLock(gTouchSubmitLock);
        touchDevice->submitFrame(contacts, count);
        if (gTouchSubmitLock) IOLockUnlock(gTouchSubmitLock);
    }
}

extern "C" IOReturn houji_native_touch_inject(const HoujiTouchContact *contacts, unsigned count)
{
    if (!touchDevice) {
        return kIOReturnNotReady;
    }
    if (count > kHoujiTouchContacts || (count > 0 && !contacts)) {
        return kIOReturnBadArgument;
    }
    if (count > 0) {
        houji_dvfs_touch();
    }
    if (gTouchSubmitLock) IOLockLock(gTouchSubmitLock);
    touchDevice->submitFrame(contacts, count);
    if (gTouchSubmitLock) IOLockUnlock(gTouchSubmitLock);
    return kIOReturnSuccess;
}

extern "C" void houji_native_touch_heartbeat(void)
{
    if (touchDevice) {
        if (gTouchSubmitLock) IOLockLock(gTouchSubmitLock);
        touchDevice->submitHeartbeat();
        if (gTouchSubmitLock) IOLockUnlock(gTouchSubmitLock);
    }
}

extern "C" void houji_native_touch_release()
{
    if (touchDevice) {
        if (gTouchSubmitLock) IOLockLock(gTouchSubmitLock);
        touchDevice->submitFrame(nullptr, 0);
        if (gTouchSubmitLock) IOLockUnlock(gTouchSubmitLock);
    }
}
