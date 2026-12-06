/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Pure-kernel D22AP (iOS 16.7.16) IOHIDEventService temperature sensors.
 *
 * Publishes all 34 unique physical matchName sensors expected by stock
 * /System/Library/ThermalMonitor/D22AP-Info.plist so unmodified thermalmonitord
 * discovers them through backboardd's IOHIDEventSystem, polls kIOHIDEventTypeTemperature
 * via copyEvent/copyMatchingEvent, and natively drives com.apple.system.thermalpressurelevel
 * (0/10/20/30 -> NSProcessInfo.processInfo.thermalState Nominal/Fair/Serious/Critical).
 *
 * Boot-arg:
 *   houji_thermal_hid=<0|1>  default 1 (0 disables publishing)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "IOHIDEvent.h"
#include "IOHIDEventService.h"
#include "IOHIDKeys.h"
#include "IOHIDPrivateKeys.h"

extern "C" {
uint64_t mach_absolute_time(void);
int32_t houji_thermal_d22_read_mc(unsigned kind);
int houji_thermal_hid_start(IOService *provider);
void houji_thermal_hid_stats(uint32_t *published, uint64_t *reads);
}

namespace {

/* Must match enum HoujiD22SensorKind in package-gpu/HoujiThermalProbe.h (0..11). */
enum {
	kKindTg0b = 0,
	kKindTp4h = 1,
	kKindPmuCool = 2,
	kKindPmuJunc = 3,
	kKindDieD0 = 4,
	kKindDieD1 = 5,
	kKindDieD2 = 6,
	kKindDieGpu = 7,
	kKindDieD3 = 8,
	kKindDieCpuss = 9,
	kKindDieCpuMax = 10,
	kKindNand = 11,
};

struct SensorSpec {
	const char *matchName;
	uint32_t kind;
};

/* All 34 unique non-synth matchName entries in stock iOS 16.7.16 D22AP-Info.plist. */
static const SensorSpec kD22Sensors[] = {
	{"TG0B", kKindTg0b},
	{"PMU tdev1", kKindPmuCool},
	{"PMU tdev2", kKindPmuCool},
	{"PMU tdev3", kKindPmuCool},
	{"PMU tdev4", kKindTp4h},
	{"PMU tdev5", kKindPmuCool},
	{"PMU tcal", kKindPmuCool},
	{"PMU tjunc", kKindPmuJunc},
	{"PMGR SOC Die Temp Sensor0", kKindDieD0},
	{"Avg: PMGR SOC Die Temp Sensor0", kKindDieD0},
	{"Max: PMGR SOC Die Temp Sensor0", kKindDieD0},
	{"PMGR SOC Die Temp Sensor1", kKindDieD1},
	{"Avg: PMGR SOC Die Temp Sensor1", kKindDieD1},
	{"Max: PMGR SOC Die Temp Sensor1", kKindDieD1},
	{"PMGR SOC Die Temp Sensor2", kKindDieD2},
	{"Avg: PMGR SOC Die Temp Sensor2", kKindDieD2},
	{"Max: PMGR SOC Die Temp Sensor2", kKindDieD2},
	{"PMGR SOC Die Temp Sensor3", kKindDieGpu},
	{"Avg: PMGR SOC Die Temp Sensor3", kKindDieGpu},
	{"Max: PMGR SOC Die Temp Sensor3", kKindDieGpu},
	{"ACC Temp Sensor0", kKindDieD3},
	{"Avg: ACC Temp Sensor0", kKindDieD3},
	{"Max: ACC Temp Sensor0", kKindDieD3},
	{"ACC Temp Sensor1", kKindDieCpuss},
	{"Avg: ACC Temp Sensor1", kKindDieCpuss},
	{"Max: ACC Temp Sensor1", kKindDieCpuss},
	{"ACC Temp Sensor2", kKindDieCpuMax},
	{"Avg: ACC Temp Sensor2", kKindDieCpuMax},
	{"Max: ACC Temp Sensor2", kKindDieCpuMax},
	{"mic1", kKindPmuCool},
	{"mic2", kKindPmuCool},
	{"Tarc", kKindPmuCool},
	{"NAND CH0 temp", kKindNand},
	{"TG0V", kKindPmuCool},
};

constexpr uint32_t kSensorCount = (uint32_t)(sizeof(kD22Sensors) / sizeof(kD22Sensors[0]));
constexpr uint32_t kUsagePageAppleVendor = 0xff00u;
constexpr uint32_t kUsageTempSensor = 5u;

uint32_t gStarted = 0;
uint32_t gPublished = 0;
uint32_t gOpened = 0;
uint64_t gReads = 0;

} // namespace

class HoujiThermalSensorService : public HoujiHIDEventService
{
	OSDeclareDefaultStructors(HoujiThermalSensorService);

public:
	bool initSensor(const char *matchName, uint32_t kind, uint32_t productId);
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual bool open(IOService *client, IOOptionBits options, void *context, Action action) APPLE_KEXT_OVERRIDE;
	virtual HoujiHIDEvent *copyEvent(IOHIDEventType type, HoujiHIDEvent *matching = 0, IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
	virtual HoujiHIDEvent *copyMatchingEvent(OSDictionary *matching) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kUsagePageAppleVendor; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kUsageTempSensor; }

protected:
	virtual bool useBootDelays() const APPLE_KEXT_OVERRIDE { return false; }
	virtual OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString(_sensorName ? _sensorName : "TG0B"); }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return _productId; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 1000000u; }

