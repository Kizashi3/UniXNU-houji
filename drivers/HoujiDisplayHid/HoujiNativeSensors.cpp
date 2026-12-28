// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (SM8650) virtual IOHIDDevice + AppleEmbeddedHIDEventService sensor suite for iOS 18.6.2 (22G100):
// Publishes 6 dedicated IOHIDDevice instances so locationd (CoreMotion CLIoHidInterface)
// and backboardd (BKAccelerometerInterface / BKHIDProximityEventProcessor / BKOrientationManager)
// match each sensor by its exact {PrimaryUsagePage, PrimaryUsage} pair, with IOProbeScore=9000
// ensuring kernel IOHIDEventDriver (not DriverKit AppleUserHIDEventDriver) attaches to all 6:
//   1. Accelerometer: Primary {0xFF00, 0x03}
//        - Report 1 (7B): 3D Accelerometer (0x20: 0x0453..0x0455, exp -3 = milli-g)
//   2. Gyroscope: Primary {0xFF00, 0x09}
//        - Report 1 (7B): 3D Gyrometer (0x20: 0x0457..0x0459, exp -2 = 0.01 deg/s)
//   3. Compass / Magnetometer: Primary {0xFF00, 0x01}
//        - Report 1 (7B): 3D Compass (0x20: 0x0485..0x0487, exp -1 = 0.1 uT)
//   4. Proximity: HoujiNativeProx : public AppleEmbeddedHIDEventService, Primary {0xFF00, 0x08}, Placement=1 (top)
//        - Directly dispatches kIOHIDEventTypeProximity (0x0E) with mask 0x40 (Receiver, bit 6)
//          so backboardd BKHIDProximityEventProcessor (& 0x440 -> ubfx #6) blanks/unblanks screen during calls.
//   5. DeviceOrientation: Primary {0x0020, 0x008A}
//        - Report 1 (10B): Orientation bitmask (0xFF0C: 0x64..0x6A) + child VendorMessage
//          (0xFF00:0x23 -> 0xFF15:0x0002, 8B monotonic timestamp) required by iOS 18 CoreMotion
//          so backboardd/SpringBoard accept transitions without "Skipping stale orientation @ 0".
//   6. DeviceMotionService: Primary {0xFF0C, 0x0004} (PrimaryVendorUsages=[0xFF0C0004])
//        - Report 1 (101B): 100-byte CMDeviceMotionReportV2 fused at 50Hz by a pure-integer Q16
//          9-axis Mahony complementary filter + finite-angle gyro-coupled 3x3 RLS hard-iron solver
//          (zero FPU, immune to mirror-image Z-bias flips & magnetic transients).
//   7. AmbientLightSensor: HoujiNativeAls : public AppleEmbeddedHIDEventService, Primary {0xFF00, 0x04}
//        - Built-In=true, Placement=1 (Front), Orientation=1: dispatches native
//          kIOHIDEventTypeAmbientLightSensor (0x0C) events directly into backboardd CoreBrightness
//          (CBABModuleiOS / AABC) so Control Center slider tracks auto-brightness and manual slider
//          adjustments work natively.
// Also handles Raise-to-Wake (tilt-up while blanked -> power wake).
#include "HoujiNativeSensors.h"
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/AppleEmbeddedHIDEventService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSUnserialize.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <libkern/c++/OSMetaClass.h>
#include <string.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void houji_native_sensors_static_init(void) __asm__("__GLOBAL__sub_I_HoujiNativeSensors.cpp");
extern "C" int houji_panel_is_blank(void);
extern "C" void houji_panel_als_update(uint32_t lux);
extern "C" void houji_cpu_hotplug_wake_hint(void);
extern "C" IOReturn houji_native_touch_consumer_report(uint8_t mask);

