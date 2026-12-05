# UniXNU-houji — Xiaomi 14 iOS 16 Port

[简体中文](#简体中文) | [English](#english)

> **项目状态 / Project status:** 实验性开发，不是日常可用系统。  
> **Experimental development — not a daily-driver operating system.**
>
> 本文状态更新于 **2026-12-06**。  
> Status updated on **2026-12-06**.

## 简体中文

### 项目简介

**UniXNU-houji** 是一个基于 [UniXNU](https://github.com/UniXNU/UniXNU) 的**小米 14 社区设备移植项目**，目标是在非 Apple ARM64 硬件上启动并运行 iOS 16。项目以小米 14 的设备代号 **`houji`**、SoC **Qualcomm Snapdragon 8 Gen 3（SM8650）** 和 **Adreno 750** GPU 为硬件基础，围绕 UEFI 启动、XNU 内核适配、存储与显示、GPU 图形加速、无线网络、触控输入和电源管理开展移植。

目前已在真机上进入并流畅操作 **iOS 16.7.16（Build 20H392，Darwin 23.6）** 的锁屏、SpringBoard 主屏、全部 32 个预置系统应用及常用系统界面，显示分辨率为 **1200 × 2670 @ 120Hz**，支持**实验性 Adreno 750 GPU 硬件加速（903 MHz TURBO + 4 缓冲全异步无撕裂 120Hz）**、**225 GiB 可写 APFS Data 卷（关于本机与 iPhone 储存空间统一按 256 GB 与真实可写剩余显示）**、以及 **WCN7850 5G / 2.4G 双频 Wi‑Fi 长稳联网与密码持久化**。

这是一个独立的社区移植项目，**不由 UniXNU 组织官方维护**。

### 硬件与系统目标

| 项目 | 配置 |
| --- | --- |
| 设备 | Xiaomi 14 |
| 设备代号 | `houji` |
| SoC | Qualcomm SM8650 / Snapdragon 8 Gen 3 |
| CPU | 1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520 |
| GPU | Qualcomm Adreno 750 |
| 内存 | 12 GiB |
| 面板 | 1200 × 2670 OLED（120Hz） |
| 存储 | UFS（`win[0]` APFS 系统根卷 + `win[1]` `225 GiB` 可写 APFS Data 卷） |
| 无线芯片 | Qualcomm WCN7850（5G / 2.4G Wi‑Fi） |
| 目标系统 | iOS 16.7.16 / Build 20H392 / Darwin 23.6 |
| 兼容性用户态身份 | iPhone X（`d22ap` / `iPhone10,3`） |
| 渲染方式 | 实验性 Adreno 750 GPU 硬件加速（Metal → `metal2vulkan` → Turnip → NativeAdreno） |

> 这里的 iPhone X 身份是移植环境使用的兼容性配置，并不表示小米 14 使用 iPhone X 的硬件，也不表示完整的 iPhone 功能兼容。

### 当前进展

以下功能已在真机上验证（截至 2026-12-06，主基线 `m2v2303-p3m`）：

| 功能 | 当前状态 |
| --- | --- |
| XNU 启动 | 可稳定启动 XNU 并进入 iOS 16 用户态 |
| CPU / SMP 与调频 | 八核在线；支持 4 域 CPU EPSS 动态调频（DVFS）与 TSENS 温控 |
| 存储与系统应用 | 原生 UFS、含 `Cryptex1,AppOS` 的 APFS 系统根卷与 **`225 GiB` 可写 Data 卷**正常启动；全部 32 个 Apple 预置系统应用已恢复；**关于本机**与 **iPhone 储存空间** 均可正常打开不闪退，统一显示 **`256 GB`** 总容量与 `win[1]` 真实可写剩余空间 |
| 桌面与系统界面 | 锁屏、动态墙纸（`AegirPoster` 零崩溃）、SpringBoard 主屏、负一屏、控制中心、系统音量条、通知中心、App 资源库与系统设置均可正常进入与流畅操作 |
| 显示与背光 | 1200 × 2670 原生分辨率 **120Hz** 输出，支持 **4 缓冲全异步无撕裂展示**（实测零 DPU 冲突/故障）与 MIPI DSI 背光平滑调光 |
| GPU 加速（实验性） | Adreno 750 硬件加速已可用（支持片上 GMEM、GMU 12 档 OPP 最高 `903 MHz` TURBO + `16.5 GB/s` DDR 带宽、XR10 双向桥接与系统实时高斯模糊）；全页面无黑条闪烁、正常 8-bit 色彩 |
| Wi‑Fi（实验性） | WCN7850 **5G + 2.4G 双频 Wi‑Fi（`en0`）** 已通过长稳验证，支持 2.4G ↔ 5G 自由切换、重启后密码持久化、iOS 16 NECP 联网及 Safari 网页浏览（含 `Cryptex1,AppOS` 历史/书签后台） |
| 触控与手势 | 点按、底部上划回桌面、上划停顿进入多任务、左缘返回等全屏手势可用 |
| 物理按键 | 电源键短按锁屏/熄屏与首次秒开屏唤醒、物理音量加减键与系统音量条均可用 |
| 电池与电量变化 | 支持系统设置内开启电池百分比显示，**插线与不插线状态下的实时电量百分比变化**均已通过真机验证 |
| 诊断与恢复 | 支持启动轮次标识、32 MiB 日志窗保留和自动返回 Recovery |

### 技术路线

项目采用 UniXNU 的分层结构，将通用启动能力与设备适配分离：

```text
设备 UEFI
   ↓
UniXNU / DarwinBoot
   ↓
针对 SM8650 与 houji 适配的 XNU
   ↓
原生 UFS + APFS 系统根卷（含 Cryptex1,AppOS & 预置应用）/ 225 GiB 可写 Data 卷
   ↓
Adreno 750 GPU / 120Hz 展示引擎 / WCN7850 5G+2.4G Wi‑Fi / 触控 / 电源与电池驱动
   ↓
iOS 16 用户态 / SpringBoard（Metal → metal2vulkan → Turnip）
```

主要工作包括：

- **UEFI 与启动链：** 完成设备固件适配、启动载荷传递和 XNU 启动。
- **平台、SMP 与调频：** 适配 8 核 CPU、GIC、定时器、跨核唤醒、EPSS CPU DVFS 与 TSENS 温控。
- **存储与系统环境：** 通过 NativeUfs 提供系统根卷与 `225 GiB` 可写 Data 卷，合并 `Cryptex1,AppOS`、恢复完整预置系统应用，并在 VFS `getvolattrlist` 层统一双卷容量上报。
- **GPU 与显示：** 打通 Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno 的 Adreno 750 硬件加速栈，支持 `903 MHz` TURBO、4 缓冲全异步无撕裂 120Hz 展示、XR10 双向桥接与零拷贝直扫路径。
- **网络：** 适配 WCN7850 5G/2.4G 双频 Wi‑Fi（PCIe/MHI/QMI/WMI，32 位原子 DMA 指针、非重叠环布局、PMK 持久化）及 iOS 16 NECP 协议栈兼容。
- **输入：** 适配触控控制器、全屏手势坐标和 PMIC 物理按键。
- **电源与电池：** 实现 OLED 开关、MIPI DSI 背光调光以及基于 ADSP PMIC GLINK 只读协议的插线/不插线实时电量上报。

### 尚未完成与限制

| 方向 | 当前状态 |
| --- | --- |
| A750 GPU 生态与长期稳定性 | 120Hz 系统界面与高斯模糊已稳定无撕裂；更广泛的三方应用 Metal/Vulkan 兼容性与极长时间高负载稳定性仍需持续验证 |
| 无线与外设 | 5G/2.4G Wi‑Fi 已可用；蜂窝网络、蓝牙、扬声器音频、相机和部分传感器尚未接入真机硬件驱动 |
| 系统细节与权限能力 | 部分系统项（如“屏幕使用时间”进入耗时约 24 秒、自动锁定息屏策略等）及完整 iPhone 应用/服务兼容性仍待完善 |
| 安装体验 | 没有通用的一键安装器；系统镜像、Data 种子和分区布局需要按开发记录准备 |

因此，**“能够进入桌面并启用实验性 GPU 加速”不等于“已经可以作为主力系统使用”**。当前成果应理解为设备移植和硬件适配的阶段性进展。

### 仓库与资料

| 仓库 / 资料 | 用途 |
| --- | --- |
| [Kizashi3/UniXNU-houji](https://github.com/Kizashi3/UniXNU-houji) | 本项目的小米 14 设备仓库：板级配置、XNU 补丁、设备驱动、诊断与构建脚本 |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 上游通用构建工具、UEFI 包、OS profile 与可复用组件 |
| [UniXNU 设备列表](https://github.com/UniXNU/UniXNU/blob/main/docs/devices/index.md) | 查看官方与社区设备移植条目 |
| [UniXNU 文档](https://unixnu.com/) | 构建、启动、移植与日志采集指南 |

### 开发与风险声明

- 项目面向**研究、学习和硬件移植验证**，不对刷写造成的分区损坏、数据丢失或设备故障负责。
- 安装或测试前应备份重要数据，并保留可恢复的固件与 Recovery。
- 系统根卷、Data 种子、内核与启动参数必须互相匹配；不要混用不同测试轮的产物。
- Apple 系统文件、固件及供应商二进制文件不随本介绍提供，也不应被随意重新分发。
- 具体构建输入、固定提交和镜像校验值以对应测试轮的记录为准。
- 欢迎提交设备日志、复现步骤、问题报告和经过真机验证的改进；请勿将未上机的结果描述为已支持功能。

---

## English

### Overview

**UniXNU-houji** is an independent community device port built on [UniXNU](https://github.com/UniXNU/UniXNU). Its goal is to boot and run iOS 16 on non-Apple ARM64 hardware, specifically the **Xiaomi 14** with codename **`houji`**, **Qualcomm Snapdragon 8 Gen 3 (SM8650)** and **Adreno 750** GPU.

The project covers UEFI boot, XNU adaptation, storage and display, experimental GPU acceleration, dual-band Wi‑Fi, touch input, and power/battery management. On physical hardware, it runs **iOS 16.7.16 (Build 20H392, Darwin 23.6)** at the panel's native **1200 × 2670 @ 120Hz** resolution with operable SpringBoard, all 32 preinstalled Apple system apps, **experimental Adreno 750 GPU hardware acceleration (903 MHz TURBO + tear-free 4-buffer async 120Hz)**, a **225 GiB writable APFS Data volume (unified 256 GB capacity and true writable free space in About & iPhone Storage)**, and **stable dual-band 5G / 2.4G WCN7850 Wi‑Fi with saved password persistence**.

This is an independent community port and is **not officially maintained by the UniXNU organization**.

### Hardware and Target System

| Item | Configuration |
| --- | --- |
| Device | Xiaomi 14 |
| Codename | `houji` |
| SoC | Qualcomm SM8650 / Snapdragon 8 Gen 3 |
| CPU | 1 × Cortex-X4 + 5 × Cortex-A720 + 2 × Cortex-A520 |
| GPU | Qualcomm Adreno 750 |
| Memory | 12 GiB |
| Panel | 1200 × 2670 OLED (120Hz) |
| Storage | UFS (`win[0]` APFS system root + `win[1]` `225 GiB` writable APFS Data volume) |
| Wireless | Qualcomm WCN7850 (5G / 2.4G Wi‑Fi) |
| Target OS | iOS 16.7.16 / Build 20H392 / Darwin 23.6 |
| Compatibility userland identity | iPhone X (`d22ap` / `iPhone10,3`) |
| Rendering | Experimental Adreno 750 GPU acceleration (Metal → `metal2vulkan` → Turnip → NativeAdreno) |

> The iPhone X identity is a compatibility configuration used by the porting environment. It does not mean the Xiaomi 14 uses iPhone X hardware or guarantees full iPhone feature compatibility.

### Current Progress

The following features are verified on physical hardware (as of 2026-12-06, primary baseline `m2v2303-p3m`):

| Feature | Current State |
| --- | --- |
| XNU boot | Starts XNU reliably and enters iOS 16 userland |
| CPU / SMP & DVFS | Eight cores online with 4-domain EPSS CPU DVFS and TSENS thermal control |
| Storage & system apps | Native UFS, APFS system root (with `Cryptex1,AppOS`) and **`225 GiB` writable Data volume** boot cleanly; all 32 preinstalled Apple system apps are restored; **About** and **iPhone Storage** open without crashing and report unified **`256 GB`** total capacity with true writable `win[1]` free space |
| Desktop & system UI | Lock screen, dynamic wallpaper (`AegirPoster` 0 crashes), SpringBoard home screen, Today View, Control Center, system volume HUD, Notification Center, App Library and Settings are accessible and responsive |
| Display & backlight | Native 1200 × 2670 **120Hz** output with **tear-free 4-buffer async presentation** (zero DPU collisions/faults observed) and smooth MIPI DSI backlight dimming |
| GPU acceleration (experimental) | Adreno 750 hardware acceleration is functional (on-chip GMEM, 12-level GMU OPP up to `903 MHz` TURBO + `16.5 GB/s` DDR bandwidth, bidirectional XR10 bridging, and live system blur); artifact-free with normal 8-bit colors across system pages |
| Wi‑Fi (experimental) | WCN7850 **5G + 2.4G dual-band Wi‑Fi (`en0`)** is verified for long-run stability, seamless 2.4G ↔ 5G band switching, password persistence across reboots, iOS 16 NECP networking, and Safari browsing (with `Cryptex1,AppOS` history/bookmark daemons) |
| Touch and gestures | Taps, bottom swipe home, swipe-and-hold multitasking, and left-edge back gestures work |
| Physical buttons | Short-press power button lock/sleep/instant wake and physical volume up/down buttons with volume HUD work |
| Battery & live level changes | Battery percentage toggle in Settings works, and **real-time battery percentage updates while plugged in or unplugged** are verified on hardware |
| Diagnostics and recovery | Run identification, retained 32 MiB log window and automatic return to Recovery are supported |

### Technical Approach

The project follows UniXNU's layered design, separating reusable boot infrastructure from device-specific integration:

```text
Device UEFI
   ↓
UniXNU / DarwinBoot
   ↓
XNU adapted for SM8650 and houji
   ↓
Native UFS + APFS system root (Cryptex1,AppOS & system apps) / 225 GiB writable Data volume
   ↓
Adreno 750 GPU / 120Hz display engine / WCN7850 5G+2.4G Wi‑Fi / touch / power & battery drivers
   ↓
iOS 16 userland / SpringBoard (Metal → metal2vulkan → Turnip)
```

Major work areas include:

- **UEFI and boot chain:** device firmware adaptation, boot payload handoff and XNU startup.
- **Platform, SMP and DVFS:** 8-core CPU bring-up, GIC, timers, cross-core wake-up, EPSS CPU DVFS and TSENS thermal management.
- **Storage and system environment:** NativeUfs-backed system root and `225 GiB` writable Data windows, merged `Cryptex1,AppOS`, restored preinstalled system apps, and unified VFS `getvolattrlist` storage reporting.
- **GPU and display:** Adreno 750 Metal → `metal2vulkan` → Turnip Darwin → NativeAdreno acceleration stack with `903 MHz` TURBO, tear-free 4-buffer async 120Hz presentation, bidirectional XR10 bridging, and zero-copy scanout support.
- **Networking:** WCN7850 5G/2.4G dual-band Wi‑Fi (PCIe/MHI/QMI/WMI, 32-bit atomic DMA shadow pointers, non-overlapping ring layout, PMK persistence) and iOS 16 NECP ABI compatibility.
- **Input:** touch-controller integration, full-screen gesture coordinates and PMIC physical buttons.
- **Power and battery:** OLED power control, MIPI DSI backlight control, and read-only ADSP PMIC GLINK live plugged/unplugged battery reporting.

### Work in Progress and Limitations

| Area | Current State |
| --- | --- |
| A750 GPU ecosystem & long-run stability | 120Hz system UI and live blur run tear-free; broader third-party Metal/Vulkan app compatibility and extended heavy-load stability remain work in progress |
| Wireless and peripherals | 5G/2.4G Wi‑Fi is functional; cellular, Bluetooth, speaker audio, camera and most sensors remain outside the verified baseline |
| System details & compatibility | Some system settings/features (such as ~24s Screen Time loading and auto-lock behavior) and full iPhone app/service compatibility are still incomplete |
| Installation experience | No universal one-click installer; system images, Data seeds and partition layout must follow the relevant development records |

Reaching an accelerated desktop is a porting milestone, not a daily-driver release.

### Repositories and Documentation

| Repository / Resource | Purpose |
| --- | --- |
| [Kizashi3/UniXNU-houji](https://github.com/Kizashi3/UniXNU-houji) | Xiaomi 14 board configuration, XNU patches, device drivers, diagnostics and build scripts |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Upstream build driver, UEFI package, OS profiles and reusable components |
| [UniXNU device list](https://github.com/UniXNU/UniXNU/blob/main/docs/devices/index.md) | Official and community device-port entries |
| [UniXNU documentation](https://unixnu.com/) | Build, boot, porting and log-capture guides |

### Development and Risk Notice

- This project is intended for **research, education and hardware-porting validation**. It is not responsible for damaged partitions, lost data or device failure caused by flashing or testing.
- Back up important data and preserve a recoverable firmware and Recovery environment before installation or testing.
- The system root, Data seed, kernel and boot arguments must match. Do not mix artifacts from different test rounds.
- Apple system files, firmware and vendor binaries are not distributed with this introduction and must not be redistributed casually.
- Build inputs, pinned revisions and image checksums are defined by the corresponding test records.
- Hardware logs, reproducible steps, issue reports and device-verified improvements are welcome. Do not describe untested results as supported features.
