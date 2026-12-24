// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (SM8650) virtual IOHIDDevice sensor hub for iOS 18.6.2 IOHIDEventDriver:
//   - Report ID 1: 3D Accelerometer (kHIDPage_Sensor 0x20, 0x0453..0x0455, unit exp -3 = milli-g)
//   - Report ID 2: 3D Gyroscope     (kHIDPage_Sensor 0x20, 0x0457..0x0459, unit exp -2 = 0.01 deg/s)
//   - Report ID 3: 3D Compass/Mag   (kHIDPage_Sensor 0x20, 0x0485..0x0487, unit exp -1 = 0.1 uT)
//   - Report ID 4: DeviceOrientation (kHIDPage_AppleVendorMotion 0xFF0C, 0x64..0x6A -> BKOrientationManager)
//   - Report ID 5: Proximity        (kHIDPage_Consumer 0x0C, 0x0109 -> BKHIDProximityEventProcessor)
// Also handles Raise-to-Wake (tilt-up while blanked -> power wake) and forwards ALS lux to HoujiPanelPower.
#include "HoujiNativeSensors.h"
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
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
extern "C" IOReturn houji_native_touch_consumer_report(uint8_t mask);

namespace {

constexpr char kSensorsPersonality[] =
    "<array><dict>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>IOParentMatch</key><dict>"
        "<key>IOProviderClass</key><string>HoujiNativeSensors</string>"
    "</dict>"
    "<key>HIDDefaultBehavior</key><string></string>"
    "<key>DeviceUsagePairs</key><array>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">32</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">1</integer></dict>"
        "<dict><key>DeviceUsagePage</key><integer size=\"32\">12</integer>"
              "<key>DeviceUsage</key><integer size=\"32\">1</integer></dict>"
    "</array>"
    "</dict></array>";

/* Compact HID Report Descriptor matching iOS 18.6.2 IOHIDEventDriver parsers:
 *   Report 1 (7B): 3x int16 Accel X/Y/Z (0x20: 0x0453..0x0455, exp -3 = milli-g)
 *   Report 2 (7B): 3x int16 Gyro  X/Y/Z (0x20: 0x0457..0x0459, exp -2 = 0.01 deg/s)
 *   Report 3 (7B): 3x int16 Mag   X/Y/Z (0x20: 0x0485..0x0487, exp -1 = 0.1 uT)
 *   Report 4 (2B): 7x 1-bit DeviceOrientation (0xFF0C: 0x64..0x6A) + 1 pad bit
 *   Report 5 (2B): 1x uint8 Proximity (0x0C: 0x0109) */
static const uint8_t kSensorsDesc[] = {
    /* Application Collection: Sensor (0x20 / 0x01) */
    0x05, 0x20,             /* Usage Page (Sensor) */
    0x09, 0x01,             /* Usage (Sensor) */
    0xA1, 0x01,             /* Collection (Application) */

    /* --- Report ID 1: 3D Accelerometer --- */
    0x09, 0x73,             /*   Usage (Accelerometer 3D) */
    0xA1, 0x02,             /*   Collection (Logical) */
    0x85, 0x01,             /*     Report ID (1) */
    0x16, 0x00, 0x80,       /*     Logical Minimum (-32768) */
    0x26, 0xFF, 0x7F,       /*     Logical Maximum (32767) */
    0x55, 0x0D,             /*     Unit Exponent (-3) */
    0x75, 0x10,             /*     Report Size (16) */
    0x95, 0x03,             /*     Report Count (3) */
    0x0A, 0x53, 0x04,       /*     Usage (Acceleration Axis X) */
    0x0A, 0x54, 0x04,       /*     Usage (Acceleration Axis Y) */
    0x0A, 0x55, 0x04,       /*     Usage (Acceleration Axis Z) */
    0x81, 0x02,             /*     Input (Data,Var,Abs) */
    0xC0,                   /*   End Collection */

    /* --- Report ID 2: 3D Gyrometer --- */
    0x09, 0x76,             /*   Usage (Gyrometer 3D) */
    0xA1, 0x02,             /*   Collection (Logical) */
    0x85, 0x02,             /*     Report ID (2) */
    0x16, 0x00, 0x80,       /*     Logical Minimum (-32768) */
    0x26, 0xFF, 0x7F,       /*     Logical Maximum (32767) */
    0x55, 0x0E,             /*     Unit Exponent (-2) */
    0x75, 0x10,             /*     Report Size (16) */
    0x95, 0x03,             /*     Report Count (3) */
    0x0A, 0x57, 0x04,       /*     Usage (Angular Velocity X) */
    0x0A, 0x58, 0x04,       /*     Usage (Angular Velocity Y) */
    0x0A, 0x59, 0x04,       /*     Usage (Angular Velocity Z) */
    0x81, 0x02,             /*     Input (Data,Var,Abs) */
    0xC0,                   /*   End Collection */

    /* --- Report ID 3: 3D Compass --- */
    0x09, 0x83,             /*   Usage (Compass 3D) */
    0xA1, 0x02,             /*   Collection (Logical) */
    0x85, 0x03,             /*     Report ID (3) */
    0x16, 0x00, 0x80,       /*     Logical Minimum (-32768) */
    0x26, 0xFF, 0x7F,       /*     Logical Maximum (32767) */
    0x55, 0x0F,             /*     Unit Exponent (-1) */
    0x75, 0x10,             /*     Report Size (16) */
    0x95, 0x03,             /*     Report Count (3) */
    0x0A, 0x85, 0x04,       /*     Usage (Magnetic Flux X) */
    0x0A, 0x86, 0x04,       /*     Usage (Magnetic Flux Y) */
    0x0A, 0x87, 0x04,       /*     Usage (Magnetic Flux Z) */
    0x81, 0x02,             /*     Input (Data,Var,Abs) */
    0xC0,                   /*   End Collection */

    /* --- Report ID 4: AppleVendorMotion DeviceOrientation (0xFF0C, 0x64..0x6A) --- */
    0x06, 0x0C, 0xFF,       /*   Usage Page (AppleVendorMotion 0xFF0C) */
    0x85, 0x04,             /*   Report ID (4) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x07,             /*   Report Count (7) */
    0x19, 0x64,             /*   Usage Minimum (0x64 = Ambiguous) */
    0x29, 0x6A,             /*   Usage Maximum (0x6A = FaceDown) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x03,             /*   Input (Const,Var,Abs) */
    0xC0,                   /* End Collection (Sensor) */

    /* --- Report ID 5: Consumer Proximity (0x0C / 0x0109) --- */
    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, 0x05,             /*   Report ID (5) */
    0x0A, 0x09, 0x01,       /*   Usage (Proximity 0x0109) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0xC0,                   /* End Collection */
};

} // namespace

