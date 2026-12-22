// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) iOS 18.6.2 (22G100 arm64e) Display + GPU + HID lifecycle probe.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" bool native_gop_gpu_offer(IOService *, void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void nx769j_gpu_start(void) __attribute__((weak));
extern "C" void houji_touch_spi_start(void);
extern "C" void houji_dpu10_backend_probe(void);
extern "C" void houji_panel_frame_presented(uint64_t startedAt, uint64_t copiedBytes);
extern "C" void houji_panel_boot_ui_ready(void);
extern "C" void houji_panel_wake_frame(uint64_t startedAt, int visible);
extern "C" void houji_panel_set_power_state(unsigned on);
extern "C" volatile uint64_t houji_native_edge_owners[256];

static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter, *activeGOPNub;
static IOService *gpuHandoffPresenter;
static IOService *activeLegacyDisplay;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded, unitRotationAdded;
static bool gPanelBootUiNotified;

static void finishUnitScalePolicy(bool keep) {
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded) unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded) unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added) {
    OSObject *previous = entry->getProperty(key);
    if (previous) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_object, native_legacy_nub, native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object, native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls, native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls, native_legacy_chosen_scale, native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result, native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls, native_legacy_retired_generation, native_legacy_presented_generation, native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current, native_legacy_retired_pending;
volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
char native_legacy_client_class[64];
volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count, native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surface[7];
volatile uint32_t native_legacy_frame_count;
volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_sum;
volatile uint64_t native_legacy_copy_bytes_last, native_legacy_copy_bytes_sum;
volatile uint64_t native_legacy_vsync_events[6];
volatile unsigned native_legacy_vsync_hz;

static uint64_t probeNowUs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

bool native_legacy_prepare_scanout(void) {
    return true;
}

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    native_legacy_pm_stage = stage;
    native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    native_legacy_pm_calls = native_legacy_pm_calls + 1;
    if (stage == 3) {
        native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
        if (status == kIOReturnSuccess && ordinal <= 1) {
            houji_panel_set_power_state(static_cast<unsigned>(ordinal));
        }
    }
}

extern "C" void native_legacy_direct_frame_observed(uint64_t startedAt, uint64_t bytes) {
    if (!gPanelBootUiNotified && bytes > 0) {
        gPanelBootUiNotified = true;
        houji_panel_boot_ui_ready();
    }
    houji_panel_frame_presented(startedAt, bytes);
    houji_panel_wake_frame(startedAt, 1);
}

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format, uint32_t planes,
                                    uint64_t stride, uint64_t allocation, uint64_t bytes) {
    native_legacy_rej_surface[0] = width;
    native_legacy_rej_surface[1] = height;
    native_legacy_rej_surface[2] = format;
    native_legacy_rej_surface[3] = planes;
    native_legacy_rej_surface[4] = stride;
    native_legacy_rej_surface[5] = allocation;
    native_legacy_rej_surface[6] = bytes;
    IOLog("HoujiDisplay: rejected surface %llux%llu fmt=%08x planes=%u stride=%llu alloc=%llu desc=%llu\n",
          (unsigned long long)width, (unsigned long long)height, format, planes,
          (unsigned long long)stride, (unsigned long long)allocation, (unsigned long long)bytes);
}

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    uint32_t n = native_legacy_frame_count;
    native_legacy_frame_count = n + 1;
    if (n < 16 || (n % 120) == 0) {
        IOLog("HoujiDisplay: frame %u kind %u: %llu lit pixels (%llu,%llu)-(%llu,%llu)\n",
              n, kind, (unsigned long long)count, (unsigned long long)minx, (unsigned long long)miny,
              (unsigned long long)maxx, (unsigned long long)maxy);
    }
    if (!gPanelBootUiNotified && kind == 0 && count > 0) {
        gPanelBootUiNotified = true;
        houji_panel_boot_ui_ready();
    }
}

void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}

