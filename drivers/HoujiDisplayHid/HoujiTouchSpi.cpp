// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji) Synaptics S3910 SPI bitbang touch transport (extracted for iOS 18 arm64e).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" void houji_battery_board_start(void) __attribute__((weak));
#include <stdint.h>
#include <string.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
int houji_native_touch_start(IOService *provider);
int houji_panel_is_blank(void);
void houji_native_touch_report(const uint8_t *frame, unsigned size);
void houji_native_touch_heartbeat(void);
void houji_native_touch_release(void);
void houji_touch_spi_start(void);
}

#define HOUJI_FB_LOG(fmt, ...) IOLog("HOUJI-TOUCH: " fmt "\n", ##__VA_ARGS__)
static uint32_t useNativeTouch = 1u;


static uint8_t *
houjiTouchMap(uint64_t phys, uint32_t size)
{
	IOMemoryDescriptor *mem = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)phys, size, kIODirectionOut);
	if (mem == nullptr) { return nullptr; }
	IOMemoryMap *map = mem->map();
	mem->release();
	if (map == nullptr) { return nullptr; }
	return (uint8_t *)map->getVirtualAddress();
}

static int
houjiTouchWrite32(uint64_t phys, uint32_t value)
{
	IOMemoryDescriptor *mem = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)phys, 4, kIODirectionOut);
	if (mem == nullptr) { return 0; }
	IOMemoryMap *map = mem->map();
	mem->release();
	if (map == nullptr) { return 0; }
	*(volatile uint32_t *)map->getVirtualAddress() = value;
	map->release();
	return 1;
}

static uint32_t
houjiTouchRead32(uint64_t phys)
{
	uint32_t value = 0;
	IOMemoryDescriptor *mem = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)phys, 4, kIODirectionIn);
	if (mem == nullptr) { return 0; }
	IOMemoryMap *map = mem->map();
	mem->release();
	if (map == nullptr) { return 0; }
	value = *(volatile uint32_t *)map->getVirtualAddress();
	map->release();
	return value;
}

static void houjiTouchProbe(void);

/* Keep the original hardware-settle values but remove the bring-up-only
 * minute-scale logging pauses. The 30 s service wait becomes one second and
 * each repeated 6 s step becomes 100 ms; reset/poll delays stay unchanged. */
static void
houjiTouchFastDelay(unsigned ms)
{
	IOSleep(ms >= 30000 ? 1000 : ms >= 6000 ? 100 : ms);
}
#define IOSleep(ms) houjiTouchFastDelay(ms)

static void
houjiTouchThreadMain(void *arg, wait_result_t wr)
{
	HOUJI_FB_LOG("touch v46: thread enter");
	IOSleep(30000);
	HOUJI_FB_LOG("touch v46: thread awake");
	IOSleep(6000);
	HOUJI_FB_LOG("touch v46: provider lookup");
	IOService *resources = IOService::getPlatform();
	if (resources == nullptr) {
		resources = IOService::getResourceService();
	}
	HOUJI_FB_LOG("touch v46: provider=%p", resources);
	IOSleep(6000);
	HOUJI_FB_LOG("touch v46: hid start call");
	PE_parse_boot_argn("houji-native-touch", &useNativeTouch, sizeof(useNativeTouch));
	int hr = houji_native_touch_start(resources);
	HOUJI_FB_LOG("touch v46: hid start rc=%d", hr);
	/* Thermal HID sensors skipped on iOS 18 D73AP; HoujiThermalProbe runs in kernel. */
	IOSleep(6000);
	HOUJI_FB_LOG("touch v46: probe starting");
	houjiTouchProbe();
	thread_terminate(current_thread());
}

/* v19: the TLMM register aperture that answered the v5 pin reads. */
#define HOUJI_TOUCH_TLMM	0x0f100000ULL
#define HOUJI_TOUCH_RSC_DRV	0x17a20000ULL
#define HOUJI_TOUCH_RSC_TCS	0xd00u
#define HOUJI_TOUCH_CMDB	0x81c60000ULL
#define HOUJI_TOUCH_CMDB_SIZE	0x20000u