namespace {

/* High IOProbeScore (9000) ensures kernel IOHIDEventDriver always attaches to all 6
 * sensor IOHIDDevices rather than DriverKit AppleUserHIDEventDriver. */
constexpr char kSensorsPersonality[] =
    "<array><dict>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>IOProbeScore</key><integer size=\"32\">9000</integer>"
    "<key>IOParentMatch</key><dict>"
        "<key>IOProviderClass</key><string>HoujiNativeSensors</string>"
    "</dict>"
    "<key>HIDDefaultBehavior</key><string></string>"
    "<key>DeviceUsagePairs</key><array>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">65280</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">3</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">65280</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">9</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">65280</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">1</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">65280</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">8</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">32</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">138</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">65292</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">4</integer></dict>"
    "</array>"
    "</dict></array>";

/* 1. Accelerometer ({0xFF00, 0x03}): 3x int16 in milli-g (Unit Exponent -3). */
const uint8_t kDescAccel[] = {
    0x06, 0x00, 0xFF, 0x09, 0x03, 0xA1, 0x01,
      0x05, 0x20, 0x09, 0x73, 0xA1, 0x02,
        0x85, 0x01,
        0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,
        0x55, 0x0D, 0x75, 0x10, 0x95, 0x03,
        0x0A, 0x53, 0x04, 0x0A, 0x54, 0x04, 0x0A, 0x55, 0x04,
        0x81, 0x02,
      0xC0,
    0xC0,
};

/* 2. Gyroscope ({0xFF00, 0x09}): 3x int16 in 0.01 deg/s (Unit Exponent -2). */
const uint8_t kDescGyro[] = {
    0x06, 0x00, 0xFF, 0x09, 0x09, 0xA1, 0x01,
      0x05, 0x20, 0x09, 0x76, 0xA1, 0x02,
        0x85, 0x01,
        0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,
        0x55, 0x0E, 0x75, 0x10, 0x95, 0x03,
        0x0A, 0x57, 0x04, 0x0A, 0x58, 0x04, 0x0A, 0x59, 0x04,
        0x81, 0x02,
      0xC0,
    0xC0,
};

/* 3. Compass / Magnetometer ({0xFF00, 0x01}): 3x int16 in 0.1 uT (Unit Exponent -1). */
const uint8_t kDescCompass[] = {
    0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01,
      0x05, 0x20, 0x09, 0x83, 0xA1, 0x02,
        0x85, 0x01,
        0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,
        0x55, 0x0F, 0x75, 0x10, 0x95, 0x03,
        0x0A, 0x85, 0x04, 0x0A, 0x86, 0x04, 0x0A, 0x87, 0x04,
        0x81, 0x02,
      0xC0,
    0xC0,
};

/* 5. DeviceOrientation ({0x0020, 0x008A}): 7-bit orientation bitmask (0xFF0C: 0x64..0x6A) + 1 pad bit
 *    + Physical child VendorMessage (0xFF00:0x23 -> 0xFF15:0x0002, 8B monotonic timestamp). */
const uint8_t kDescOrient[] = {
    0x05, 0x20, 0x0A, 0x8A, 0x00, 0xA1, 0x01,
      0x85, 0x01,
      0x06, 0x0C, 0xFF,
      0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x07,
      0x19, 0x64, 0x29, 0x6A,
      0x81, 0x02,
      0x75, 0x01, 0x95, 0x01, 0x81, 0x03,
      0x06, 0x00, 0xFF, 0x09, 0x23, 0xA1, 0x00,
        0x06, 0x15, 0xFF, 0x09, 0x02,
        0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x08,
        0x81, 0x02,
      0xC0,
    0xC0,
};

/* 6. DeviceMotionService ({0xFF0C, 0x0004}): 100-byte CMDeviceMotionReportV2 Physical VendorMessage. */
const uint8_t kDescDevMotion[] = {
    0x06, 0x0C, 0xFF, 0x09, 0x04, 0xA1, 0x01,
      0x85, 0x01,
      0x06, 0x00, 0xFF, 0x09, 0x23, 0xA1, 0x00,
        0x06, 0x0C, 0xFF, 0x09, 0x04,
        0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x64,
        0x81, 0x02,
      0xC0,
    0xC0,
};

enum SensorDevIdx {
    DEV_ACCEL     = 0,
    DEV_GYRO      = 1,
    DEV_COMPASS   = 2,
    DEV_ORIENT    = 3,
    DEV_DEVMOTION = 4,
    DEV_COUNT     = 5,
};

struct SensorSpec {
    const char    *name;
    uint32_t       usagePage;
    uint32_t       usage;
    uint32_t       productId;
    uint32_t       reportIntervalUs;
    uint32_t       placement;          /* 0 = omit */
    uint32_t       primaryVendorUsage; /* (usagePage << 16) | usage */
    const uint8_t *desc;
    size_t         descLen;
};

constexpr SensorSpec kSpecs[DEV_COUNT] = {
    { "Houji Accelerometer", 0xFF00u, 0x0003u, 0x4853u, 20000u, 0u, 0u,          kDescAccel,     sizeof kDescAccel     },
    { "Houji Gyroscope",     0xFF00u, 0x0009u, 0x4854u, 20000u, 0u, 0u,          kDescGyro,      sizeof kDescGyro      },
    { "Houji Compass",       0xFF00u, 0x0001u, 0x4855u, 40000u, 0u, 0u,          kDescCompass,   sizeof kDescCompass   },
    { "Houji Orientation",   0x0020u, 0x008Au, 0x4857u,     0u, 0u, 0u,          kDescOrient,    sizeof kDescOrient    },
    { "Houji DeviceMotion",  0xFF0Cu, 0x0004u, 0x4858u, 40000u, 0u, 0xFF0C0004u, kDescDevMotion, sizeof kDescDevMotion },
};

uint32_t gLastAlsLux = 100u;
uint8_t  gLastProx = 0xffu;

} // namespace

class HoujiNativeSensors : public IOHIDDevice {
    OSDeclareDefaultStructors(HoujiNativeSensors)
    const SensorSpec *fSpec = nullptr;
    IOLock *fLock = nullptr;
    IOBufferMemoryDescriptor *fBuf = nullptr;
public:
    void setSpec(const SensorSpec *spec) { fSpec = spec; }
    bool handleStart(IOService *provider) override;
    OSString *newTransportString() const override;
    OSString *newManufacturerString() const override;
    OSString *newProductString() const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    OSNumber *newPrimaryUsagePageNumber() const override;
    OSNumber *newPrimaryUsageNumber() const override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
    void sendReport(const uint8_t *data, size_t len);
};

OSDefineMetaClassAndStructors(HoujiNativeSensors, IOHIDDevice)

bool HoujiNativeSensors::handleStart(IOService *provider) {
    if (!fSpec || !IOHIDDevice::handleStart(provider)) return false;
    fBuf = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionOut);
    fLock = IOLockAlloc();
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("HIDDefaultBehavior", "");
    if (fSpec->reportIntervalUs) setProperty("ReportInterval", (uint64_t)fSpec->reportIntervalUs, 32);
    if (fSpec->placement) setProperty("Placement", (uint64_t)fSpec->placement, 32);
    if (fSpec->primaryVendorUsage) {
        if (OSArray *vu = OSArray::withCapacity(1)) {
            if (OSNumber *n = OSNumber::withNumber(fSpec->primaryVendorUsage, 32)) {
                vu->setObject(n);
                n->release();
            }
            setProperty("PrimaryVendorUsages", vu);
            setProperty("PrimaryVendorEvents", vu);
            vu->release();
        }
    }
    return fBuf && fLock;
}

OSString *HoujiNativeSensors::newTransportString() const    { return OSString::withCString("SPI"); }
OSString *HoujiNativeSensors::newManufacturerString() const { return OSString::withCString("Apple Inc."); }
OSString *HoujiNativeSensors::newProductString() const      { return OSString::withCString(fSpec ? fSpec->name : "Houji Sensors"); }
OSNumber *HoujiNativeSensors::newVendorIDNumber() const     { return OSNumber::withNumber(0x05ACu, 32); }
OSNumber *HoujiNativeSensors::newProductIDNumber() const    { return OSNumber::withNumber(fSpec ? fSpec->productId : 0x4853u, 32); }
OSNumber *HoujiNativeSensors::newPrimaryUsagePageNumber() const { return OSNumber::withNumber(fSpec ? fSpec->usagePage : 0xFF00u, 32); }
OSNumber *HoujiNativeSensors::newPrimaryUsageNumber() const     { return OSNumber::withNumber(fSpec ? fSpec->usage : 0x0003u, 32); }

IOReturn HoujiNativeSensors::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor || !fSpec) return kIOReturnBadArgument;
    auto *d = IOBufferMemoryDescriptor::withBytes(fSpec->desc, fSpec->descLen, kIODirectionOut);
    if (!d) return kIOReturnNoMemory;
    *descriptor = d;
    return kIOReturnSuccess;
}

void HoujiNativeSensors::sendReport(const uint8_t *data, size_t len) {
    if (!fLock || !fBuf || !data || len == 0 || len > 128) return;
    IOLockLock(fLock);
    memcpy(fBuf->getBytesNoCopy(), data, len);
    fBuf->setLength(len);
    handleReport(fBuf, kIOHIDReportTypeInput);
    IOLockUnlock(fLock);
}

