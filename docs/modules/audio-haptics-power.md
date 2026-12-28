# 立体声音频、麦克风录音、手电筒、线性马达与温控电源

本文档说明 **Xiaomi 14（`houji`，SM8650）** 的 **AudioReach 双扬声器立体声外放**、**WCD939x SoundWire 麦克风录音**、**PM8550 可调亮度手电筒**、**PM8550B 线性马达触觉反馈** 以及 **TSENS 温控、CPU/GPU DVFS 与 PMIC 电量遥测** 的架构、启用配置、验收特征与排错指南。

---

## 一、架构与核心源码映射

| 子系统 | 关键源码 / 补丁 | 核心职责 |
| :--- | :--- | :--- |
| **双扬声器外放与通话听筒** | `drivers/NativeUfs/battery/audio/` + `tools/audio/HoujiAudioPlugIn.c` + `tools/audio/build-houji-audio-hal.py` + `patches/xnu-11417/zzyz3-houji-audio-hal-mount.patch` + `zzyz7-houji-rt-quantum-coreaudio.patch` | 驱动 `QUP2_SE0` 400 kHz I2C 上下两颗 `CS35L41` 功放，经 GLINK `adsp_apps`/GPR 建链 AudioReach（Secondary LPAIF I2S）与低 32 位 DMA 环零丢包输出；HAL 暴露原生 `Speaker (pspk)` 与 `Receiver (prec)` 并对接 `TLMM GPIO 70` 切换（听筒 `gpio70=0, topGain=13, 下扬关`；免提 `gpio70=1, 双扬 gain=18`），支持 VoLTE/VoNR 听筒与免提秒切 |
| **WCD939x 麦克风录音与通话上行** | `drivers/NativeUfs/battery/audio/HoujiAudioProbe.cpp` + `HoujiAudioReach.c/.h` + `tools/audio/HoujiAudioPlugIn.c` | RPMh 投票 `ldob15`/`ldoc3`/`bobb1`、复位 `GPIO 107`、配置 PRM 时钟与 LPI pinctrl、初始化 `VA-Macro`/`TX-Macro` 与 SoundWire Master（`WCD939x devId=0x0223`），打通 AudioReach `CODEC_DMA-LPAIF_RXTX-TX-3` 48 kHz 16-bit 单声道采集；HAL 拆分独立内置单声道 `Codec` 输入设备（`imic`）与自同步 FIFO 读指针，同时支撑语音备忘录录音播放与 VoLTE/VoNR 通话上行 |
| **可调亮度手电筒** | `drivers/NativeUfs/battery/HoujiTorch.cpp` + `userland/HoujiKeyboardGeometry.mm` + `profiles/os/ios-18.6.2-22G100/profile.toml`（`camera-flash = 1`） | 驱动 `PM8550` 闪光灯控制器（`qcom,flash_led@ee00`），走共享 `houji_spmi_lock()` 防 SPMI 冲突；内置通道电流钳位、温控保护与关机自动熄灭，经 `AVFlashlight` 桥接至锁屏、控制中心与灵动岛亮度滑块 |
| **线性马达触觉反馈** | `drivers/NativeUfs/battery/HoujiHaptics.cpp` + `tools/audio/HoujiAudioPlugIn.c` + `userland/HoujiKeyboardGeometry.mm` | 驱动 `PM8550B HAP525` 高压线性马达（板级动态 VMAX、`hBoost` 内部升压与防卡死看门狗）；HAL 暴露 48 kHz Float32 `Actuator`（无锁 SPSC 队列 + 静音急停刹车）；用户态完成 SM8650 19.2 MHz 与 CoreHaptics 24 MHz 时钟跨进程校准 |
| **温控、DVFS 与电池** | `package-gpu/` + `drivers/NativeUfs/battery/`（`HoujiThermalProbe.*`、`HoujiDvfs.*`、`HoujiBattery.*`、`HoujiBattmgr.c`） | 轮询 TSENS 传感器与四域 EPSS 状态，协同调度 `1×X4 + 5×A720 + 2×A520` 与 Adreno 750 OPP 档位并接入 `thermalmonitord`（内置 `houji_ssc_boot_ready()` 休眠热拔核门控，避免无人值守早息屏阻塞 ADSP `sensorspd` 初始化）；经 ADSP PMIC GLINK 实时上报电量百分比、电压、温度与 USB 供电状态 |

---

## 二、前置条件与关键配置项（`board.toml` & `profile.toml`）

- **ADSP 固件**：无需提取至宿主机，系统运行时直接从小米 14 原厂只读分区按需引导 ADSP。
- **CoreAudio HAL & 用户态桥接库**：无需单独手动安装，执行 `scripts/package.sh --no-deps` 时由 `build-houji-runtime.py` 自动调用 `scripts/build-houji-audio-hal.py`（编译 `HoujiAudio.driver`）与编译 `userland/HoujiKeyboardGeometry.mm`，打包进 `NGPUADD2` 并自动签入合并版 TrustCache。
- **关键参数与 ADT 项**：