struct HoujiRscLayout {
	uint32_t tcs_stride, cmd_stride, irq_status, irq_clear, wait_for_cmpl,
	    control, status, cmd_enable, cmd_msgid, cmd_addr, cmd_data;
};

static HoujiRscLayout
houjiRscLayout(uint32_t id)
{
	if (((id >> 16) & 0xffu) >= 3u) {
		return {672, 24, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c};
	}
	return {672, 20, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38};
}

static uint16_t
houjiRh16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
houjiRh32(const uint8_t *p)
{
	return (uint32_t)houjiRh16(p) | ((uint32_t)houjiRh16(p + 2) << 16);
}

static int
houjiCmdFind(const uint8_t *db, uint32_t bytes, const char *name, uint32_t *address)
{
	if (bytes < 144 || houjiRh32(db + 4) != 0x0c0330dbu) {
		return -1;
	}
	uint8_t key[8] = {0};
	for (unsigned i = 0; i < 8 && name[i]; i++) {
		key[i] = (uint8_t)name[i];
	}
	for (unsigned s = 0; s < 8; s++) {
		const uint8_t *slave = db + 8 + 16 * s;
		unsigned id = houjiRh16(slave);
		if (!id) {
			break;
		}
		uint32_t entries = 144u + houjiRh16(slave + 2);
		unsigned count = houjiRh16(slave + 6);
		if (entries > bytes || count > (bytes - entries) / 24) {
			return -2;
		}
		for (unsigned e = 0; e < count; e++) {
			const uint8_t *entry = db + entries + 24 * e;
			bool same = true;
			for (unsigned i = 0; i < 8; i++) {
				if (entry[i] != key[i]) {
					same = false;
					break;
				}
			}
			if (!same) {
				continue;
			}
			uint32_t addr = houjiRh32(entry + 16);
			if (!addr) {
				return -2;
			}
			*address = addr;
			HOUJI_FB_LOG("touch v46: cmd-db %s addr=%08x slave=%u", name, addr, id);
			return 0;
		}
	}
	return -3;
}