void native_legacy_swap_stage(unsigned) {}

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    if (event < 6) native_legacy_vsync_events[event] = native_legacy_vsync_events[event] + 1;
    native_legacy_vsync_hz = hz;
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface) {
    if (accepted) {
        native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
    } else {
        native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
        native_legacy_rej_reason = reason;
        if (native_legacy_swap_rejected_count <= 16) {
            IOLog("HoujiDisplay: swap rejected #%u reason=%u req=%p surf=%p\n",
                  native_legacy_swap_rejected_count, reason, request, surface);
        }
    }
    native_legacy_swap_validation_calls = native_legacy_swap_validation_calls + 1;
    native_legacy_swap_validation_result = accepted;
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    if (!gPanelBootUiNotified && bytes > 0) {
        gPanelBootUiNotified = true;
        houji_panel_boot_ui_ready();
    }
    native_legacy_copy_bytes_last = bytes;
    native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_last = ticks;
    native_legacy_copy_sum = native_legacy_copy_sum + ticks;
    if (ticks > native_legacy_copy_max) native_legacy_copy_max = ticks;
    if (native_legacy_copy_n <= 12) {
        uint64_t freq = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        IOLog("HoujiDisplay: copy %llu: %llu bytes in %llu us\n",
              (unsigned long long)native_legacy_copy_n, (unsigned long long)bytes,
              (unsigned long long)(freq ? ticks * 1000000ULL / freq : 0ULL));
    }
}

void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    native_legacy_transfer_calls = native_legacy_transfer_calls + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (status == kIOReturnSuccess) {
        houji_panel_frame_presented(mach_absolute_time(), bytes);
    } else if (native_legacy_transfer_calls <= 16) {
        IOLog("HoujiDisplay: transfer FAILED status=0x%x bytes=%llu\n",
              unsigned(status), (unsigned long long)bytes);
    }
}

bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
                             uint32_t width, uint32_t height, uint32_t format) {
    const bool ok = gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
    if (ok && !gPanelBootUiNotified) {
        gPanelBootUiNotified = true;
        houji_panel_boot_ui_ready();
    }
    return ok;
}

void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status = (uint32_t)status;
    native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
}

void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(display);
    uint64_t current = 0, pending = 0;
    memcpy(&current, bytes + 5736, 8);
    memcpy(&pending, bytes + 5744, 8);
    native_legacy_retired_current = current;
    native_legacy_retired_pending = pending;
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}

void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
    IOLog("HoujiDisplay: NativeLegacyDisplay registered (#%u, obj=%p)\n",
          native_legacy_registration_calls, display);
}

void native_legacy_client_enter(task_t task, uint32_t type) {
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (client) {
        strlcpy(native_legacy_client_class, client->getMetaClass()->getClassName(), sizeof(native_legacy_client_class));
    }
    IOLog("HoujiDisplay: userClient pid=%d type=%u status=0x%x class=%s\n",
          native_legacy_client_pid, native_legacy_client_type, unsigned(status),
          client ? native_legacy_client_class : "none");
}

bool native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping, uint32_t width, uint32_t height) {
    if ((uintptr_t)object != native_legacy_object) panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map = (uintptr_t)mapping;
    native_legacy_gop_virtual = mapping->getVirtualAddress();
    native_legacy_gop_physical = mapping->getPhysicalAddress();
    native_legacy_gop_bytes = mapping->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    IOLog("HoujiDisplay: GOP mapped %ux%u pa=%#llx va=%#llx len=%llu\n",
          width, height, (unsigned long long)native_legacy_gop_physical,
          (unsigned long long)native_legacy_gop_virtual, (unsigned long long)native_legacy_gop_bytes);
    unsigned enabled = 0;
    PE_parse_boot_argn("offline-legacy-unit-scale", &enabled, sizeof(enabled));
    if (!enabled) return true;
    native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
    native_legacy_unit_scale_status = 1;
    unsigned phase = 0;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    PE_Video video = {};
    if (enabled < 1 || enabled > 3 || phase != 4 || unitScaleChosen || PE_current_console(&video) ||
        video.v_width != width || video.v_height != height || video.v_rotate ||
        mapping->getPhysicalAddress() != video.v_baseAddr) {
        return false;
    }
    unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!unitScaleChosen ||
        !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
        !publishOrMatchWord(unitScaleChosen, "display-rotation", video.v_rotate, unitRotationAdded)) {
        finishUnitScalePolicy(false);
        return false;
    }
    native_legacy_chosen_scale = enabled;
    native_legacy_chosen_rotation = video.v_rotate;
    native_legacy_unit_scale_status = 0;
    return true;
}

