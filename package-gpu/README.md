# Xiaomi 14 (`houji`) Adreno 750 GPU, DVFS & Thermal Package

Kernel-side graphics, frequency scaling, and thermal governance sources for **Xiaomi 14 (`houji`, Qualcomm SM8650 / Adreno 750 `0x43051401`)** running **iOS 18.6.2 (`22G100`, `arm64e`)**, compiled into `libHoujiGpu.a` by [`scripts/build-houji-gpu.py`](../scripts/build-houji-gpu.py).

## Components

- **GPU Power, GMU & Command Submission** (`GpuPower.cpp`, `GpuPowerBoard.h`, `GpuCommand.cpp`, `GpuPublish.cpp`, `GpuBridge.h`, `ShengGmuVotes.c`, `GpuKernelStubs.cpp`):
  - Drives SM8650 GCC/GPUCC/CX GDSC, GMU cold start and HFI voting, ARM SMMU-500 context (coherent BO `houji-gpu-coh=7`, hardware CP SMMU aperture `gpu-ttbr=2`, 3.5 MiB LLCC, ASID-wide TLBI), SQE/ZAP initialization, Ring 0 submission (`gpu-preempt=1`), and `NativeAdrenoPublish` / `IOAcceleratorES` publication for **`UniXNU/NativeMetal` V2**.
  - Supports multi-step Adreno 750 GMU OPP scaling coupled with the thermal governor and UBWC 4.0 scanout metadata (`DPU_UBWC_MODE_SHIFT=10`).
- **CPU / GPU Dynamic Frequency Scaling** (`HoujiDvfs.cpp`, `HoujiDvfsPolicy.h`, `HoujiGpuPolicy.h`):
  - Controls all 4 SM8650 CPU EPSS domains (`1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520`) with screen-off wake-boost and thermal OPP coordination.
- **SM8650 Thermal Probe & Governance** (`HoujiThermalProbe.cpp`, `HoujiThermalProbe.h`, `HoujiThermalPolicy.h`):
  - Polls SM8650 TSENS v2 sensors and 4-domain EPSS LMH status with hysteresis/debouncing, integrating with `D73AP` `thermalmonitord`.
- **Host Unit Tests** (`tests/houji_thermal_host.c`, `tests/houji_dvfs_host.cpp`):
  - Offline C/C++ unit tests covering TSENS parsing, thermal hysteresis, and CPU/GPU DVFS policy transitions.

## Running Host Unit Tests

```sh
cc -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_thermal_host.c -o /tmp/houji_thermal_host && /tmp/houji_thermal_host
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_dvfs_host.cpp -o /tmp/houji_dvfs_host && /tmp/houji_dvfs_host
```

See [`docs/modules/display-and-graphics.md`](../docs/modules/display-and-graphics.md) and [`docs/modules/audio-haptics-power.md`](../docs/modules/audio-haptics-power.md) for architecture details.