static int
houjiRpmhVote3(uint8_t *rsc, const HoujiRscLayout &l, uint32_t address, uint32_t mv,
    const char *name)
{
	const unsigned tcs = 1;
	const uint32_t base = HOUJI_TOUCH_RSC_TCS + tcs * l.tcs_stride;
	uint32_t status = *(volatile uint32_t *)(rsc + base + l.status);
	uint32_t enable = *(volatile uint32_t *)(rsc + base + l.cmd_enable);
	uint32_t wait = *(volatile uint32_t *)(rsc + base + l.wait_for_cmpl);
	uint32_t irq = *(volatile uint32_t *)(rsc + HOUJI_TOUCH_RSC_TCS + l.irq_status);
	HOUJI_FB_LOG("touch v46: rpmh %s tcs%u status=%08x enable=%08x wait=%08x irq=%08x",
	    name, tcs, status, enable, wait, irq);
	if (!status || status == 0xffffffffu || enable || wait || (irq & (1u << tcs))) {
		HOUJI_FB_LOG("touch v46: rpmh %s tcs%u not idle", name, tcs);
		return -1;
	}
	volatile uint32_t *control = (volatile uint32_t *)(rsc + base + l.control);
	*control = 0;
	*(volatile uint32_t *)(rsc + HOUJI_TOUCH_RSC_TCS + l.irq_clear) = 1u << tcs;
	static const uint32_t offsets[3] = {0, 8, 4};
	const uint32_t data[3] = {mv, 7u, 1u};
	for (unsigned c = 0; c < 3; c++) {
		uint32_t cmd = base + c * l.cmd_stride;
		*(volatile uint32_t *)(rsc + cmd + l.cmd_msgid) = 8u | (1u << 8) | (1u << 16);
		*(volatile uint32_t *)(rsc + cmd + l.cmd_addr) = address + offsets[c];
		*(volatile uint32_t *)(rsc + cmd + l.cmd_data) = data[c];
	}
	*(volatile uint32_t *)(rsc + base + l.wait_for_cmpl) = 7u;
	*(volatile uint32_t *)(rsc + base + l.cmd_enable) = 7u;
	*control = 1u << 16;
	*control = (1u << 16) | (1u << 24);
	bool done = false;
	uint32_t command[3] = {0, 0, 0};
	for (unsigned ms = 0; ms < 200; ms++) {
		irq = *(volatile uint32_t *)(rsc + HOUJI_TOUCH_RSC_TCS + l.irq_status);
		status = *(volatile uint32_t *)(rsc + base + l.status);
		bool complete = true;
		for (unsigned c = 0; c < 3; c++) {
			command[c] = *(volatile uint32_t *)(rsc + base + c * l.cmd_stride +
			    l.cmd_data + 4);
			if (command[c] == 0xffffffffu ||
			    (command[c] & ((1u << 8) | (1u << 16))) != ((1u << 8) | (1u << 16))) {
				complete = false;
			}
		}
		if (status && status != 0xffffffffu && complete) {
			done = true;
			break;
		}
		IOSleep(1);
	}
	HOUJI_FB_LOG("touch v46: rpmh %s done=%d irq=%08x status=%08x cmd=%08x/%08x/%08x",
	    name, done, irq, status, command[0], command[1], command[2]);
	if (!done) {
		return -2;
	}
	*(volatile uint32_t *)(rsc + HOUJI_TOUCH_RSC_TCS + l.irq_clear) = 1u << tcs;
	*control = 0;
	*(volatile uint32_t *)(rsc + base + l.cmd_enable) = 0;
	*(volatile uint32_t *)(rsc + base + l.wait_for_cmpl) = 0;
	HOUJI_FB_LOG("touch v46: %s tcs%u released wait=%08x", name, tcs,
	    *(volatile uint32_t *)(rsc + base + l.wait_for_cmpl));
	return 0;
}

static int
houjiTouchPowerOn(void)
{
	uint8_t *rsc = houjiTouchMap(HOUJI_TOUCH_RSC_DRV, 0x10000);
	uint8_t *db = houjiTouchMap(HOUJI_TOUCH_CMDB, HOUJI_TOUCH_CMDB_SIZE);
	HOUJI_FB_LOG("touch v46: rpmh maps rsc=%d db=%d", rsc != nullptr, db != nullptr);
	if (rsc == nullptr || db == nullptr) {
		return -1;
	}
	uint32_t id = *(volatile uint32_t *)rsc;
	HoujiRscLayout layout = houjiRscLayout(id);
	HOUJI_FB_LOG("touch v46: rsc id=%08x tcs_stride=%u cmd_stride=%u", id,
	    layout.tcs_stride, layout.cmd_stride);
	uint32_t l9 = 0, l12 = 0;
	int e9 = houjiCmdFind(db, HOUJI_TOUCH_CMDB_SIZE, "ldob9", &l9);
	int e12 = houjiCmdFind(db, HOUJI_TOUCH_CMDB_SIZE, "ldob12", &l12);
	HOUJI_FB_LOG("touch v46: lookup ldob9=%d ldob12=%d", e9, e12);
	if (e9 || e12) {
		return -2;
	}
	IOSleep(6000);
	int r = houjiRpmhVote3(rsc, layout, l9, 3000, "ldob9");
	HOUJI_FB_LOG("touch v46: ldob9 3000mV vote=%d", r);
	IOSleep(6000);
	if (r == 0) {
		r = houjiRpmhVote3(rsc, layout, l12, 1800, "ldob12");
		HOUJI_FB_LOG("touch v46: ldob12 1800mV vote=%d", r);
	}
	IOSleep(6000);
	return r;
}