__attribute__((noreturn, noinline)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)object;
    native_legacy_guard_caller = (uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u",
          slot, (uint64_t)(uintptr_t)caller, native_legacy_stage, native_legacy_pm_stage,
          native_legacy_swap_validation_result, native_legacy_swap_validation_reason,
          (unsigned)native_legacy_transfer_status, (unsigned long long)native_legacy_transfer_bytes,
          native_legacy_retirement_calls);
}

void native_legacy_display_probe(void) {
    if (native_legacy_stage) return;
    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("HoujiDisplay: preModLoad failed\n");
        return;
    }
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
    if (houji_native_edge_owners[0] == 0xdeadbeefULL) {
        IOLog("HOUJI-NATIVE-EDGE: anchor\n");
    }
    native_legacy_meta_status = OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status) {
        IOLog("HoujiDisplay: postModLoad failed status=0x%x\n", unsigned(native_legacy_meta_status));
        return;
    }
    PE_Video video = {};
    native_legacy_stage = 2;
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth != 32 ||
        video.v_rotate || video.v_width > 16384 || video.v_height > 16384 || video.v_rowBytes < video.v_width * 4 ||
        video.v_rowBytes > UINT64_MAX / video.v_height) {
        IOLog("HoujiDisplay: invalid PE_Video base=%#lx %lux%lu depth=%lu stride=%lu\n",
              video.v_baseAddr, video.v_width, video.v_height, video.v_depth, video.v_rowBytes);
        return;
    }
    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) {
        IOLog("HoujiDisplay: allocate failed\n");
        return;
    }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = (display->metaCast("IOMobileFramebufferLegacy") &&
                                  display->metaCast("IOMobileFramebuffer") &&
                                  display->metaCast("IOService"));
    native_legacy_stage = 3;
    native_legacy_init_result = display->init();
    unsigned phase = 1;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    IOLog("HoujiDisplay: probe stage=3 init=%u parent=%u size=%u phase=%u (%lux%lu)\n",
          native_legacy_init_result, native_legacy_parent_match, native_legacy_object_size,
          phase, video.v_width, video.v_height);
    if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
        pendingLegacyDisplay = display;
        return;
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
}