| 配置项 | 默认值 | 作用 |
| :--- | :--- | :--- |
| `houji-audio=1` | 开启 | 启用 `CS35L41` + ADSP AudioReach 音频通路、核心 HAL 联合挂载与 `Actuator` 触觉通道 |
| `houji-battery-mode=2` | 开启 | 启用 ADSP PMIC GLINK 实时电量与充电状态遥测 |
| `[adt.product.u32] camera-flash` | `1`（在 `profile.toml`） | 向 iOS 系统声明具备闪光灯硬件，使控制中心/锁屏/灵动岛展示手电筒按钮与亮度滑块 |

---

## 三、实操单独重编与实机验收

### 1. 单独重编 CoreAudio HAL（音频/马达迭代调试用）

```bash
cd ~/houji-workspace/UniXNU-houji
python3 scripts/build-houji-audio-hal.py /tmp/out-audio/HoujiAudio.driver
```

完整部署验证仍通过 `bash scripts/package.sh --no-deps` 重新封装 `NGPUADD2` 与 TrustCache 并用 `fastboot boot` 纯内存引导。

### 2. 分项实机验收清单

| 子系统 | 实机操作验收 | 预期日志特征（`syslog` / `info`） |
| :--- | :--- | :--- |
| **立体声扬声器** | 播放音乐/视频，测试上下双扬声器同时发声、侧边音量键与控制中心音量条平滑调节、静音切换有效 | `rtcreportingd`: `CA:com.apple.coreaudio:standalone` 会话正常建立，无持续爆音或掉帧 |
| **麦克风录音** | 打开「语音备忘录」录制语音并回放，确认波形起伏正常、回放人声清晰且不影响双扬声器外放 | `HOUJI-MIC: bringup done ... ready=1`、`HoujiAudio: ReadInput ... peak>0` |
| **手电筒** | 从锁屏或控制中心开启手电筒，拖动灵动岛亮度滑块可见 4 档明显亮度变化；重启/关机自动熄灭 | 无 SPMI 总线锁死，物理按键同时可正常响应 |
| **线性马达** | 连续测试 **长按桌面图标（5 次以上）**、**系统键盘打字**、**插拔充电器**、**拨动设置开关**、**长按电源拉出关机菜单**，均应有清晰且几乎无延迟的即时震感 | 无 20–30 秒级延迟，无单次震动后持续长鸣不刹停 |
| **温控与 DVFS** | 常规桌面与重负载下机身温升可控，高负载自动降频限温 | `HOUJI THERMAL: g=... valid=1 deciC=... cap=.../... trip=910 peak=... inv=0`、`HOUJI GPU DVFS: lvl=... MHz=...` |
| **电池与充电** | 状态栏电量百分比实时变化，插拔 USB 线即时切换充电图标与提示震动 | `houji-ios-remote.py info` 返回真实 `battery_pct`（如 `68.0`） |

---

## 四、常见故障与排错

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| 无声音、媒体播放静音或音量条无响应 | 未开启 `houji-audio=1`，或 `HoujiAudio.driver` 未正确打入 `NGPUADD2` / TrustCache，或缺少 `zzyz3-houji-audio-hal-mount.patch` | 检查 `board.toml` 包含 `houji-audio=1`、核对 `runtime.log` 已编译并签名 `HoujiAudio.driver` |
| 长按桌面图标震动延迟 20–30 秒，或震动不规律 | 用户态缺少 SM8650 19.2 MHz vs 24 MHz CoreHaptics 时钟校准（`HoujiKeyboardGeometry.mm` 未加载），或 `Actuator` 队列积压 | 确认最新 `HoujiKeyboardGeometry.mm` 与 `HoujiAudioPlugIn.c` 已由 `build-houji-runtime.py` 打包并签入 TrustCache |
| 开启手电筒后实体音量/电源键失灵，或按键卡死 | SPMI 事务并发访问冲突 | 确认驱动均走共享 `houji_spmi_lock()`（`HoujiTorch.cpp` + `HoujiPmicButtons.cpp`） |
| 控制中心看不到手电筒图标或亮度滑块灰显 | ADT 缺少 `camera-flash = 1` 或 `HoujiKeyboardGeometry.mm` `AVFlashlight` 桥接未注入 | 核对 `profiles/os/ios-18.6.2-22G100/profile.toml` 中 `camera-flash = 1` 并重新打包 |
| 电量始终固定或无法识别充电插拔 | 缺少 `houji-battery-mode=2` 或 ADSP PMIC GLINK 未就绪 | 核对 `board.toml` 启动参数含 `houji-battery-mode=2`，检查 ADSP 启动日志与原厂分区完整性 |