class HoujiNativeSensors : public IOHIDDevice {
    OSDeclareDefaultStructors(HoujiNativeSensors);
public:
    bool handleStart(IOService *provider) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Xiaomi"); }
    OSString *newProductString() const override { return OSString::withCString("Houji Sensor Hub"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x05ACu, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x4853u, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x20u, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x01u, 32); }
    void sendReport(const uint8_t *data, unsigned len);
private:
    IOBufferMemoryDescriptor *fBuf = nullptr;
    IOLock *fLock = nullptr;
};

OSDefineMetaClassAndStructors(HoujiNativeSensors, IOHIDDevice);

bool HoujiNativeSensors::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) return false;
    fBuf = IOBufferMemoryDescriptor::withCapacity(16, kIODirectionOut);
    fLock = IOLockAlloc();
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("ReportInterval", 20000u, 32);
    return fBuf && fLock;
}

IOReturn HoujiNativeSensors::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor) return kIOReturnBadArgument;
    auto *buf = IOBufferMemoryDescriptor::withBytes(kSensorsDesc, sizeof kSensorsDesc, kIODirectionOut);
    if (!buf) return kIOReturnNoMemory;
    *descriptor = buf;
    return kIOReturnSuccess;
}

void HoujiNativeSensors::sendReport(const uint8_t *data, unsigned len) {
    if (!fBuf || !fLock || len > 16u) return;
    IOLockLock(fLock);
    memcpy(fBuf->getBytesNoCopy(), data, len);
    fBuf->setLength(len);
    handleReport(fBuf, kIOHIDReportTypeInput);
    IOLockUnlock(fLock);
}