/* Native AppleEmbeddedHIDEventService subclass for Ambient Light Sensor ({0xFF00, 0x04}).
 * Directly dispatches kIOHIDEventTypeAmbientLightSensor (0x0C) events to backboardd CoreBrightness
 * (CBABModuleiOS / AABC) and answers synchronous copyEvent() polls on display wake. */
class HoujiNativeAls : public AppleEmbeddedHIDEventService {
    OSDeclareDefaultStructors(HoujiNativeAls)
    uint32_t fReportIntervalUs = 200000u;
    uint32_t fLastDispatchedLux = 0xffffffffu;
    uint64_t fLastDispatchNs = 0;
    uint32_t fDispatchCount = 0;
    bool fSuspended = false;
public:
    bool handleStart(IOService *provider) override;
    UInt32 getPrimaryUsagePage() override { return 0xFF00u; }
    UInt32 getPrimaryUsage() override { return 0x04u; }
    IOHIDOrientationType getOrientation() override { return 1u; }
    IOHIDPlacementType getPlacement() override { return 1u; }
    UInt32 getReportInterval() override { return fReportIntervalUs; }
    IOReturn setProperties(OSObject *properties) override;
    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = 0, IOOptionBits options = 0) override;
    void primeWake(uint32_t lux, const char *why);
    void dispatchLux(uint32_t lux, uint64_t nowNanosec);
};

OSDefineMetaClassAndStructors(HoujiNativeAls, AppleEmbeddedHIDEventService)

bool HoujiNativeAls::handleStart(IOService *provider) {
    if (!AppleEmbeddedHIDEventService::handleStart(provider)) return false;
    setProperty("Built-In", true);
    static const char *const kStrK[] = { "Transport", "Manufacturer", "Product" };
    static const char *const kStrV[] = { "SPI", "Apple Inc.", "Houji AmbientLight" };
    for (int i = 0; i < 3; ++i) setProperty(kStrK[i], kStrV[i]);
    const struct { const char *k; uint32_t v; } kNum[] = {
        { "VendorID", 0x05ACu }, { "ProductID", 0x4859u }, { "VersionNumber", 0x0100u },
        { "PrimaryUsagePage", 0xFF00u }, { "PrimaryUsage", 0x04u },
        { "Orientation", 1u }, { "Placement", 1u }, { "ReportInterval", fReportIntervalUs },
    };
    for (unsigned i = 0; i < sizeof(kNum) / sizeof(kNum[0]); ++i) setProperty(kNum[i].k, (uint64_t)kNum[i].v, 32);
    return true;
}

IOReturn HoujiNativeAls::setProperties(OSObject *properties) {
    bool wantPrime = false;
    if (OSDictionary *dict = OSDynamicCast(OSDictionary, properties)) {
        if (OSNumber *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"))) {
            uint32_t us = ri->unsigned32BitValue();
            if (us == 0u) {
                fSuspended = true;
                fReportIntervalUs = 0u;
                setProperty("ReportInterval", (uint64_t)0u, 32);
            } else {
                if (us < 50000u) us = 50000u;
                if (us > 2000000u) us = 2000000u;
                if (fSuspended || us <= 50000u) wantPrime = true;
                fSuspended = false;
                fReportIntervalUs = us;
                setProperty("ReportInterval", fReportIntervalUs, 32);
            }
        }
    }
    IOReturn ret = AppleEmbeddedHIDEventService::setProperties(properties);
    if (wantPrime) {
        primeWake(gLastAlsLux, "ri");
    }
    return ret;
}

void HoujiNativeAls::primeWake(uint32_t lux, const char *why) {
    uint64_t now = mach_absolute_time();
    fLastDispatchedLux = lux;
    fLastDispatchNs = 0; /* allow normal samples after grace window */
    fDispatchCount++;
    dispatchAmbientLightSensorEvent(now, lux, 0u, 0u, 0u, 0u, 0u);
    IOLog("HOUJI-ALS-HID wake-prime(%s) #%u: lux=%u ri=%uus\n", why, fDispatchCount, lux, fReportIntervalUs);
}

IOHIDEvent *HoujiNativeAls::copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) {
    (void)matching;
    (void)options;
    if (type == 12u) { /* kIOHIDEventTypeAmbientLightSensor */
        return IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), gLastAlsLux, 0u, 0u, 0u, 0u, 0u);
    }
    return nullptr;
}

void HoujiNativeAls::dispatchLux(uint32_t lux, uint64_t nowNanosec) {
    uint64_t minIntervalNs = (uint64_t)fReportIntervalUs * 1000ULL;
    if (minIntervalNs < 100000000ULL) minIntervalNs = 100000000ULL; /* >= 100ms */
    if (minIntervalNs > 1000000000ULL) minIntervalNs = 1000000000ULL; /* <= 1s */
    uint64_t dtNs = (fLastDispatchNs && nowNanosec > fLastDispatchNs) ? (nowNanosec - fLastDispatchNs) : minIntervalNs;
    if (fLastDispatchedLux != 0xffffffffu && dtNs < minIntervalNs) {
        /* Allow early dispatch only on large (>25% or >=10 lux) step changes after 100ms. */
        uint32_t diff = (lux > fLastDispatchedLux) ? (lux - fLastDispatchedLux) : (fLastDispatchedLux - lux);
        if (dtNs < 100000000ULL || (diff < 10u && diff * 4u < fLastDispatchedLux + 4u)) {
            return;
        }
    }
    fLastDispatchedLux = lux;
    fLastDispatchNs = nowNanosec;
    fDispatchCount++;
    dispatchAmbientLightSensorEvent(mach_absolute_time(), lux, 0u, 0u, 0u, 0u, 0u);
    if (fDispatchCount <= 12u || (fDispatchCount % 40u) == 0u) {
        IOLog("HOUJI-ALS-HID #%u: lux=%u ri=%uus\n", fDispatchCount, lux, fReportIntervalUs);
    }
}

/* Native AppleEmbeddedHIDEventService subclass for Proximity Sensor ({0xFF00, 0x08}).
 * IOHIDEventDriver::handleProximityReport hardcodes kIOHIDProximityDetectionLargeBodyContact (0x01),
 * which iOS 18 backboardd BKHIDProximityEventProcessor masks out (& 0x440 -> bit 6 Receiver = 0x40).
 * Dispatching directly via AppleEmbeddedHIDEventService::dispatchProximityEvent supplies exact
 * Receiver mask 0x40 so in-call ear cover blanks the display and disables touch natively. */