static void
houjiTouchReset(void)
{
	uint64_t irq = HOUJI_TOUCH_TLMM + 0x1000ULL * 162;
	uint64_t rst = HOUJI_TOUCH_TLMM + 0x1000ULL * 161;
	uint32_t v = houjiTouchRead32(irq);
	HOUJI_FB_LOG("touch v46: gpio162 cfg=%08x io=%08x", v, houjiTouchRead32(irq + 4));
	houjiTouchWrite32(irq, (v & ~0x3ffu) | (3u << 6) | 3u);
	v = houjiTouchRead32(rst);
	houjiTouchWrite32(rst + 4, houjiTouchRead32(rst + 4) & ~2u);
	houjiTouchWrite32(rst, (v & ~0x3ffu) | (3u << 6) | 0x200u);
	HOUJI_FB_LOG("touch v46: reset low cfg=%08x io=%08x", houjiTouchRead32(rst),
	    houjiTouchRead32(rst + 4));
	IOSleep(10);
	houjiTouchWrite32(rst + 4, houjiTouchRead32(rst + 4) | 2u);
	HOUJI_FB_LOG("touch v46: reset high cfg=%08x io=%08x", houjiTouchRead32(rst),
	    houjiTouchRead32(rst + 4));
	IOSleep(250);
}

static void
houjiTouchDump(const char *tag, const uint8_t *buf, unsigned bytes)
{
	for (unsigned i = 0; i < bytes; i += 4) {
		HOUJI_FB_LOG("touch v46: %s[%u]=%02x %02x %02x %02x", tag, i,
		    buf[i], buf[i + 1], buf[i + 2], buf[i + 3]);
	}
}

static void
houjiTouchPinConfig(volatile uint8_t *tlmm, unsigned pin, unsigned mux, unsigned pull,
    unsigned drive, bool output, bool high)
{
	volatile uint32_t *cfg = (volatile uint32_t *)(tlmm + 0x1000ULL * pin);
	volatile uint32_t *io = (volatile uint32_t *)(tlmm + 0x1000ULL * pin + 4);
	if (output) {
		*io = (*io & ~2u) | (high ? 2u : 0u);
	}
	uint32_t v = *cfg;
	v &= ~0x3ffu;
	v |= (mux << 2) | (pull & 3u) | ((drive & 7u) << 6) | (output ? 0x200u : 0u);
	*cfg = v;
}

static void
houjiTouchBitDelay(void)
{
	for (unsigned i = 0; i < 10; i++) {
		__asm__ volatile("nop");
	}
}

static void
houjiTouchBitTransfer(volatile uint8_t *tlmm, const uint8_t *tx, uint8_t *rx, unsigned len)
{
	volatile uint32_t *cs = (volatile uint32_t *)(tlmm + 0x1000ULL * 51 + 4);
	volatile uint32_t *clk = (volatile uint32_t *)(tlmm + 0x1000ULL * 50 + 4);
	volatile uint32_t *mosi = (volatile uint32_t *)(tlmm + 0x1000ULL * 49 + 4);
	volatile uint32_t *miso = (volatile uint32_t *)(tlmm + 0x1000ULL * 48 + 4);
	*cs = *cs & ~2u;
	houjiTouchBitDelay();
	for (unsigned i = 0; i < len; i++) {
		uint8_t out = tx ? tx[i] : 0;
		uint8_t in = 0;
		for (int b = 7; b >= 0; b--) {
			*mosi = (*mosi & ~2u) | (((out >> b) & 1u) ? 2u : 0u);
			houjiTouchBitDelay();
			*clk = *clk | 2u;
			houjiTouchBitDelay();
			in = (uint8_t)(((unsigned)in << 1) | (*miso & 1u));
			*clk = *clk & ~2u;
			houjiTouchBitDelay();
		}
		if (rx) {
			rx[i] = in;
		}
	}
	*cs = *cs | 2u;
	houjiTouchBitDelay();
}