namespace {

HoujiNativeSensors *gSensors = nullptr;
uint8_t gLastOrient = 0;         /* 1..6 (Portrait..FaceDown) */
uint8_t gCandOrient = 0;
uint64_t gCandSinceNs = 0;
uint8_t gLastProx = 0xffu;
bool gWasFlatOrDown = false;
uint64_t gLastRtwNs = 0;
uint32_t gRtwEnabled = 1u;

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

void put16(uint8_t *p, int16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

/* Compute Apple UIDeviceOrientation bit index (1=Portrait, 2=UpsideDown, 3=LandscapeLeft,
 * 4=LandscapeRight, 5=FaceUp, 6=FaceDown) with generous hysteresis (~300ms debounce).
 * Apple gravity convention when holding phone upright in portrait: ax~0, ay~-1000 mg, az~0. */
void updateOrientationAndRtw(int32_t ax, int32_t ay, int32_t az) {
    const int32_t absX = ax < 0 ? -ax : ax;
    const int32_t absY = ay < 0 ? -ay : ay;
    const int32_t absZ = az < 0 ? -az : az;
    const uint64_t t = nowNs();

    /* Raise-to-Wake when screen is blanked and proximity is NOT covered. */
    if (gRtwEnabled && houji_panel_is_blank()) {
        if (absZ > 750 || ay > -250) {
            gWasFlatOrDown = true;
        } else if (gWasFlatOrDown && ay < -550 && absX < 450 && gLastProx != 1u &&
                   (t - gLastRtwNs) > 2500000000ULL) {
            gWasFlatOrDown = false;
            gLastRtwNs = t;
            IOLog("HOUJI-SENSORS: raise-to-wake triggered (ax=%d ay=%d az=%d)\n", ax, ay, az);
            houji_native_touch_consumer_report(1u);
            IOSleep(40);
            houji_native_touch_consumer_report(0u);
        }
    } else {
        gWasFlatOrDown = false;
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
    if (cand != gLastOrient && (t - gCandSinceNs) >= 300000000ULL) {
        gLastOrient = cand;
        uint8_t rpt[2] = { 4u, (uint8_t)(1u << cand) };
        if (gSensors) gSensors->sendReport(rpt, sizeof rpt);
        IOLog("HOUJI-SENSORS: orientation -> %u (ax=%d ay=%d az=%d)\n", cand, ax, ay, az);
    }
}

} // namespace

extern "C" int houji_native_sensors_start(IOService *provider) {
    uint32_t en = 1u;
    PE_parse_boot_argn("houji-sensors", &en, sizeof en);
    if (!en || gSensors) return 0;
    PE_parse_boot_argn("houji-rtw", &gRtwEnabled, sizeof gRtwEnabled);

    /* HoujiNativeSensors metaclass already registered by HoujiNativeTouch preModLoad(g_kernel_kmod_info.name). */
    if (OSObject *props = OSUnserializeXML(kSensorsPersonality)) {
        if (auto *drivers = OSDynamicCast(OSArray, props)) {
            if (gIOCatalogue) gIOCatalogue->addDrivers(drivers, false);
        }
        props->release();
    }
    auto *dev = OSTypeAlloc(HoujiNativeSensors);
    if (!dev || !dev->init(nullptr) || !dev->attach(provider) || !dev->start(provider)) {
        if (dev) dev->release();
        IOLog("HOUJI-SENSORS: failed to start IOHIDDevice\n");
        return -1;
    }
    dev->registerService();
    gSensors = dev;
    IOLog("HOUJI-SENSORS: IOHIDDevice published (accel/gyro/mag/orient/prox/rtw)\n");
    return 0;
}

extern "C" void houji_sensors_accel(int32_t ax_mg, int32_t ay_mg, int32_t az_mg) {
    if (gSensors) {
        uint8_t rpt[7];
        rpt[0] = 1u;
        put16(rpt + 1, clamp16(ax_mg));
        put16(rpt + 3, clamp16(ay_mg));
        put16(rpt + 5, clamp16(az_mg));
        gSensors->sendReport(rpt, sizeof rpt);
    }
    updateOrientationAndRtw(ax_mg, ay_mg, az_mg);
}

extern "C" void houji_sensors_gyro(int32_t gx_cdps, int32_t gy_cdps, int32_t gz_cdps) {
    if (!gSensors) return;
    uint8_t rpt[7];
    rpt[0] = 2u;
    put16(rpt + 1, clamp16(gx_cdps));
    put16(rpt + 3, clamp16(gy_cdps));
    put16(rpt + 5, clamp16(gz_cdps));
    gSensors->sendReport(rpt, sizeof rpt);
}

extern "C" void houji_sensors_mag(int32_t mx_dut, int32_t my_dut, int32_t mz_dut) {
    if (!gSensors) return;
    uint8_t rpt[7];
    rpt[0] = 3u;
    put16(rpt + 1, clamp16(mx_dut));
    put16(rpt + 3, clamp16(my_dut));
    put16(rpt + 5, clamp16(mz_dut));
    gSensors->sendReport(rpt, sizeof rpt);
}

extern "C" void houji_sensors_prox(uint8_t near) {
    near = near ? 1u : 0u;
    if (near == gLastProx) return;
    gLastProx = near;
    if (gSensors) {
        uint8_t rpt[2] = { 5u, near };
        gSensors->sendReport(rpt, sizeof rpt);
    }
    IOLog("HOUJI-SENSORS: proximity=%u\n", near);
}

extern "C" void houji_sensors_als(uint32_t lux) {
    houji_panel_als_update(lux);
}
