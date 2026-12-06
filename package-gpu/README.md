# Xiaomi 14 (`houji`) Adreno 750 GPU, DVFS & Thermal Package

Kernel-side graphics, frequency scaling, and thermal governance sources for **Xiaomi 14 (`houji`, Qualcomm SM8650 / Adreno 750 `0x43051401`)**, compiled into `libHoujiGpu.a` by [`scripts/build-houji-gpu.py`](../scripts/build-houji-gpu.py).

## Components

- **GPU Power, GMU & Command Submission** (`GpuPower.cpp`, `GpuPowerBoard.h`, `GpuCommand.cpp`, `GpuPublish.cpp`, `GpuBridge.h`, `ShengGmuVotes.c`, `GpuKernelStubs.cpp`):
  - Drives SM8650 GCC/GPUCC/CX GDSC, GMU cold start and HFI voting, ARM SMMU-500 context (with coherent `ownedCoherent` + ASID-wide TLBI), SQE/ZAP initialization, and `NativeAdrenoPublish` / `IOAcceleratorES` publication for iOS 16 Metal (`metal2vulkan` + Turnip Darwin).
  - Supports multi-step Adreno 750 GMU OPP scaling (`231 MHz` to `903 MHz` TURBO, up to `16.5 GB/s` DDR bandwidth) coupled with the thermal governor.
- **CPU / GPU Dynamic Frequency Scaling** (`HoujiDvfs.cpp`, `HoujiDvfsPolicy.h`, `HoujiGpuPolicy.h`):
  - Controls all 4 SM8650 CPU EPSS domains (`1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520`) and coordinates thermal frequency caps with GPU OPP limits.
- **SM8650 Thermal Probe & Governance** (`HoujiThermalProbe.cpp`, `HoujiThermalProbe.h`, `HoujiThermalPolicy.h`):
  - Polls SM8650 TSENS v2 sensors and 4-domain EPSS LMH status with hysteresis/debouncing, feeding the 34-channel `D22AP` `IOHIDEventService` thermal sensors (`vendor/drivers/HoujiHID/HoujiThermalSensors.cpp`) for native `thermalmonitord`.
- **Host Unit Tests** (`tests/houji_thermal_host.c`, `tests/houji_dvfs_host.cpp`):
  - Offline C/C++ unit tests covering TSENS parsing, thermal hysteresis, and CPU/GPU DVFS policy transitions.

## Running Host Unit Tests

```sh
cc -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_thermal_host.c -o /tmp/houji_thermal_host && /tmp/houji_thermal_host
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_dvfs_host.cpp -o /tmp/houji_dvfs_host && /tmp/houji_dvfs_host
```

See [`docs/modules/gpu-and-graphics.md`](../docs/modules/gpu-and-graphics.md) and [`docs/modules/thermal-and-power.md`](../docs/modules/thermal-and-power.md) for full architecture documentation.
