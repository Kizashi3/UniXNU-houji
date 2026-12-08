// SPDX-License-Identifier: BSD-2-Clause-Patent
// Weak fallback stubs for optional board/trace hooks referenced by Adreno740,
// GopFramebuffer, and HoujiDvfs/HoujiThermalProbe on iOS 18 arm64e static link.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>

extern "C" {
__attribute__((weak)) unsigned int
native_pmap_user_mappings(unsigned int, void **, uint64_t *, char *)
{
	return 0;
}

__attribute__((weak)) IOReturn
native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t)
{
	return kIOReturnUnsupported;
}

__attribute__((weak)) IOMemoryDescriptor *
native_gop_handoff_memory(void)
{
	return nullptr;
}

__attribute__((weak)) int
boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t)
{
	return -1;
}

volatile uint32_t native_gpu_dcvs[15];

__attribute__((weak)) kern_return_t
iokit_physical_descriptor_close_notify(IOMemoryDescriptor *, void (*)(void *), void *)
{
	return kIOReturnUnsupported;
}

__attribute__((weak)) int
native_gpu_trace_enabled(void)
{
	return 0;
}

__attribute__((weak)) void
native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t)
{
}

__attribute__((weak)) void
sheng_sched_note_gpu_client_thread(void)
{
}

__attribute__((weak)) uint64_t
houji_cpu_idle_mach(int)
{
	return 0;
}

__attribute__((weak)) int
houji_cpu_hotplug_set_enabled(int)
{
	return 0;
}

__attribute__((weak)) int
houji_cpu_offline(int)
{
	return -1;
}

__attribute__((weak)) int
houji_cpu_online(int)
{
	return -1;
}

__attribute__((weak)) int
houji_cpu_state(int)
{
	return 1;
}

__attribute__((weak)) int32_t
houji_battery_temperature_mc(void)
{
	return 32000;
}

__attribute__((weak)) void
houji_battery_set_display_blank(int)
{
}

__attribute__((weak)) void
houji_cpu_hotplug_wake_hint(void)
{
}

__attribute__((weak)) int
houji_panel_is_blank(void)
{
	return 0;
}

__attribute__((weak)) void
houji_thermal_hid_stats(uint32_t *published, uint64_t *reads)
{
	if (published) *published = 0;
	if (reads) *reads = 0;
}

__attribute__((weak)) uint32_t
native_gpu_trace_snapshot(void *, uint32_t)
{
	return 0;
}

__attribute__((weak)) void
native_adreno_submit_rejected(uint32_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
}
}
