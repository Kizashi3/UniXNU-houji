# UniXNU-houji — Xiaomi 14 iOS 16 Port

[简体中文](#简体中文) | [English](#english)

> **项目状态 / Project status:** 实验性社区移植项目，处于持续研发阶段，非日常主力操作系统。  
> **Experimental community device port under active development — not a daily-driver operating system.**
>
> 本文状态更新于 **2026-12-06**。  
> Status updated on **2026-12-06**.

## 简体中文

### 项目简介

**UniXNU-houji** 是一个基于 [UniXNU](https://github.com/UniXNU/UniXNU) 的 **Xiaomi 14 社区设备移植项目**，致力于在非 Apple ARM64 移动平台上实现 iOS 16 的完整引导与硬件栈适配。本项目面向设备代号 **`houji`**，以 **Qualcomm Snapdragon 8 Gen 3（SM8650）** 平台与 **Adreno 750** GPU 为硬件目标，覆盖 UEFI/DarwinBoot 引导链、XNU 内核板级适配、存储与文件系统、120 Hz 显示与现代背光架构、实验性 GPU 硬件加速、热管理与动态调频（DVFS）、原生双频 Wi‑Fi、触控输入以及只读电池遥测等核心子系统。

当前版本可在真机上引导并运行 **iOS 16.7.16（Build 20H392，Darwin 23.6）** 用户态环境，支持原生 **`1200 × 2670 @ 120 Hz`** 显示与现代 `CoreBrightness` 背光调光、实验性 Adreno 750 GPU 硬件加速、SM8650 硬件温控闭环与功耗治理、`225 GiB` 可写 APFS Data 卷及完整 32 个预置系统应用、以及 WCN7850 `5 GHz / 2.4 GHz` 双频 Wi‑Fi。

这是一个独立的社区移植项目，**不由 UniXNU 组织官方维护**。

### 硬件与系统目标

| 项目 | 配置 |
| --- | --- |
| 设备 | Xiaomi 14 |
| 设备代号 | `houji` |
| SoC | Qualcomm SM8650（Snapdragon 8 Gen 3） |
| CPU 集群 | 1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520（4 域 EPSS） |
| GPU | Qualcomm Adreno 750（GMU 硬件调频） |
| 内存 | 12 GiB |
| 显示面板 | `1200 × 2670` OLED（120 Hz，MIPI DSI 命令模式） |
| 存储布局 | 原生 UFS（`win[0]` APFS 系统根卷 + `win[1]` `225 GiB` 可写 APFS Data 卷） |
| 无线子系统 | Qualcomm WCN7850（PCIe/MHI/QMI/WMI，`5 GHz / 2.4 GHz` Wi‑Fi） |
| 目标系统 | iOS 16.7.16 / Build 20H392 / Darwin 23.6 |
| 兼容性用户态标识 | iPhone X（`d22ap` / `iPhone10,3`） |
| 图形渲染管线 | 实验性 Adreno 750 硬件加速（Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno） |

> 注：`d22ap` / iPhone X 身份仅作为移植环境下的用户态兼容性配置，不代表目标设备具备 Apple 专有硬件模块（如 SEP / FairPlay 安全飞地），亦不保证完整 iPhone 生态兼容。

### 当前功能工作状态

| 子系统 / 功能 | 当前工作状态 |
| --- | --- |
| XNU 引导与启动画面 | 支持纯净原生启动画面与稳定的 XNU 内核引导，正常进入 iOS 16 用户态 |
| CPU / SMP 与热管理闭环 | 8 核 SMP 完整在线；支持 4 域 CPU EPSS 动态调频（DVFS）、SM8650 TSENS v2 硬件温度采样、EPSS LMH 状态遥测及多通道 `IOHIDEventService` 热传感器闭环对接原生 `thermalmonitord`，协同 CPU/GPU 温控限频与空闲功耗治理 |
| 存储、系统应用与本地化 | 原生 UFS、合并 `Cryptex1,AppOS` 的只读 APFS 系统根卷及 `225 GiB` 可写 APFS Data 卷正常工作；全部 32 个 Apple 预置系统应用已恢复；**关于本机**与 **iPhone 储存空间**均可正常打开不闪退，统一上报 `256 GB` 标称容量与真实可写可用空间；自动时区（`Asia/Shanghai`）及「日期与时间」设置页面可正常进入 |
| 桌面、相册与系统界面 | 锁屏、动态墙纸（`AegirPoster`）、SpringBoard 主屏、负一屏、控制中心、系统音量条、通知中心、App 资源库与系统设置均可正常进入与操作；相册应用启动、系统截图保存、图库全屏浏览与系统级实时毛玻璃渲染均正常工作 |
| 显示管线与现代背光架构 | 原生 `1200 × 2670 @ 120 Hz` 4 缓冲全异步无撕裂展示链路与单层 GPU 合成；通过 `AppleCLCD` 现代背光架构（`new-backlight-architecture`、物理校准参数与感知亮度查找表）衔接 `CoreBrightness` 及 MIPI DSI DCS `0x51` 调光，支持控制中心与系统设置内平滑亮度调节，以及唤醒首帧同步的平滑亮屏过渡 |
| GPU 硬件加速（实验性） | Adreno 750 硬件加速管线可用，支持片上 GMEM、GMU 多档 OPP 动态调频（最高 `903 MHz` TURBO）与 `16.5 GB/s` 内存带宽、XR10 双向格式桥接及系统实时高斯模糊 |
| 无线网络（实验性） | WCN7850 `5 GHz / 2.4 GHz` 双频 Wi‑Fi（`en0`）可用，支持双频切换、重启后凭证持久化、STA 节能模式、空闲扫描节流、iOS 16 NECP 协议栈及 Safari 网页浏览（含 `Cryptex1,AppOS` 后台服务） |
| 触控与系统手势 | 原生全屏触控，支持点按、底部上划回桌面、上划停顿进入多任务及左缘返回手势 |
| 实体按键与息屏唤醒 | **电源键短按锁屏/熄屏与首次秒开屏唤醒**、实体音量加减键及系统音量 HUD 均正常工作 |
| 电源与电池遥测 | 支持在系统设置内开启电池百分比显示，基于 ADSP PMIC GLINK 只读协议实现**插线与不插线状态下的实时电量**更新 |
| 诊断与恢复机制 | 支持启动轮次标识、常驻 `32 MiB` 内核/控制台日志窗及自动返回 Recovery |

### 技术架构

项目沿用 UniXNU 的分层架构，将通用引导框架与 SM8650 / `houji` 板级实现解耦：

```text
Device UEFI
   ↓
UniXNU / DarwinBoot
   ↓
XNU Kernel adapted for SM8650 & houji
   ↓
NativeUfs + APFS System Root (Cryptex1,AppOS & System Apps) / 225 GiB Writable Data Volume
   ↓
Adreno 750 GPU / 120 Hz Display & Modern Backlight / TSENS v2 Thermal Loop / WCN7850 Wi‑Fi / Touch & PMIC
   ↓
iOS 16 Userland / SpringBoard (Metal → metal2vulkan → Turnip Darwin)
```

核心工程模块包括：

- **UEFI 与引导链**：板级固件适配、载荷封装（内核、ADT、TrustCache、GPU Addon、无线固件）与 XNU 引导交接。
- **平台、SMP 与温控功耗治理**：8 核 PSCI 启动、GIC 与系统定时器、4 域 EPSS CPU DVFS、SM8650 TSENS v2 + LMH 遥测、34 路 `D22AP` `IOHIDEventService` 热传感器桥接（对接 `thermalmonitord`）以及无硬件后台插件隔离。
- **存储与 VFS 适配**：基于 NativeUfs 的双窗口 APFS 系统根卷与 `225 GiB` 可写 Data 卷、`Cryptex1,AppOS` 合并、预置应用恢复以及 VFS `getvolattrlist` 容量统一上报。
- **图形加速与显示引擎**：Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno 渲染管线（片上 GMEM、GMU 多档 OPP 与热控联动、XR10 双向桥接）、4 缓冲异步无撕裂 120 Hz 展示链路、单层 GPU 合成（`CA_DISABLE_DETACHED`）以及基于 `new-backlight-architecture` 与 MIPI DSI DCS `0x51` 的现代背光及唤醒首帧同步机制。
- **网络协议栈**：WCN7850 原生 PCIe/MHI/QMI/WMI 驱动（32 位原子 DMA 影子指针、非重叠环形队列布局、STA 节能与扫描节流、凭据持久化）及 iOS 16 NECP ABI 兼容。
- **输入与电源管理**：原生多点触控与全屏边缘手势映射、PMIC 实体按键、OLED 电源控制以及 ADSP PMIC GLINK 只读实时电量遥测。

### 尚未完成与已知限制

| 方向 | 当前状态 |
| --- | --- |
| 图形生态与三方兼容性 | 系统界面、动态墙纸与实时模糊已可运行；更广泛的三方 Metal / Vulkan 应用兼容性与深度空闲内存带宽释放（GMU `bw=0`）仍在完善中 |
| 无线与板载外设 | 双频 Wi‑Fi 已接入；蜂窝基带、蓝牙、扬声器音频、相机及部分板载传感器尚未接入真机硬件驱动 |
| 系统特性与硬件安全边界 | 部分系统功能（如「屏幕使用时间」持久化、自动锁定息屏策略）尚待进一步完善；依赖 Apple Silicon 专有硬件安全飞地（SEP / FairPlay / BAA）加密签发的服务（如原生天气 WeatherKit）因硬件平台差异无法支持 |
| 部署与安装体验 | 当前无通用一键安装工具；系统根卷、Data 种子、内核镜像与启动参数须按对应开发基线严格匹配 |

能够启动并运行具备硬件加速与温控闭环的 iOS 桌面属于阶段性移植里程碑，不代表可作为日常主力系统使用。

### 一键出包（Fork + GitHub Actions）

本仓库已参照 [UniXNU 设备打包规范](https://unixnu.com/zh/porting/packaging) 接入 TOML 驱动的一键打包脚本（`scripts/package.sh` + `.github/workflows/package.yml`），搭配纯源码 UEFI 仓库 [`Kizashi3/uefi-houji`](https://github.com/Kizashi3/uefi-houji) 使用，零版权二进制入库：

1. **Fork 本仓库**至你的个人 GitHub 账号；
2. 在 Fork 仓库的 **Settings → Secrets and variables → Actions** 中新增 Repository Secret `UNIXNU_UNIQUE_CHIP_ID`（本机 8 位十六进制平台种子，镜像会将其编入 ADT，仅对本机有效）；
3. 进入 **Actions → `package` → Run workflow**，保持默认参数点击运行；
4. 构建完成后下载有效期 1 天的私有产物 `images-16`（内含 `boot.img`、`payload.img`、`kernel.macho` 与 `package.manifest.json`），随后立即删除该次运行记录（`gh run delete <run-id>`）；
5. 在完成一次性 `userdata` 部署（`merged-root` 与 `data-seed-225g`）后，使用 `fastboot boot boot.img` 启动。

> 固件输入由 `board.toml` 的 `[firmware.image]` 与 `[firmware.linux_firmware]` 钉住官方源，CI 并发分段下载校验、提取所需输入后立即删除源包；本地构建亦可执行 `scripts/package.sh --check` 进行离线自检。

### 构建指南与技术文档

本仓库严格遵循 UniXNU 规范，**不分发** Apple IPSW、系统根卷、Data 种子、Qualcomm 固件或预编译 `boot.img`。如需基于本仓库从零复现构建，或深入了解各子系统实现，请查阅 `docs/` 目录：

- [文档总索引与目录结构](docs/README.md)
- [从零构建 Xiaomi 14 (`houji`) iOS 16 移植包完整指南](docs/build-guide.md)
- [UniXNU 合规与分发规范](docs/compliance-and-redistribution.md) 与 [专有输入清单 (`proprietary-files.txt`)](proprietary-files.txt)
- 子系统模块文档：[引导链与 UEFI](docs/modules/boot-and-uefi.md) · [XNU 补丁与预链接](docs/modules/xnu-patches.md) · [120 Hz 显示与现代背光](docs/modules/display-and-backlight.md) · [Adreno 750 GPU 加速](docs/modules/gpu-and-graphics.md) · [SM8650 温控与电源治理](docs/modules/thermal-and-power.md) · [WCN7850 原生 Wi-Fi](docs/modules/wifi-and-networking.md) · [原生 UFS 存储与输入](docs/modules/storage-and-input.md) · [CI 工作流与校验](docs/modules/ci-and-verification.md)

### 仓库与参考资料

| 仓库 / 资料 | 用途 |
| --- | --- |
| [Kizashi3/UniXNU-houji](https://github.com/Kizashi3/UniXNU-houji) | Xiaomi 14 板级配置、XNU 补丁集、板级驱动、诊断工具与 CI 构建脚本 |
| [Kizashi3/uefi-houji](https://github.com/Kizashi3/uefi-houji) | Xiaomi 14 纯源码 Mu-Silicium UEFI 固件树（零高通二进制，含 WCN7850 PCIe 与 DarwinBoot 交接） |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 上游通用构建框架、UEFI 引导包、OS Profile 与公共组件 |
| [UniXNU 设备列表](https://github.com/UniXNU/UniXNU/blob/main/docs/devices/index.md) | 官方与社区设备移植索引 |
| [UniXNU 文档](https://unixnu.com/) | 构建、引导、设备移植与日志分析文档 |

### 开发与风险声明

- 本项目仅面向**操作系统研究、学习交流与硬件移植验证**，不对因刷写或测试导致的分区损坏、数据丢失或设备故障承担责任。
- 进行任何引导或部署操作前，请完整备份重要数据，并保留可恢复的原厂固件与 Recovery 环境。
- 系统根卷、Data 种子、内核镜像、用户态 Addon 与启动参数必须版本匹配，请勿混用不同基线产物。
- 本仓库不分发任何 Apple 专有系统文件、闭源固件或供应商二进制文件，亦不鼓励任何未经授权的再分发。
- 欢迎提交可复现的问题报告、技术讨论与经过验证的工程改进；请勿将未经实机验证的结果描述为已支持特性。

---

## English

### Overview

**UniXNU-houji** is an independent community device port built on [UniXNU](https://github.com/UniXNU/UniXNU), targeting iOS 16 bring-up on non-Apple ARM64 mobile hardware. Built around the **Xiaomi 14** (codename **`houji`**), **Qualcomm Snapdragon 8 Gen 3 (SM8650)** SoC, and **Adreno 750** GPU, the project spans UEFI/DarwinBoot handoff, XNU kernel board bring-up, native UFS/APFS storage, 120 Hz display presentation and modern backlight control, experimental GPU hardware acceleration, closed-loop thermal and DVFS governance, native dual-band Wi‑Fi, touch/button input, and read-only battery telemetry.

On target hardware, the port boots **iOS 16.7.16 (Build 20H392, Darwin 23.6)** into an operable SpringBoard desktop at the panel's native **`1200 × 2670 @ 120 Hz`** resolution, featuring modern nits-based `CoreBrightness` backlight control, experimental Adreno 750 hardware acceleration, SM8650 TSENS v2 thermal governance with `thermalmonitord` integration, a `225 GiB` writable APFS Data volume with all 32 preinstalled Apple system apps restored, and native WCN7850 `5 GHz / 2.4 GHz` dual-band Wi‑Fi.

This is an independent community port and is **not officially maintained by the UniXNU organization**.

### Hardware and Target Platform

| Item | Specification |
| --- | --- |
| Device | Xiaomi 14 |
| Codename | `houji` |
| SoC | Qualcomm SM8650 (Snapdragon 8 Gen 3) |
| CPU Topology | 1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520 (4-domain EPSS) |
| GPU | Qualcomm Adreno 750 (GMU-managed OPP scaling) |
| Memory | 12 GiB |
| Display Panel | `1200 × 2670` OLED (120 Hz, MIPI DSI command mode) |
| Storage Layout | Native UFS (`win[0]` APFS system root + `win[1]` `225 GiB` writable APFS Data volume) |
| Wireless | Qualcomm WCN7850 (PCIe/MHI/QMI/WMI, `5 GHz / 2.4 GHz` Wi‑Fi) |
| Target OS | iOS 16.7.16 / Build 20H392 / Darwin 23.6 |
| Compatibility Userland Identity | iPhone X (`d22ap` / `iPhone10,3`) |
| Graphics Pipeline | Experimental Adreno 750 acceleration (Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno) |

> Note: The `d22ap` / iPhone X identity is solely a userland compatibility profile for the porting environment. It does not imply Apple proprietary hardware modules (such as SEP / FairPlay) or full iPhone ecosystem compatibility.

### Current Functional Status

| Subsystem / Feature | Current Status |
| --- | --- |
| XNU Boot & Splash | Reliable XNU boot with clean native boot splash into iOS 16 userland |
| CPU / SMP & Closed-Loop Thermal Governance | 8-core SMP online; 4-domain EPSS CPU DVFS, SM8650 TSENS v2 hardware telemetry, EPSS LMH monitoring, and multi-channel `IOHIDEventService` thermal sensors feeding native `thermalmonitord` with thermal-coupled CPU/GPU frequency governance and idle daemon overhead isolation |
| Storage, System Apps & Localization | Native UFS, merged `Cryptex1,AppOS` read-only APFS system root, and `225 GiB` writable APFS Data volume operate normally; all 32 preinstalled Apple system apps are restored; **About** and **iPhone Storage** open cleanly without crashing and report unified `256 GB` nominal capacity with true writable free space; automatic timezone (`Asia/Shanghai`) and Settings → Date & Time work cleanly |
| Desktop, Photos & System UI | Lock screen, dynamic wallpapers (`AegirPoster`), SpringBoard home screen, Today View, Control Center, system volume HUD, Notification Center, App Library, and Settings are accessible and responsive; Photos launch, screenshot persistence, full-screen library browsing, and live system translucency/blur work properly |
| Display Pipeline & Modern Backlight Architecture | Native `1200 × 2670 @ 120 Hz` 4-buffer asynchronous tear-free presentation with single-layer GPU compositing; `AppleCLCD` modern backlight architecture (`new-backlight-architecture`, calibration parameters, and perceptual luminance LUT) integrated with `CoreBrightness` and MIPI DSI DCS `0x51` dimming, supporting smooth brightness control in Control Center and Settings as well as wake-on-first-frame smooth ramp-up |
| GPU Acceleration (Experimental) | Adreno 750 hardware acceleration pipeline functional with on-chip GMEM, multi-level GMU OPP scaling up to `903 MHz` TURBO and `16.5 GB/s` memory bandwidth, bidirectional XR10 format bridging, and live Gaussian blur |
| Wi‑Fi (Experimental) | Native WCN7850 `5 GHz / 2.4 GHz` dual-band Wi‑Fi (`en0`) supporting seamless band switching, persistent credentials across reboots, STA powersave, idle scan pacing, iOS 16 NECP networking, and Safari web browsing (with `Cryptex1,AppOS` daemons) |
| Touch & System Gestures | Native full-screen multi-touch supporting taps, bottom swipe home, swipe-and-hold multitasking, and left-edge back navigation |
| Physical Buttons & Sleep/Wake | **Short-press power button lock/sleep and instant wake**, physical volume up/down buttons, and system volume HUD work properly |
| Power & Battery Telemetry | Battery percentage toggle in Settings works, with **real-time battery level reporting while plugged in or unplugged** via read-only ADSP PMIC GLINK |
| Diagnostics & Recovery | Supports run identification tags, retained `32 MiB` kernel/console log window, and automatic return to Recovery |

### Technical Architecture

The port follows UniXNU's layered architecture, separating reusable boot infrastructure from SM8650 / `houji` platform integration:

```text
Device UEFI
   ↓
UniXNU / DarwinBoot
   ↓
XNU Kernel adapted for SM8650 & houji
   ↓
NativeUfs + APFS System Root (Cryptex1,AppOS & System Apps) / 225 GiB Writable Data Volume
   ↓
Adreno 750 GPU / 120 Hz Display & Modern Backlight / TSENS v2 Thermal Loop / WCN7850 Wi‑Fi / Touch & PMIC
   ↓
iOS 16 Userland / SpringBoard (Metal → metal2vulkan → Turnip Darwin)
```

Key engineering areas include:

- **UEFI and Boot Chain:** board firmware handoff, payload packaging (kernel, ADT, TrustCache, GPU Addon, wireless firmware), and XNU bootstrap.
- **Platform, SMP, Thermal and Power Governance:** 8-core PSCI bring-up, GIC and architectural timers, 4-domain EPSS CPU DVFS, SM8650 TSENS v2 + LMH telemetry, 34-channel `D22AP` `IOHIDEventService` thermal bridging into `thermalmonitord`, and isolation of unsupported background HAL plugins.
- **Storage and VFS Integration:** NativeUfs dual-window APFS system root and `225 GiB` writable Data volume, merged `Cryptex1,AppOS`, restored preinstalled system apps, and unified VFS `getvolattrlist` storage capacity reporting.
- **Graphics and Display Engine:** Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno acceleration stack (on-chip GMEM, thermal-coupled GMU OPP scaling, bidirectional XR10 bridging), 4-buffer asynchronous tear-free 120 Hz presentation, single-layer GPU compositing (`CA_DISABLE_DETACHED`), and `new-backlight-architecture` MIPI DSI DCS `0x51` backlight with wake-on-first-frame synchronization.
- **Networking Stack:** native WCN7850 PCIe/MHI/QMI/WMI driver (32-bit atomic DMA shadow pointers, non-overlapping ring layout, STA powersave and scan pacing, credential persistence) and iOS 16 NECP ABI compatibility.
- **Input and Power Management:** native multi-touch and edge gesture geometry, PMIC hardware keys, OLED panel power control, and read-only ADSP PMIC GLINK live battery reporting.

### Work in Progress and Limitations

| Area | Current State |
| --- | --- |
| Graphics Ecosystem & Deep Idle | System UI, dynamic wallpapers, and live blur are operational; broader third-party Metal/Vulkan application compatibility and deep idle memory bandwidth release (GMU `bw=0`) remain work in progress |
| Wireless & Peripherals | Dual-band Wi‑Fi is integrated; cellular baseband, Bluetooth, speaker audio, camera, and additional onboard sensors do not yet have hardware drivers |
| System Features & Hardware Security Boundaries | Selected system capabilities (such as Screen Time persistence and auto-lock idle policy) need further refinement; services requiring Apple Silicon proprietary hardware attestation (SEP / FairPlay / BAA, such as native WeatherKit) cannot be supported due to platform hardware boundaries |
| Deployment Experience | No universal one-click installer; system root, Data seed, kernel image, userland addon, and boot arguments must match a consistent build baseline |

Booting an accelerated, thermally managed desktop represents an engineering porting milestone rather than a daily-driver operating system release.

### One-Click Packaging (Fork + GitHub Actions)

Following the [UniXNU device packaging contract](https://unixnu.com/zh/porting/packaging), this repository provides a TOML-driven packaging pipeline (`scripts/package.sh` + `.github/workflows/package.yml`) paired with the pure-source UEFI repository [`Kizashi3/uefi-houji`](https://github.com/Kizashi3/uefi-houji), with zero copyrighted binaries committed to Git:

1. **Fork this repository** to your personal GitHub account.
2. Add repository secret `UNIXNU_UNIQUE_CHIP_ID` under **Settings → Secrets and variables → Actions** (your device's 8-hex-digit platform seed; baked into the ADT so the images belong to one device alone).
3. Open **Actions → `package` → Run workflow** and start the run.
4. Download the 1-day artifact `images-16` (`boot.img`, `payload.img`, `kernel.macho`, and `package.manifest.json`), then delete the workflow run (`gh run delete <run-id>`).
5. After one-time `userdata` deployment (`merged-root` and `data-seed-225g`), boot with `fastboot boot boot.img`.

> Stock firmware inputs are pinned in `board.toml` (`[firmware.image]` and `[firmware.linux_firmware]`): CI streams official archives via concurrent HTTP Range requests, extracts only required inputs, and immediately deletes the source archive. Run `scripts/package.sh --check` locally for preflight validation.

### Build Guide and Technical Documentation

This repository follows UniXNU compliance rules and **does not redistribute** Apple IPSW files, OS/Data disk images, Qualcomm proprietary firmware blobs, or prebuilt `boot.img` images. See `docs/` for the full reproducible build pipeline and per-subsystem engineering documentation:

- [Documentation Index & Repository Layout](docs/README.md)
- [End-to-End Build & Packaging Guide](docs/build-guide.md)
- [UniXNU Compliance & Redistribution Policy](docs/compliance-and-redistribution.md) and [`proprietary-files.txt`](proprietary-files.txt)
- Subsystem Modules: [Boot & UEFI](docs/modules/boot-and-uefi.md) · [XNU Patches & Prelink](docs/modules/xnu-patches.md) · [120 Hz Display & Modern Backlight](docs/modules/display-and-backlight.md) · [Adreno 750 GPU](docs/modules/gpu-and-graphics.md) · [SM8650 Thermal & Power](docs/modules/thermal-and-power.md) · [WCN7850 Native Wi-Fi](docs/modules/wifi-and-networking.md) · [NativeUfs Storage & Input](docs/modules/storage-and-input.md) · [CI & Verification](docs/modules/ci-and-verification.md)

### Repositories and Documentation

| Repository / Resource | Purpose |
| --- | --- |
| [Kizashi3/UniXNU-houji](https://github.com/Kizashi3/UniXNU-houji) | Xiaomi 14 board configuration, XNU patch series, device drivers, diagnostics, and CI workflows |
| [Kizashi3/uefi-houji](https://github.com/Kizashi3/uefi-houji) | Pure-source Xiaomi 14 Mu-Silicium UEFI firmware tree (zero Qualcomm binaries; includes WCN7850 PCIe & DarwinBoot handoff) |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Upstream build system, UEFI package, OS profiles, and reusable components |
| [UniXNU Device List](https://github.com/UniXNU/UniXNU/blob/main/docs/devices/index.md) | Official and community device port directory |
| [UniXNU Documentation](https://unixnu.com/) | Build, boot, porting, and log-analysis guides |

### Development and Risk Notice

- This project is intended strictly for **operating-system research, education, and hardware-porting validation**. No liability is assumed for partition damage, data loss, or hardware malfunction caused by flashing or testing.
- Always back up critical data and retain recoverable stock firmware and Recovery access prior to any deployment or testing.
- System root, Data seed, kernel image, userland addon, and boot arguments must remain version-matched; do not mix artifacts across baselines.
- Apple system files, proprietary firmware, and vendor binaries are not distributed in this repository and must not be redistributed without authorization.
- Reproducible issue reports, engineering feedback, and hardware-verified contributions are welcome. Do not represent unverified behavior as supported functionality.
