# SM8650 温控闭环与电源治理

本文档说明 Xiaomi 14（SM8650）的硬件温度采样、4 域 CPU/GPU 动态调频（DVFS）、iOS 原生 `thermalmonitord` 热传感器桥接、只读电池遥测以及系统级空闲功耗治理。

---

## 一、核心源码位置

| 文件 | 职责 |
| --- | --- |
| `package-gpu/HoujiThermalProbe.cpp` / `HoujiThermalProbe.h` / `HoujiThermalPolicy.h` | SM8650 TSENS v2 硬件温度传感器轮询、4 域 EPSS LMH 状态遥测与温控分级防抖策略 |
| `package-gpu/HoujiDvfs.cpp` / `HoujiDvfsPolicy.h` / `HoujiGpuPolicy.h` | 4 域 CPU EPSS 频率调控与 GPU OPP 热上限协同策略 |
| `vendor/drivers/HoujiHID/HoujiThermalSensors.cpp` | 34 通道 `D22AP` 兼容 `IOHIDEventService` 热传感器发布与 `thermalmonitord` 对接 |
| `vendor/drivers/NativeUfs/battery/*` | 只读 ADSP PMIC GLINK 通道（`QcomGlink` / `QcomSmem` / `QcomSmp2p` / `QcomQrtr` / `HoujiBattmgr` / `HoujiBattery`）实时电量、电压、电流与温度采集 |
| `package-gpu/tests/houji_thermal_host.c` & `houji_dvfs_host.cpp` | 温控分级滞回与 CPU/GPU DVFS 策略的宿主机离线单元测试 |

---

## 二、SM8650 硬件温控闭环

### 1. TSENS v2 传感器与 EPSS LMH 遥测

- 直接映射读取 SM8650 两个 TSENS v2 控制器（`0x0c222000` / `0x0c223000`）全部有效片上传感器温度通道（CPU 大/中/小核、GPU、SoC 热点等），并同步采样 4 个 EPSS 域的硬件限流/热节流（LMH）寄存器状态。
- 策略层在 `HoujiThermalPolicy.h` 中实现迟滞（hysteresis）与去抖（debounce）控制，避免临界温度附近高频振荡。

### 2. 34 通道 `D22AP` 热传感器对接 `thermalmonitord`

- `HoujiThermalSensors.cpp` 以 `IOHIDEventService` 形式向用户态暴露完整的 34 通道 `D22AP` 热传感器拓扑（包括片上节点与电池温度节点），同时通过 `patches/xnu/zzzzzz-houji-bringup-merged.patch` 确保 `HoujiHIDEventService` 对用户态正确符合 `IOHIDEventService` 类型查询。
- iOS 16 原生 `thermalmonitord` 守护进程由此获得真实硬件温度读数，形成「硬件 TSENS/电池采样 → 内核 HID 热事件服务 → iOS 原生 `thermalmonitord` → CPU/GPU DVFS 协同限频」的完整温控闭环。

### 3. 4 域 CPU EPSS DVFS 与 GPU 温控限频

- 覆盖 SM8650 全部 4 个 CPU 频率域（1 × Cortex-X4、3 + 2 × Cortex-A720、2 × Cortex-A520），支持依据负载阶段与热级别实时切换 EPSS 频点。
- 与 `package-gpu` 中的 Adreno 750 GMU OPP 上限联动，在温升区间同步下调 CPU 与 GPU 最高频点。

---

## 三、只读 ADSP PMIC GLINK 电池遥测

- 位于 `vendor/drivers/NativeUfs/battery/`，通过高通 SMEM + SMP2P + GLINK 协议与运行于 ADSP 上的原厂电池管理固件（`battmgr`）建立**严格只读**的遥测会话（不改写原厂快充策略或 PMIC 保护阈值）。
- 向上对接 Apple 电池电源服务，使「设置 → 电池」页面可正常进入，并支持插线与不插线状态下的实时百分比电量、充电状态、电池温度与电流更新。

---

## 四、空闲功耗治理与无效插件隔离

在非 Apple 硬件平台上，部分缺少对应外设的 Apple 守护进程与插件会陷入高频轮询风暴，大幅抬高待机功耗与发热。当前基线实现了以下治理措施：

- **蓝牙音频 HAL 隔离**：在系统启动链中隔离缺失蓝牙芯片驱动的 `BTAudioHALPlugin`，消除其高频空闲自旋轮询。
- **硬件安全飞地进程边界**：隔离强依赖 Apple SEP/FairPlay 硬件的 `fairplayd.H2` 异常重试风暴。
- **无线与图形空闲节流**：WCN7850 驱动启用 STA 节能模式（Powersave）与空闲后台扫描节流；Adreno 750 配合空闲降频与带宽治理，降低桌面静置与轻负载发热。