private:
	const char *_sensorName;
	uint32_t _kind;
	uint32_t _productId;
};

#define super HoujiHIDEventService
OSDefineMetaClassAndStructors(HoujiThermalSensorService, HoujiHIDEventService);

bool
HoujiThermalSensorService::initSensor(const char *matchName, uint32_t kind, uint32_t productId)
{
	if (!super::init()) {
		return false;
	}
	_sensorName = matchName;
	_kind = kind;
	_productId = productId;
	if (matchName) {
		setName(matchName);
	}
	return true;
}

bool
HoujiThermalSensorService::start(IOService *provider)
{
	setProperty(kIOHIDEventServiceQueueSize, 256u, 32);
	setProperty("NativeSandboxGrantProcess", "backboardd,thermalmonitord,hidd");
	if (!super::start(provider)) {
		return false;
	}
	registerService();
	return true;
}

bool
HoujiThermalSensorService::open(IOService *client, IOOptionBits options, void *context, Action action)
{
	const bool ok = super::open(client, options, context, action);
	if (ok) {
		const uint32_t n = __atomic_add_fetch(&gOpened, 1u, __ATOMIC_RELAXED);
		if (n == 1u || n == kSensorCount) {
			IOLog("HOUJI-THERMAL-HID: opened=%u/%u last=%s\n",
			    (unsigned)n, (unsigned)kSensorCount, _sensorName ? _sensorName : "?");
		}
	}
	return ok;
}

HoujiHIDEvent *
HoujiThermalSensorService::copyEvent(IOHIDEventType type, HoujiHIDEvent *matching __unused, IOOptionBits options __unused)
{
	if (type != kIOHIDEventTypeTemperature) {
		return nullptr;
	}
	const int32_t mc = houji_thermal_d22_read_mc(_kind);
	/* 16.16 signed fixed-point degrees Celsius */
	const IOFixed fixed = (IOFixed)(((int64_t)mc * 65536LL) / 1000LL);
	const uint64_t ts = mach_absolute_time();
	HoujiHIDEvent *ev = HoujiHIDEvent::temperatureEvent(ts, fixed, 0);
	if (!ev) {
		return nullptr;
	}
	ev->setSenderID(getRegistryEntryID());
	static uint32_t gLoggedMask = 0;
	const uint64_t prev = __atomic_fetch_add(&gReads, 1ULL, __ATOMIC_RELAXED);
	const uint32_t bit = (_kind == kKindTg0b) ? 2u : ((_kind == kKindTp4h) ? 4u : 0u);
	const bool firstAny = (prev == 0ULL);
	const bool firstKey = (bit != 0u) && ((__atomic_fetch_or(&gLoggedMask, bit, __ATOMIC_RELAXED) & bit) == 0u);
	if (firstAny || firstKey) {
		IOLog("HOUJI-THERMAL-HID: copyEvent sensor=%s mc=%d fixed=0x%x total=%llu\n",
		    _sensorName ? _sensorName : "?", (int)mc, (unsigned)fixed, (unsigned long long)(prev + 1ULL));
	}
	return ev;
}

HoujiHIDEvent *
HoujiThermalSensorService::copyMatchingEvent(OSDictionary *matching)
{
	if (matching) {
		OSNumber *evType = OSDynamicCast(OSNumber, matching->getObject("EventType"));
		if (evType && evType->unsigned32BitValue() != kIOHIDEventTypeTemperature) {
			return nullptr;
		}
	}
	return copyEvent(kIOHIDEventTypeTemperature, nullptr, 0);
}

extern "C" {

int
houji_thermal_hid_start(IOService *provider)
{
	if (!provider) {
		return -1;
	}
	if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
		return 0;
	}
	unsigned enabled = 1u;
	PE_parse_boot_argn("houji_thermal_hid", &enabled, sizeof(enabled));
	if (!enabled) {
		IOLog("HOUJI-THERMAL-HID: disabled by houji_thermal_hid=0\n");
		return 0;
	}
	uint32_t ok = 0u;
	for (uint32_t i = 0u; i < kSensorCount; ++i) {
		HoujiThermalSensorService *svc = OSTypeAlloc(HoujiThermalSensorService);
		if (!svc) {
			continue;
		}
		if (!svc->initSensor(kD22Sensors[i].matchName, kD22Sensors[i].kind, 0x7000u + i)) {
			svc->release();
			continue;
		}
		if (!svc->attach(provider)) {
			svc->release();
			continue;
		}
		if (!svc->start(provider)) {
			svc->detach(provider);
			svc->release();
			continue;
		}
		++ok;
	}
	__atomic_store_n(&gPublished, ok, __ATOMIC_RELEASE);
	IOLog("HOUJI-THERMAL-HID: published=%u/%u (usage=0x%x/%u)\n",
	    (unsigned)ok, (unsigned)kSensorCount, (unsigned)kUsagePageAppleVendor, (unsigned)kUsageTempSensor);
	return (ok == kSensorCount) ? 0 : -2;
}

void
houji_thermal_hid_stats(uint32_t *published, uint64_t *reads)
{
	if (published) {
		*published = __atomic_load_n(&gPublished, __ATOMIC_ACQUIRE);
	}
	if (reads) {
		*reads = __atomic_load_n(&gReads, __ATOMIC_ACQUIRE);
	}
}

} // extern "C"