static void
houjiTouchFastRead(volatile uint8_t *tlmm, uint8_t *rx, unsigned max_len)
{
	volatile uint32_t *cs   = (volatile uint32_t *)(tlmm + 0x1000ULL * 51 + 4);
	volatile uint32_t *clk  = (volatile uint32_t *)(tlmm + 0x1000ULL * 50 + 4);
	volatile uint32_t *mosi = (volatile uint32_t *)(tlmm + 0x1000ULL * 49 + 4);
	volatile uint32_t *miso = (volatile uint32_t *)(tlmm + 0x1000ULL * 48 + 4);

	/* SPI Mode 0: MOSI=0, CLK=0 before asserting CS LOW. */
	*mosi = *mosi & ~2u;
	uint32_t clk_lo = *clk & ~2u;
	uint32_t clk_hi = clk_lo | 2u;
	*clk = clk_lo;

	/* Assert CS LOW + two hardware TLMM readbacks (~500 ns CS-to-CLK setup). */
	*cs = *cs & ~2u;
	(void)*cs;
	(void)*cs;

	unsigned target_len = 4;
	bool hdr_checked = false;
	for (unsigned idx = 0; idx < target_len; ) {
		uint8_t in = 0;
		for (unsigned b = 0; b < 8; b++) {
			*clk = clk_hi;
			(void)*clk;
			uint32_t bit = *miso & 1u;
			in = (uint8_t)(((unsigned)in << 1) | bit);
			*clk = clk_lo;
			(void)*clk;
		}
		rx[idx++] = in;
		if (idx == target_len && !hdr_checked) {
			hdr_checked = true;
			if (rx[0] == 0xa5 && rx[1] != 0x00 && rx[1] != 0x02 && rx[1] != 0xff) {
				unsigned payload_len = (unsigned)rx[2] | ((unsigned)rx[3] << 8);
				if (payload_len > 0) {
					unsigned total = payload_len + 8u;
					if (total > max_len) {
						total = max_len;
					}
					target_len = total;
				}
			}
		}
	}

	*cs = *cs | 2u;
	(void)*cs;
}

static int
houjiTouchBitFrame(volatile uint8_t *tlmm, uint8_t *buf, unsigned size, const char *tag)
{
	memset(buf, 0xcc, size);
	houjiTouchBitTransfer(tlmm, nullptr, buf, size);
	if (buf[0] != 0xa5) {
		HOUJI_FB_LOG("touch v46: %s no-header first=%02x", tag, buf[0]);
		return -1;
	}
	unsigned len = buf[2] | ((unsigned)buf[3] << 8);
	HOUJI_FB_LOG("touch v46: %s code=%02x len=%u", tag, buf[1], len);
	if (len > 0 && len + 5 <= size) {
		for (unsigned i = 0; i + 3 < len && i < 32; i += 4) {
			HOUJI_FB_LOG("touch v46: %s[%u]=%02x %02x %02x %02x", tag, i,
			    buf[4 + i], buf[5 + i], buf[6 + i], buf[7 + i]);
		}
	}
	return 0;
}