class HoujiNativeProx : public AppleEmbeddedHIDEventService {
    OSDeclareDefaultStructors(HoujiNativeProx)
    static constexpr uint32_t kProxMaskReceiver = 0x40u; /* bit 6: Receiver */
    uint32_t fDetectionMode = 0u;
    uint32_t fDispatchCount = 0u;
public:
    bool handleStart(IOService *provider) override;
    UInt32 getPrimaryUsagePage() override { return 0xFF00u; }
    UInt32 getPrimaryUsage() override { return 0x08u; }
    IOHIDOrientationType getOrientation() override { return 1u; }
    IOHIDPlacementType getPlacement() override { return 1u; }
    IOReturn setProperties(OSObject *properties) override;
    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = 0, IOOptionBits options = 0) override;
    bool isActiveMode() const { return fDetectionMode == 2u; }
    void dispatchProx(uint8_t near);
};

OSDefineMetaClassAndStructors(HoujiNativeProx, AppleEmbeddedHIDEventService)

bool HoujiNativeProx::handleStart(IOService *provider) {
    if (!AppleEmbeddedHIDEventService::handleStart(provider)) return false;
    setProperty("Built-In", true);
    static const char *const kStrK[] = { "Transport", "Manufacturer", "Product" };
    static const char *const kStrV[] = { "SPI", "Apple Inc.", "Houji Proximity" };
    for (int i = 0; i < 3; ++i) setProperty(kStrK[i], kStrV[i]);
    const struct { const char *k; uint32_t v; } kNum[] = {
        { "VendorID", 0x05ACu }, { "ProductID", 0x4856u }, { "VersionNumber", 0x0100u },
        { "PrimaryUsagePage", 0xFF00u }, { "PrimaryUsage", 0x08u },
        { "Orientation", 1u }, { "Placement", 1u },
    };
    for (unsigned i = 0; i < sizeof(kNum) / sizeof(kNum[0]); ++i) setProperty(kNum[i].k, (uint64_t)kNum[i].v, 32);
    return true;
}

IOReturn HoujiNativeProx::setProperties(OSObject *properties) {
    if (OSDictionary *dict = OSDynamicCast(OSDictionary, properties)) {
        OSNumber *dm = OSDynamicCast(OSNumber, dict->getObject("DetectionMode"));
        if (!dm) dm = OSDynamicCast(OSNumber, dict->getObject("ProxDetectionMode"));
        if (!dm) dm = OSDynamicCast(OSNumber, dict->getObject("ProximityDetectionMode"));
        if (dm) {
            uint32_t mode = dm->unsigned32BitValue();
            uint32_t prev = fDetectionMode;
            fDetectionMode = mode;
            setProperty("DetectionMode", (uint64_t)mode, 32);
            if (mode != prev) {
                IOLog("HOUJI-PROX-HID: DetectionMode %u -> %u (near=%u)\n", prev, mode, (unsigned)(gLastProx == 1u));
            }
            /* If call enters active detection (mode 2) while sensor is already covered, re-emit immediately. */
            if (mode == 2u && prev != 2u && gLastProx == 1u) {
                dispatchProx(1u);
            }
        }
    }
    return AppleEmbeddedHIDEventService::setProperties(properties);
}

IOHIDEvent *HoujiNativeProx::copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) {
    (void)matching;
    (void)options;
    if (type == 14u) { /* kIOHIDEventTypeProximity */
        uint32_t near = (gLastProx == 1u) ? 1u : 0u;
        return IOHIDEvent::proximityEvent(mach_absolute_time(), near ? kProxMaskReceiver : 0u, near, 0u);
    }
    return nullptr;
}

void HoujiNativeProx::dispatchProx(uint8_t near) {
    uint32_t mask = near ? kProxMaskReceiver : 0u;
    fDispatchCount++;
    dispatchProximityEvent(mach_absolute_time(), mask, near ? 1u : 0u, 0u);
    IOLog("HOUJI-PROX-HID #%u: near=%u mask=0x%x mode=%u\n", fDispatchCount, (unsigned)near, mask, fDetectionMode);
}