void native_legacy_display_late_probe(void) {
    if (nx769j_gpu_start) {
        nx769j_gpu_start();
    }
    houji_touch_spi_start();

    IOService *display = pendingLegacyDisplay;
    if (!display) {
        return;
    }
    pendingLegacyDisplay = nullptr;

    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = OSDictionary::withCapacity(1);
    {
        const OSObject *names[] = {OSString::withCString("IOCoreSurfaceRoot"), OSString::withCString("IOSurfaceRoot")};
        OSArray *list = names[0] && names[1] ? OSArray::withObjects(names, 2) : nullptr;
        if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for (const OSObject *name : names) if (name) name->release();
    }
    IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    native_legacy_surface_found = surface != nullptr;
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);
    IOLog("HoujiDisplay: IOSurface load=0x%x found=%u (t=%llu ms)\n",
          unsigned(native_legacy_surface_status), native_legacy_surface_found,
          (unsigned long long)(probeNowUs() / 1000));

    PE_Video video = {};
    if (!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video) &&
        video.v_baseAddr && video.v_width && video.v_height && video.v_depth == 32 && !video.v_rotate &&
        video.v_width <= 16384 && video.v_height <= 16384 && video.v_rowBytes >= video.v_width * 4 &&
        video.v_rowBytes <= UINT64_MAX / video.v_height) {
        native_legacy_video_base = video.v_baseAddr;
        native_legacy_video_bytes = video.v_rowBytes * video.v_height;
        native_legacy_stage = 4;
        IOService *nub = new IOService;
        native_legacy_nub = (uintptr_t)nub;
        bool nubAttached = false, nubStarted = false, attached = false, started = false, dtAttached = false;
        IORegistryEntry *displayTreeParent = nullptr;
        IOService *parent = IOService::getResourceService();
        IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
        OSArray *ranges = OSArray::withCapacity(1);
        if (nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);
            nub->setDeviceMemory(ranges);
            nub->setName("NativeGOPFramebuffer");
            nubAttached = nub->attach(parent);
            if (nubAttached) nubStarted = nub->start(parent);
            if (nubStarted) {
                unsigned phase = 0;
                PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
                if (phase == 4) {
                    displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                    const char type[] = "display-subsystem";
                    OSData *data = OSData::withBytes(type, sizeof(type));
                    if (displayTreeParent && data && nub->setProperty("device_type", data)) {
                        const uint32_t dotPitch = 460u;
                        OSData *pitchData = OSData::withBytes(&dotPitch, sizeof(dotPitch));
                        const bool pitchSet = pitchData && nub->setProperty("dot-pitch", pitchData);
                        OSSafeReleaseNULL(pitchData);
                        IOLog("HoujiDisplay: dot-pitch=%u set=%u\n", dotPitch, pitchSet ? 1u : 0u);
                        nub->setName("gop-display", gIODTPlane);
                        dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);
                    native_legacy_dt_attached = dtAttached;
                }
                if (phase == 3) {
                    IOService *presenter = native_gop_presenter_create();
                    bool presenterAttached = false;
                    if (presenter && presenter->init() && (presenterAttached = presenter->attach(nub)) && presenter->start(nub)) {
                        activeGOPPresenter = presenter;
                        activeGOPNub = nub;
                        nub = nullptr;
                        nubAttached = false;
                        nubStarted = false;
                    } else {
                        if (presenterAttached) presenter->detach(nub);
                        OSSafeReleaseNULL(presenter);
                    }
                } else {
                    SInt32 score = 0;
                    native_legacy_probe_match = (phase != 4 || dtAttached) && display->probe(nub, &score) == display;
                    if (native_legacy_probe_match) attached = display->attach(nub);
                    IOLog("HoujiDisplay: pre-start match=%u attached=%u dt=%u\n",
                          native_legacy_probe_match, attached ? 1u : 0u, dtAttached ? 1u : 0u);
                    if (attached) {
                        houji_dpu10_backend_probe();
                        native_legacy_stage = 5;
                        started = display->start(nub);
                        native_legacy_start_result = started;
                        IOLog("HoujiDisplay: post-start started=%u\n", started ? 1u : 0u);
                    }
                    if (started && phase == 4) {
                        activeLegacyDisplay = display;
                        activeGOPNub = nub;
                        native_legacy_stage = 10;
                        unsigned gpu = 0;
                        PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
                        if (gpu == 1) {
                            IOService *handoff = native_gop_presenter_create();
                            IOService *home = IOService::getResourceService();
                            bool handoffAttached = false;
                            if (handoff && home) native_gop_presenter_set_source(handoff, nub);
                            if (handoff && home && handoff->init() && (handoffAttached = handoff->attach(home)) && handoff->start(home)) {
                                gpuHandoffPresenter = handoff;
                                IOLog("HoujiDisplay: NativeGOPPresenter GPU handoff started\n");
                            } else {
                                if (handoffAttached) handoff->detach(home);
                                OSSafeReleaseNULL(handoff);
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        IOLog("HoujiDisplay: PUBLISHED NativeLegacyDisplay (stage=10 dt=%u scale=%u)\n",
                              native_legacy_dt_attached, native_legacy_chosen_scale);
                        return;
                    }
                }
            }
        }
        IOLog("HoujiDisplay: NOT PUBLISHED stage=%u dt=%u probe=%u start=%u scale=%d\n",
              native_legacy_stage, native_legacy_dt_attached, native_legacy_probe_match,
              native_legacy_start_result, native_legacy_unit_scale_status);
        native_legacy_stage = 6;
        finishUnitScalePolicy(false);
        if (started) display->stop(nub);
        if (attached) display->detach(nub);
        if (dtAttached) nub->detachFromParent(displayTreeParent, gIODTPlane);
        if (nubStarted) nub->stop(parent);
        if (nubAttached) nub->detach(parent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
}
}
