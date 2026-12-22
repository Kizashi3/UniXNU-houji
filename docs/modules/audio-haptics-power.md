# 立体声音频、手电筒、线性马达与温控电源

## 一、双扬声器立体声外放（`drivers/NativeUfs/battery/audio/` + `tools/audio/`）

- **双路 `CS35L41` 功放驱动**：修正 SM8650 `QUP2_SE0` I2C 归属与 400 kHz GENI 时序，独立初始化上下两颗 `CS35L41` 智能功放并稳定锁定 PLL。
- **ADSP AudioReach 通路**：经 GLINK `adsp_apps` / GPR 建链 `AR_SG_SPEAKER` 与 `AR_SG_PLAY`（Secondary LPAIF I2S），通过低 32 位 DMA 环形缓冲零丢包输出 PCM 音频流。
- **原生 CoreAudio HAL（`tools/audio/HoujiAudioPlugIn.c` + `zzyz3-houji-audio-hal-mount.patch` + `zzyz7-houji-rt-quantum-coreaudio.patch`）**：
  - 修正 SM8650 19.2 MHz CoreAudio 时钟基准，以 `DeviceUID="Speaker"`（`BuiltIn`）对接 iOS 18 `VirtualAudio.plugin`；
  - 完整支持侧边物理音量键、控制中心音量条、静音切换与系统/媒体外放。

## 二、可调亮度手电筒（`HoujiTorch.cpp` + `userland/HoujiKeyboardGeometry.mm`）

- 驱动 `PM8550` 闪光灯控制器（`qcom,flash_led@ee00`），通过共享 `houji_spmi_lock()` 避免与物理按键 SPMI 事务冲突；
- 内置每通道电流上限钳位、温控保护与系统关机/重启自动熄灭安全逻辑；
- 在 ADT 声明 `camera-flash = 1` 并通过 `AVFlashlight` 桥接至锁屏、控制中心与灵动岛亮度滑块。

## 三、线性马达触觉反馈（`HoujiHaptics.cpp` + `tools/audio/HoujiAudioPlugIn.c` + `userland/HoujiKeyboardGeometry.mm`）

- 内核侧驱动 `PM8550B HAP525` 高压线性马达，对齐板级动态 VMAX 步进上限、内部升压（`hBoost`）与超时防卡死看门狗；
- `HoujiAudioPlugIn.c` 暴露原生内置 `Actuator`（48 kHz 单声道 Float32，无锁 SPSC 队列与静音急停刹车）；
- 用户态针对 SM8650 19.2 MHz 时钟与系统 CoreHaptics 24 MHz 假设的偏差进行跨进程时间校准，覆盖长按、打字、充电、开关与关机菜单等全场景即时震感。

## 四、温控、DVFS 与电源管理（`package-gpu/` + `drivers/NativeUfs/battery/`）

- **TSENS 温控与 CPU/GPU DVFS（`HoujiThermalProbe.*`, `HoujiDvfs.*`）**：轮询 SM8650 TSENS 传感器与四域 EPSS 状态，协同控制 `1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520` 与 Adreno 750 OPP 档位，并接入系统 `thermalmonitord`。
- **PMIC 电量与充电遥测（`HoujiBattery.*`, `HoujiBattmgr.c`）**：经 ADSP PMIC GLINK 实时上报电池电量百分比、电压、温度与 USB 供电插拔状态。