namespace {

HoujiNativeSensors *gDevs[DEV_COUNT] = { nullptr, nullptr, nullptr, nullptr, nullptr };
HoujiNativeAls *gAlsSvc = nullptr;
HoujiNativeProx *gProxSvc = nullptr;
uint8_t gLastOrient = 0;         /* 1..6 (Portrait..FaceDown) */
uint8_t gCandOrient = 0;
uint64_t gCandSinceNs = 0;
uint64_t gOrientLastTs = 0;
bool gWasFlatOrDown = false;
bool gPrevBlank = false;
bool gHaveAccelLp = false;
int32_t gAccelLpX = 0, gAccelLpY = -1000, gAccelLpZ = 0;
uint64_t gAccelLpLastNs = 0;
uint64_t gBlankedAtNs = 0;
uint64_t gRestSinceNs = 0;
uint64_t gRaiseSinceNs = 0;
uint64_t gLastRtwNs = 0;
volatile uint64_t gLastRtwWakeNs = 0;
volatile uint64_t gLastPowerBtnNs = 0;
uint64_t gProxUncoverNs = 0;
uint32_t gRtwEnabled = 1u;
int32_t gLastAx = 0, gLastAy = -1000, gLastAz = 0;
int32_t gPrevAx = 0, gPrevAy = -1000, gPrevAz = 0;
int32_t gLastGx = 0, gLastGy = 0, gLastGz = 0;
bool gHaveAccel = false;
uint32_t gCntAccel = 0, gCntGyro = 0, gCntMag = 0, gCntProx = 0, gCntAls = 0, gCntDm = 0;
int32_t gLastHeadingDeg = -1;

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

int16_t clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

void put16(uint8_t *p, int16_t v)  { memcpy(p, &v, 2); }
void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* Pure-integer IEEE-754 float32 encoder from signed Q16 fixed-point (val = q16 / 65536.0). */
__attribute__((noinline)) void putF32Q16(uint8_t *p, int64_t q16);
__attribute__((noinline)) uint32_t q16ToFloat32(int64_t q16) {
    if (q16 == 0) return 0u;
    uint32_t sign = 0u;
    uint64_t mag;
    if (q16 < 0) {
        sign = 0x80000000u;
        mag = (uint64_t)(-q16);
    } else {
        mag = (uint64_t)q16;
    }
    int msb = 63 - __builtin_clzll(mag);
    int exp = 111 + msb; /* 127 + (msb - 16) */
    if (exp <= 0) return sign;
    if (exp >= 255) return sign | 0x7f800000u;
    uint32_t mant;
    if (msb >= 23) {
        mant = (uint32_t)((mag >> (msb - 23)) & 0x7fffffu);
    } else {
        mant = (uint32_t)((mag << (23 - msb)) & 0x7fffffu);
    }
    return sign | ((uint32_t)exp << 23) | mant;
}

__attribute__((noinline)) void putF32Q16(uint8_t *p, int64_t q16) { put32(p, q16ToFloat32(q16)); }

uint64_t isqrt64(uint64_t n) {
    if (n == 0) return 0;
    uint64_t res = 0;
    uint64_t bit = 1ULL << 62;
    while (bit > n) bit >>= 2;
    while (bit != 0) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* Normalize 3D vector into Q16 unit vector (norm = 65536). Returns false if degenerate. */
bool norm3Q16(int64_t x, int64_t y, int64_t z, int64_t &ox, int64_t &oy, int64_t &oz) {
    while (x > 1000000 || x < -1000000 || y > 1000000 || y < -1000000 || z > 1000000 || z < -1000000) {
        x >>= 4; y >>= 4; z >>= 4;
    }
    uint64_t sq = (uint64_t)(x * x) + (uint64_t)(y * y) + (uint64_t)(z * z);
    if (sq == 0) return false;
    uint64_t len = isqrt64(sq << 16); /* len in Q8 */
    if (len == 0) return false;
    ox = (x << 24) / (int64_t)len;
    oy = (y << 24) / (int64_t)len;
    oz = (z << 24) / (int64_t)len;
    return true;
}

/* Pure-integer atan2(y, x) returning degrees in [0, 360) as Q16 fixed-point (<0.1 deg error). */
int64_t iatan2DegQ16(int64_t y, int64_t x) {
    if (x == 0 && y == 0) return 0;
    int64_t ax = x < 0 ? -x : x;
    int64_t ay = y < 0 ? -y : y;
    int64_t mn = ax < ay ? ax : ay;
    int64_t mx = ax < ay ? ay : ax;
    int64_t r = (mn << 16) / mx;
    int64_t t1 = 917504LL + ((251003LL * r) >> 16);
    int64_t t2 = ((r - 65536LL) * t1) >> 16;
    int64_t deg = (r * (2949120LL - t2)) >> 16;
    if (ay > ax) deg = (90LL << 16) - deg;
    if (x < 0)   deg = (180LL << 16) - deg;
    if (y < 0)   deg = -deg;
    if (deg < 0) deg += (360LL << 16);
    if (deg >= (360LL << 16)) deg -= (360LL << 16);
    return deg;
}

void qToMatQ16(const int64_t q[4], int64_t R[3][3]) {
    const int64_t kOne = 65536LL;
    int64_t qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    int64_t xx = (qx * qx) >> 16, yy = (qy * qy) >> 16, zz = (qz * qz) >> 16;
    int64_t xy = (qx * qy) >> 16, xz = (qx * qz) >> 16, yz = (qy * qz) >> 16;
    int64_t wx = (qw * qx) >> 16, wy = (qw * qy) >> 16, wz = (qw * qz) >> 16;
    R[0][0] = kOne - 2 * (yy + zz); R[0][1] = 2 * (xy - wz);        R[0][2] = 2 * (xz + wy);
    R[1][0] = 2 * (xy + wz);        R[1][1] = kOne - 2 * (xx + zz); R[1][2] = 2 * (yz - wx);
    R[2][0] = 2 * (xz - wy);        R[2][1] = 2 * (yz + wx);        R[2][2] = kOne - 2 * (xx + yy);
}

/* Xiaomi 14 native AKM 9-axis OIS-compensated sensor fusion ("akm_rotv" on ADSP sensor_pd).
 * Delivers standard Android Device->ENU unit quaternion at 25Hz with zero kernel lag/inertia
 * and factory AK0991x + AK7323 OIS magnetic compensation. */
bool     gHaveMagCal = false;
int32_t  gMagBiasX = 0, gMagBiasY = 0, gMagBiasZ = 0;
uint32_t gMagCalStatus = 0;
int32_t  gLastRawMx = 0, gLastRawMy = 0, gLastRawMz = 0;
int64_t  gGyroBiasQ8[3] = { 0, 0, 0 };
uint32_t gStillTicks = 0;
uint32_t gCntAkm = 0;
uint32_t gAkmStatus = 0;

void getActiveMagBias(int32_t &bx, int32_t &by, int32_t &bz) {
    if (gHaveMagCal && gMagCalStatus >= 1u) {
        bx = gMagBiasX; by = gMagBiasY; bz = gMagBiasZ;
    } else {
        bx = 0; by = 0; bz = 0;
    }
}

void updateGyroStillBias(int32_t gx_cdps, int32_t gy_cdps, int32_t gz_cdps) {
    int32_t agx = gx_cdps < 0 ? -gx_cdps : gx_cdps;
    int32_t agy = gy_cdps < 0 ? -gy_cdps : gy_cdps;
    int32_t agz = gz_cdps < 0 ? -gz_cdps : gz_cdps;
    int32_t dAcc = (gLastAx > gPrevAx ? gLastAx - gPrevAx : gPrevAx - gLastAx) +
                   (gLastAy > gPrevAy ? gLastAy - gPrevAy : gPrevAy - gLastAy) +
                   (gLastAz > gPrevAz ? gLastAz - gPrevAz : gPrevAz - gLastAz);
    gPrevAx = gLastAx; gPrevAy = gLastAy; gPrevAz = gLastAz;
    if (agx < 180 && agy < 180 && agz < 180 && dAcc < 45) {
        if (++gStillTicks >= 20u) {
            gGyroBiasQ8[0] += (((int64_t)gx_cdps << 8) - gGyroBiasQ8[0]) >> 6;
            gGyroBiasQ8[1] += (((int64_t)gy_cdps << 8) - gGyroBiasQ8[1]) >> 6;
            gGyroBiasQ8[2] += (((int64_t)gz_cdps << 8) - gGyroBiasQ8[2]) >> 6;
        }
    } else {
        gStillTicks = 0;
    }
}

__attribute__((noinline)) void sendDeviceMotionReport(int32_t rawMx, int32_t rawMy, int32_t rawMz,
                            int32_t bx, int32_t by, int32_t bz,
                            const int64_t q[4], const int64_t R[3][3],
                            int32_t gxCorr, int32_t gyCorr, int32_t gzCorr,
                            int64_t headDegQ16, uint32_t st) {
    if (!gDevs[DEV_DEVMOTION]) return;
    uint8_t rpt[101];
    memset(rpt, 0, sizeof(rpt));
    rpt[0] = 1u;
    uint8_t *p = rpt + 1;

    /* Apple CMDeviceMotionReportV2 uses XMagneticNorthZVertical (+X=North, +Y=West, +Z=Up),
     * rotated -90 deg around World Z from Android/SSC ENU (+X=East, +Y=North, +Z=Up):
     *   q_apple = q_z(-90 deg) * q_enu, where q_z(-90) = (0, 0, -sqrt(2)/2, +sqrt(2)/2). */
    const int64_t kInvSqrt2 = 46341LL;
    const int64_t qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    const int64_t aqx = (kInvSqrt2 * (qx + qy)) >> 16;
    const int64_t aqy = (kInvSqrt2 * (qy - qx)) >> 16;
    const int64_t aqz = (kInvSqrt2 * (qz - qw)) >> 16;
    const int64_t aqw = (kInvSqrt2 * (qw + qz)) >> 16;

    /* Apple userAcceleration = total_accel_apple - gravity_body, where gravity_body = -Up_body = -R[2][*]. */
    const int64_t uaxQ16 = (((int64_t)gLastAx << 16) / 1000LL) + R[2][0];
    const int64_t uayQ16 = (((int64_t)gLastAy << 16) / 1000LL) + R[2][1];
    const int64_t uazQ16 = (((int64_t)gLastAz << 16) / 1000LL) + R[2][2];

    p[0x00] = 2u;
    p[0x01] = 3u;
    put16(p + 0x02, 0x271C); /* bits 2,3,4,8(init),9(gyroCal),10(compassCal),13(north) */
    put64(p + 0x04, mach_absolute_time());
    const int64_t fvals[21] = {
        25LL << 16,
        ((int64_t)rawMx << 16) / 10, ((int64_t)rawMy << 16) / 10, ((int64_t)rawMz << 16) / 10,
        aqx, aqy, aqz, aqw,
        ((int64_t)gxCorr << 16) / 5730, ((int64_t)gyCorr << 16) / 5730, ((int64_t)gzCorr << 16) / 5730,
        uaxQ16, uayQ16, uazQ16,
        headDegQ16, 5LL << 16,
        ((int64_t)bx << 16) / 10, ((int64_t)by << 16) / 10, ((int64_t)bz << 16) / 10,
        65536LL, 65536LL,
    };
    for (int i = 0; i < 21; ++i) putF32Q16(p + 0x0C + i * 4, fvals[i]);
    put32(p + 0x60, 0x3F800000u);

    gDevs[DEV_DEVMOTION]->sendReport(rpt, sizeof(rpt));
    gCntDm++;
    gLastHeadingDeg = (int32_t)(headDegQ16 >> 16);
    if (gCntDm <= 5u || (gCntDm % 250u) == 0u) {
        IOLog("HOUJI-SENSORS: devmotion #%u akm_st=%u hdg=%d deg q=(%lld,%lld,%lld,%lld)\n",
              gCntDm, st, gLastHeadingDeg, (long long)qx, (long long)qy, (long long)qz, (long long)qw);
    }
}

/* Compute Apple UIDeviceOrientation bit index (1=Portrait, 2=UpsideDown, 3=LandscapeLeft,
 * 4=LandscapeRight, 5=FaceUp, 6=FaceDown) with ~250ms hysteresis debounce.
 * Apple gravity convention when holding phone upright in portrait: ax~0, ay~-1000 mg, az~0. */
__attribute__((noinline)) void updateOrientationAndRtw(int32_t ax, int32_t ay, int32_t az) {
    const int32_t absX = ax < 0 ? -ax : ax;
    const int32_t absY = ay < 0 ? -ay : ay;
    const int32_t absZ = az < 0 ? -az : az;
    const uint64_t t = nowNs();

    /* Low-pass filter accelerometer for Raise-to-Wake (alpha = 1/4, ~60ms tau at 50Hz)
     * so table-impact / set-down linear acceleration spikes cannot false-trigger wake. */
    if (!gHaveAccelLp || (gAccelLpLastNs && t > gAccelLpLastNs && (t - gAccelLpLastNs) > 500000000ULL)) {
        gAccelLpX = ax; gAccelLpY = ay; gAccelLpZ = az;
        gHaveAccelLp = true;
        gRaiseSinceNs = 0;
    } else {
        gAccelLpX += (ax - gAccelLpX + ((ax >= gAccelLpX) ? 2 : -2)) / 4;
        gAccelLpY += (ay - gAccelLpY + ((ay >= gAccelLpY) ? 2 : -2)) / 4;
        gAccelLpZ += (az - gAccelLpZ + ((az >= gAccelLpZ) ? 2 : -2)) / 4;
    }
    gAccelLpLastNs = t;

    const bool isBlank = (houji_panel_is_blank() != 0);
    if (isBlank && !gPrevBlank) {
        gBlankedAtNs = t;
        gWasFlatOrDown = false;
        gRestSinceNs = 0;
        gRaiseSinceNs = 0;
    }
    gPrevBlank = isBlank;

    /* Raise-to-Wake when screen is blanked, past post-blank/power-button lockout, and uncovered. */
    if (gRtwEnabled && isBlank) {
        const uint64_t lastPwr = __atomic_load_n(&gLastPowerBtnNs, __ATOMIC_ACQUIRE);
        const bool inBlankLockout = (gBlankedAtNs != 0ULL && t >= gBlankedAtNs && (t - gBlankedAtNs) < 1500000000ULL);
        const bool inPwrLockout = (lastPwr != 0ULL && t >= lastPwr && (t - lastPwr) < 2000000000ULL);
        if (inBlankLockout || inPwrLockout) {
            gWasFlatOrDown = false;
            gRestSinceNs = 0;
            gRaiseSinceNs = 0;
        } else {
            const int32_t axLp = gAccelLpX, ayLp = gAccelLpY, azLp = gAccelLpZ;
            const int32_t absXLp = axLp < 0 ? -axLp : axLp;
            const int32_t absZLp = azLp < 0 ? -azLp : azLp;
            const bool inRest = (absZLp > 820 || ayLp > -180);
            if (inRest) {
                gRaiseSinceNs = 0;
                if (!gRestSinceNs) gRestSinceNs = t;
                else if (t >= gRestSinceNs && (t - gRestSinceNs) >= 450000000ULL) {
                    gWasFlatOrDown = true;
                }
            } else {
                gRestSinceNs = 0;
                const int64_t magSq = (int64_t)axLp * axLp + (int64_t)ayLp * ayLp + (int64_t)azLp * azLp;
                const bool inView = (ayLp < -620) && (azLp >= -780 && azLp <= 150) && (absXLp < 320) &&
                                    (magSq >= 650000LL && magSq <= 1500000LL) && (gLastProx != 1u);
                if (gWasFlatOrDown && inView) {
                    if (!gRaiseSinceNs) {
                        gRaiseSinceNs = t;
                    } else if (t >= gRaiseSinceNs && (t - gRaiseSinceNs) >= 220000000ULL &&
                               (gLastRtwNs == 0ULL || (t >= gLastRtwNs && (t - gLastRtwNs) >= 3000000000ULL))) {
                        const uint64_t pwrNow = __atomic_load_n(&gLastPowerBtnNs, __ATOMIC_ACQUIRE);
                        if (pwrNow == 0ULL || t < pwrNow || (t - pwrNow) >= 2000000000ULL) {
                            gWasFlatOrDown = false;
                            gRestSinceNs = 0;
                            gRaiseSinceNs = 0;
                            gLastRtwNs = t;
                            __atomic_store_n(&gLastRtwWakeNs, t, __ATOMIC_RELEASE);
                            IOLog("HOUJI-SENSORS: raise-to-wake triggered (lp=%d,%d,%d raw=%d,%d,%d)\n",
                                  axLp, ayLp, azLp, ax, ay, az);
                            houji_cpu_hotplug_wake_hint();
                            houji_native_touch_consumer_report(1u);
                            IOSleep(40);
                            houji_native_touch_consumer_report(0u);
                        }
                    }
                } else {
                    gRaiseSinceNs = 0;
                }
            }
        }
    } else {
        gWasFlatOrDown = false;
        gRestSinceNs = 0;
        gRaiseSinceNs = 0;
    }

    uint8_t cand = 0;
    if (absZ > 820) {
        cand = (az < 0) ? 5u : 6u;  /* FaceUp / FaceDown */
    } else if (absY > 620 && absY > absX + 180) {
        cand = (ay < 0) ? 1u : 2u;  /* Portrait / PortraitUpsideDown */
    } else if (absX > 620 && absX > absY + 180) {
        cand = (ax < 0) ? 3u : 4u;  /* LandscapeLeft / LandscapeRight */
    }
    if (!cand) return;

    if (cand != gCandOrient) {
        gCandOrient = cand;
        gCandSinceNs = t;
        return;
    }
    if (cand != gLastOrient && (gLastOrient == 0 || (t - gCandSinceNs) >= 250000000ULL)) {
        gLastOrient = cand;
        uint64_t ts = mach_absolute_time();
        if (ts <= gOrientLastTs) ts = gOrientLastTs + 1ULL;
        gOrientLastTs = ts;
        uint8_t mask = (uint8_t)(1u << cand);
        uint8_t rptOrient[10];
        rptOrient[0] = 1u;
        rptOrient[1] = mask;
        put64(rptOrient + 2, ts);
        if (gDevs[DEV_ORIENT]) gDevs[DEV_ORIENT]->sendReport(rptOrient, sizeof rptOrient);
        IOLog("HOUJI-SENSORS: orientation -> %u ts=%llu (ax=%d ay=%d az=%d)\n",
              cand, (unsigned long long)ts, ax, ay, az);
    }
}

} // namespace

extern "C" int houji_native_sensors_start(IOService *provider) {
    uint32_t en = 1u;
    PE_parse_boot_argn("houji-sensors", &en, sizeof en);
    if (!en || gDevs[DEV_ACCEL]) return 0;
    PE_parse_boot_argn("houji-rtw", &gRtwEnabled, sizeof gRtwEnabled);

    /* HoujiNativeSensors & HoujiNativeAls metaclasses already registered by HoujiNativeTouch preModLoad. */
    bool added = false;
    if (OSObject *props = OSUnserializeXML(kSensorsPersonality)) {
        if (auto *drivers = OSDynamicCast(OSArray, props)) {
            added = gIOCatalogue && gIOCatalogue->addDrivers(drivers, false);
        }
        props->release();
    }

    int okCount = 0;
    for (int i = 0; i < DEV_COUNT; ++i) {
        auto *dev = OSTypeAlloc(HoujiNativeSensors);
        if (!dev) continue;
        dev->setSpec(&kSpecs[i]);
        if (!dev->init(nullptr) || !dev->attach(provider) || !dev->start(provider)) {
            dev->release();
            IOLog("HOUJI-SENSORS: failed to start %s\n", kSpecs[i].name);
            continue;
        }
        dev->registerService();
        gDevs[i] = dev;
        okCount++;
    }

    /* Publish native AppleEmbeddedHIDEventService Ambient Light Sensor ({0xFF00, 0x04}) for CoreBrightness. */
    bool alsOk = false;
    if (auto *als = OSTypeAlloc(HoujiNativeAls)) {
        if (als->init(nullptr) && als->attach(provider) && als->start(provider)) {
            als->registerService();
            gAlsSvc = als;
            alsOk = true;
        } else {
            als->release();
            IOLog("HOUJI-SENSORS: failed to start HoujiNativeAls\n");
        }
    }

    /* Publish native AppleEmbeddedHIDEventService Proximity Sensor ({0xFF00, 0x08}) for backboardd. */
    bool proxOk = false;
    if (auto *prox = OSTypeAlloc(HoujiNativeProx)) {
        if (prox->init(nullptr) && prox->attach(provider) && prox->start(provider)) {
            prox->registerService();
            gProxSvc = prox;
            proxOk = true;
        } else {
            prox->release();
            IOLog("HOUJI-SENSORS: failed to start HoujiNativeProx\n");
        }
    }

    IOLog("HOUJI-SENSORS: published %d/%d IOHIDDevices + HoujiNativeAls=%d + HoujiNativeProx=%d (personality=%d)\n",
          okCount, DEV_COUNT, (int)alsOk, (int)proxOk, (int)added);
    return okCount > 0 ? 0 : -1;
}

extern "C" void houji_sensors_accel(int32_t ax_mg, int32_t ay_mg, int32_t az_mg) {
    gCntAccel++;
    gLastAx = ax_mg;
    gLastAy = ay_mg;
    gLastAz = az_mg;
    gHaveAccel = true;
    if (gDevs[DEV_ACCEL]) {
        uint8_t rpt[7];
        rpt[0] = 1u;
        put16(rpt + 1, clamp16(ax_mg));
        put16(rpt + 3, clamp16(ay_mg));
        put16(rpt + 5, clamp16(az_mg));
        gDevs[DEV_ACCEL]->sendReport(rpt, sizeof rpt);
    }
    updateOrientationAndRtw(ax_mg, ay_mg, az_mg);
}

extern "C" void houji_sensors_gyro(int32_t gx_cdps, int32_t gy_cdps, int32_t gz_cdps) {
    gCntGyro++;
    gLastGx = gx_cdps;
    gLastGy = gy_cdps;
    gLastGz = gz_cdps;
    updateGyroStillBias(gx_cdps, gy_cdps, gz_cdps);
    if (gDevs[DEV_GYRO]) {
        uint8_t rpt[7];
        rpt[0] = 1u;
        put16(rpt + 1, clamp16(gx_cdps));
        put16(rpt + 3, clamp16(gy_cdps));
        put16(rpt + 5, clamp16(gz_cdps));
        gDevs[DEV_GYRO]->sendReport(rpt, sizeof rpt);
    }
}

extern "C" void houji_sensors_mag_cal(int32_t bx_dut, int32_t by_dut, int32_t bz_dut, uint32_t status) {
    gMagBiasX = bx_dut;
    gMagBiasY = by_dut;
    gMagBiasZ = bz_dut;
    gMagCalStatus = status;
    gHaveMagCal = true;
}

extern "C" void houji_sensors_mag(int32_t mx_dut, int32_t my_dut, int32_t mz_dut) {
    gCntMag++;
    gLastRawMx = mx_dut; gLastRawMy = my_dut; gLastRawMz = mz_dut;
    int32_t bx = 0, by = 0, bz = 0;
    getActiveMagBias(bx, by, bz);
    if (gDevs[DEV_COMPASS]) {
        uint8_t rpt[7];
        rpt[0] = 1u;
        put16(rpt + 1, clamp16(mx_dut - bx));
        put16(rpt + 3, clamp16(my_dut - by));
        put16(rpt + 5, clamp16(mz_dut - bz));
        gDevs[DEV_COMPASS]->sendReport(rpt, sizeof rpt);
    }
}

extern "C" void houji_sensors_akm_rotv(int32_t qx_q16, int32_t qy_q16, int32_t qz_q16, int32_t qw_q16, uint32_t status) {
    gCntAkm++;
    gAkmStatus = status;
    uint64_t sq = (uint64_t)((int64_t)qx_q16 * qx_q16) + (uint64_t)((int64_t)qy_q16 * qy_q16) +
                  (uint64_t)((int64_t)qz_q16 * qz_q16) + (uint64_t)((int64_t)qw_q16 * qw_q16);
    uint64_t len = isqrt64(sq);
    if (len < 1024ULL) return;
    int64_t q[4] = {
        ((int64_t)qx_q16 << 16) / (int64_t)len,
        ((int64_t)qy_q16 << 16) / (int64_t)len,
        ((int64_t)qz_q16 << 16) / (int64_t)len,
        ((int64_t)qw_q16 << 16) / (int64_t)len,
    };
    int64_t R[3][3];
    qToMatQ16(q, R);
    int64_t absUy = R[2][1] < 0 ? -R[2][1] : R[2][1];
    int64_t headDegQ16 = (absUy <= 61604LL) ? iatan2DegQ16(R[0][1], R[1][1])
                                            : iatan2DegQ16(-R[0][2], -R[1][2]);
    int32_t bx = 0, by = 0, bz = 0;
    getActiveMagBias(bx, by, bz);
    int32_t gxC = gLastGx - (int32_t)(gGyroBiasQ8[0] >> 8);
    int32_t gyC = gLastGy - (int32_t)(gGyroBiasQ8[1] >> 8);
    int32_t gzC = gLastGz - (int32_t)(gGyroBiasQ8[2] >> 8);
    sendDeviceMotionReport(gLastRawMx, gLastRawMy, gLastRawMz, bx, by, bz,
                           q, R, gxC, gyC, gzC, headDegQ16, status);
}

extern "C" void houji_sensors_note_power_press(void) {
    __atomic_store_n(&gLastPowerBtnNs, nowNs(), __ATOMIC_RELEASE);
}

extern "C" int houji_sensors_rtw_suppress_power(int panel_blank) {
    const uint64_t lastRtw = __atomic_load_n(&gLastRtwWakeNs, __ATOMIC_ACQUIRE);
    if (!lastRtw) return 0;
    const uint64_t t = nowNs();
    if (t < lastRtw) return 0;
    const uint64_t windowNs = panel_blank ? 1200000000ULL : 500000000ULL;
    return (t - lastRtw) < windowNs ? 1 : 0;
}

extern "C" void houji_sensors_prox(uint8_t near) {
    gCntProx++;
    near = near ? 1u : 0u;
    if (near == gLastProx) return;
    uint8_t prev = gLastProx;
    gLastProx = near;
    if (prev == 1u && near == 0u && gProxSvc && gProxSvc->isActiveMode()) {
        gProxUncoverNs = nowNs();
    }
    if (gProxSvc) {
        gProxSvc->dispatchProx(near);
    } else {
        IOLog("HOUJI-SENSORS: proximity=%u (no prox svc)\n", near);
    }
}

extern "C" void houji_sensors_als_wake_prime(void) {
    if (gAlsSvc) {
        gAlsSvc->primeWake(gLastAlsLux, "unblank");
    }
}

extern "C" void houji_sensors_als(uint32_t lux) {
    gCntAls++;
    /* Freeze gLastAlsLux while face-down (o==6), while panel is blanked (prevents pocket/ear dark
     * samples from dimming brightness on wake), or during active-call proximity cover + 600ms uncover
     * grace window. Outside active calls with screen awake, covering top sensor still dims naturally. */
    if (gLastOrient == 6u || houji_panel_is_blank()) return;
    uint64_t t = nowNs();
    if (gProxSvc && gProxSvc->isActiveMode()) {
        if (gLastProx == 1u || (gProxUncoverNs && t >= gProxUncoverNs && (t - gProxUncoverNs) < 600000000ULL)) {
            return;
        }
    }
    gLastAlsLux = lux;
    if (gAlsSvc) {
        gAlsSvc->dispatchLux(lux, t);
    }
}

extern "C" void houji_sensors_log_status(void) {
    IOLog("HOUJI-SENSORS STATUS: a=%u g=%u m=%u akm=%u(st=%u) dm=%u(hdg=%d) o=%u p=%u(%u) als=%u(lux=%u)\n",
          gCntAccel, gCntGyro, gCntMag, gCntAkm, gAkmStatus, gCntDm, gLastHeadingDeg,
          (unsigned)gLastOrient, gCntProx, (unsigned)gLastProx, gCntAls, gLastAlsLux);
}