static int
houjiTouchBitBang(void)
{
	uint8_t *tlmm = houjiTouchMap(HOUJI_TOUCH_TLMM, 0x200000);
	HOUJI_FB_LOG("touch v46: bitbang map=%d", tlmm != nullptr);
	if (tlmm == nullptr) {
		return -1;
	}
	houjiTouchPinConfig(tlmm, 48, 0, 1, 3, false, false);
	houjiTouchPinConfig(tlmm, 49, 0, 0, 3, true, false);
	houjiTouchPinConfig(tlmm, 50, 0, 0, 3, true, false);
	houjiTouchPinConfig(tlmm, 51, 0, 0, 3, true, true);
	HOUJI_FB_LOG("touch v46: pins 48=%08x/%08x 49=%08x/%08x 50=%08x/%08x 51=%08x/%08x",
	    houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x30000), houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x30004),
	    houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x31000), houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x31004),
	    houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x32000), houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x32004),
	    houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x33000), houjiTouchRead32(HOUJI_TOUCH_TLMM + 0x33004));
	IOSleep(6000);

	uint8_t frame[2048];
	houjiTouchBitFrame(tlmm, frame, sizeof(frame), "startup");
	IOSleep(100);
	houjiTouchBitFrame(tlmm, frame, sizeof(frame), "startup2");
	IOSleep(100);

	uint8_t disable[4] = {0x06, 0x01, 0x00, 0xc0};
	HOUJI_FB_LOG("touch v46: disable vendor raw report about to send");
	houjiTouchBitTransfer(tlmm, disable, nullptr, sizeof(disable));
	IOSleep(100);
	houjiTouchBitFrame(tlmm, frame, sizeof(frame), "disable-resp");

	uint8_t enable[4] = {0x05, 0x01, 0x00, 0x11};
	HOUJI_FB_LOG("touch v46: enable touch report about to send");
	houjiTouchBitTransfer(tlmm, enable, nullptr, sizeof(enable));
	IOSleep(100);
	houjiTouchBitFrame(tlmm, frame, sizeof(frame), "enable-resp");

	uint8_t getcfg[3] = {0x25, 0x00, 0x00};
	HOUJI_FB_LOG("touch v46: get touch report config about to send");
	houjiTouchBitTransfer(tlmm, getcfg, nullptr, sizeof(getcfg));
	IOSleep(100);
	houjiTouchBitFrame(tlmm, frame, sizeof(frame), "config-resp");
	for (unsigned i = 32; i < 128; i += 4) {
		HOUJI_FB_LOG("touch v46: cfg[%u]=%02x %02x %02x %02x", i,
		    frame[4 + i], frame[5 + i], frame[6 + i], frame[7 + i]);
	}

	volatile uint32_t *irq_io = (volatile uint32_t *)(tlmm + 0x1000ULL * 162 + 4);
	uint32_t touchAttnActive = 1u;
	uint32_t touchHbMs = 0u;
	PE_parse_boot_argn("houji-touch-attn", &touchAttnActive, sizeof(touchAttnActive));
	PE_parse_boot_argn("houji-touch-hb", &touchHbMs, sizeof(touchHbMs));
	if (touchHbMs > 100u) {
		touchHbMs = 100u;
	}
	uint64_t hbInterval = 0, hbMaxWindow = 0;
	if (touchHbMs > 0u) {
		nanoseconds_to_absolutetime((uint64_t)touchHbMs * 1000000ULL, &hbInterval);
		nanoseconds_to_absolutetime(600ULL * 1000000ULL, &hbMaxWindow);
	}
	HOUJI_FB_LOG("touch v46: loop start attn-active=%u hb-ms=%u (p3x-12)",
	    touchAttnActive ? 1u : 0u, touchHbMs);
	unsigned idle = 0, touch = 0, quietPolls = 0, idleTick = 0;
	unsigned lastFinger = 0, lastX = 0, lastY = 0;
	bool lastDown = false, nativeDown = false;
	uint64_t lastRealTouchTime = 0, lastReportTime = 0;
	for (unsigned n = 0; ; n++) {
		if (houji_panel_is_blank()) {
			if (nativeDown && useNativeTouch) {
				houji_native_touch_release();
				nativeDown = false;
			}

			quietPolls = 1500u;
			idleTick = 0;
			IOSleep(250);
			continue;
		}
		const bool isIdleMode = (quietPolls >= 1500u) && !lastDown && !nativeDown;
		bool doRead = true;
		if (isIdleMode) {
			/* Idle after 1.5 s untouched: monitor active-low ATTN (GPIO 162) at 250 Hz (4 ms),
			 * running full SPI bit-bang immediately on ATTN LOW or every 256 ms failsafe. */
			if ((*irq_io & 1u) != 0u) {
				if ((++idleTick & 63u) != 0u) {
					doRead = false;
				}
			} else {
				idleTick = 0;
			}
		} else if (touchAttnActive) {
			/* Active / 1.5 s post-touch window: check active-low ATTN (GPIO 162) at 1000 Hz (1 ms)
			 * for <1 ms real-finger touch-to-VSync jitter; zero SPI traffic while ATTN is HIGH,
			 * keeping a 16 ms failsafe while finger is down and 32 ms during cooldown. */
			if ((*irq_io & 1u) != 0u) {
				const unsigned failMask = (lastDown || nativeDown) ? 15u : 31u;
				if ((++idleTick & failMask) != 0u) {
					doRead = false;
					if (!lastDown && !nativeDown && quietPolls < 1500u) {
						quietPolls++;
					}
				}
			} else {
				idleTick = 0;
			}
		}
		if (doRead) {
			for (unsigned burst = 0; burst < 4u; ++burst) {
				memset(frame, 0xcc, 128);
				houjiTouchFastRead(tlmm, frame, sizeof(frame));
				if (frame[0] != 0xa5) break;
				unsigned len = frame[2] | ((unsigned)frame[3] << 8);
				if (frame[1] == 0x11) {
					touch++;
					quietPolls = 0;
					idleTick = 0;
					unsigned active = len > 17 ? frame[4 + 17] : 0;
					if (touch <= 4) {
						HOUJI_FB_LOG("touch v46: TOUCH%u len=%u active=%u", touch, len, active);
					}
					if (useNativeTouch) {
						const uint64_t now = mach_absolute_time();
						lastRealTouchTime = now;
						lastReportTime = now;
						nativeDown = (active > 0);
						houji_native_touch_report(frame, sizeof(frame));
					} else { (void)lastFinger; (void)lastX; (void)lastY; (void)lastDown; }
				} else if (frame[1] != 0x00 && frame[1] != 0xc0) {
					quietPolls = 0;
					idleTick = 0;
					HOUJI_FB_LOG("touch v46: report%u code=%02x len=%u", n, frame[1], len);
				} else if (frame[1] == 0x00) {
					idle++;
					if (quietPolls < 1500u) {
						quietPolls++;
					}
					if ((idle & 0xfffu) == 0) {
						HOUJI_FB_LOG("touch v46: idle=%u touch=%u", idle, touch);
					}
					break;
				}
				if ((*irq_io & 1u) != 0u) break;
			}
		}
		if (useNativeTouch && nativeDown && hbInterval > 0u) {
			const uint64_t now = mach_absolute_time();
			if ((now - lastReportTime) >= hbInterval && (now - lastRealTouchTime) <= hbMaxWindow) {
				houji_native_touch_heartbeat();
				lastReportTime = now;
			}
		}
		IOSleep((quietPolls >= 1500u && !lastDown && !nativeDown) ? 4 : 1);
	}
	if (useNativeTouch) {
		houji_native_touch_release();
	}
	HOUJI_FB_LOG("touch v46: loop done idle=%u touch=%u", idle, touch);
	return 0;
}

static void
houjiTouchProbe(void)
{
	uint32_t on = 0;

	PE_parse_boot_argn("houji-touchprobe", &on, sizeof(on));
	if (on != 1) {
		return;
	}

	HOUJI_FB_LOG("touch v30: bitbang probe start");
	HOUJI_FB_LOG("touch v30: power about to run");
	IOSleep(6000);
	int bbPower = houjiTouchPowerOn();
	HOUJI_FB_LOG("touch v30: power=%d", bbPower);
	if (&houji_battery_board_start) houji_battery_board_start();
	HOUJI_FB_LOG("touch v30: reset about to run");
	IOSleep(6000);
	houjiTouchReset();
	IOSleep(6000);
	houjiTouchBitBang();
	HOUJI_FB_LOG("touch v30: done");
	return;


}
#undef IOSleep

extern "C" void houji_touch_spi_start(void)
{
    static uint32_t started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    uint32_t probe = 0, native = 0;
    PE_parse_boot_argn("houji-touchprobe", &probe, sizeof(probe));
    PE_parse_boot_argn("houji-native-touch", &native, sizeof(native));
    if (!probe && !native) {
        return;
    }
    thread_t t = nullptr;
    if (kernel_thread_start(houjiTouchThreadMain, nullptr, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
        HOUJI_FB_LOG("started touch/HID worker thread (probe=%u native=%u)", probe, native);
    }
}
