# UniXNU-houji

Xiaomi 14 (`houji`, SM8650) — **iOS 18.6.2 (`22G100`, `arm64e`)** Community Device Port for [UniXNU](https://github.com/UniXNU/UniXNU)

> 点击下方语言栏即可在当前页面原地展开或收起对应语言，无需跳转页面。  
> Click a language bar below to expand or collapse in place without leaving this page.

<details open>
<summary><strong>简体中文（点击收起 / 展开）</strong></summary>

本仓库是 **Xiaomi 14（代号 `houji`，高通骁龙 8 Gen 3 / SM8650）** 在 [UniXNU](https://github.com/UniXNU/UniXNU) 框架下的独立社区设备支持仓库，目标运行环境为 **iOS 18.6.2（`22G100`，`arm64e`，4 KiB 页）**。

本仓库仅托管开源内核补丁、板级驱动源码、用户态适配组件、构建脚本与技术文档。依据 UniXNU 合规规范，**仓库中不包含任何 Apple IPSW/镜像、高通或厂商专有固件二进制、预编译产物、启动镜像或个人凭证**，详情请参阅 [合规与分发规范](docs/compliance-and-redistribution.md)。

---

## 平台概览

| 项目 | 规格 |
| :--- | :--- |
| **目标硬件** | Xiaomi 14（`houji`，Qualcomm SM8650 / Adreno 750 / WCN7850 / UFS 4.0） |
| **目标系统** | iOS 18.6.2（Build `22G100`，`arm64e`，4 KiB 虚拟页） |
| **系统内核** | `xnu-11417.140.69`（Darwin 24.6.0）+ 34-root `XnuPrelink` |
| **设备形态定义** | `iPhone15,2`（`D73AP`，灵动岛与 120 Hz 全面屏几何参数） |
| **图形渲染栈** | `Adreno740` 内核驱动 + `UniXNU/NativeMetal`（原生 Metal 渲染管线，无转译层） |
| **许可证** | 遵循仓库各组件源码声明（基于 UniXNU 开源体系） |

---

## 已验证功能

下表所列各项均已在 Xiaomi 14（`houji`）实机环境下完成端到端功能验证。

| 子系统 | 实机验证说明 |
| :--- | :--- |
| **引导与双系统** | 支持通过 Fastboot 纯内存临时引导（不改写原厂分区）；亦提供基于 UEFI（SharkyBoot）的独立双系统启动菜单方案，保留原厂 HyperOS 不变，脱离数据线即可通过实体按键冷启 iOS 18.6.2、HyperOS、Recovery 或 Fastboot。 |
| **存储与数据持久化** | 原生驱动 SM8650 UFS 4.0 控制器（多槽位并发队列与零拷贝 DMA），于设备独立分区（`sda34`）挂载只读系统卷与 100 GiB 可写 APFS 用户数据卷；已安装应用、相册与系统配置在重启后完整保留，“关于本机”容量信息及“iPhone 储存空间”分类统计正常。 |
| **屏幕显示** | 基于 SM8650 DPU 10.0 实现硬件图层直扫输出（默认启用 UBWC 4.0 帧缓冲压缩与硬件中断垂直同步），支持最高 120 Hz 刷新率；整机按 `iPhone15,2`（`D73AP`）规范呈现灵动岛、屏幕圆角与状态栏布局。 |
| **背光控制** | 接入系统原生亮度调节链路，支持通过控制中心与系统设置平滑调节面板物理亮度，支持自动息屏与休眠唤醒。 |
| **触控与交互手势** | 原生驱动 S3910 触控芯片，支持多点触控，完整支持全面屏底部上滑回桌面、多任务悬停、侧边返回及顶部控制/通知中心下拉手势。 |
| **物理按键** | 侧边电源键支持锁屏与低延迟快速唤醒（息屏单次点按即亮屏）；音量加/减键同步调节系统音频并在 UEFI 启动菜单中执行选项切换。 |
| **线性马达触觉** | 驱动 PM8550B 高压线性马达并注册为系统内置 `Actuator` 触觉设备，覆盖桌面图标长按、键盘敲击、充电提示、系统开关与关机界面等场景的即时震动反馈。 |
| **闪光灯照明** | 驱动 PM8550 闪光灯控制通道并桥接 `AVFlashlight`，支持在锁屏界面、控制中心与灵动岛开关照明及多档位亮度调节，具备电流上限与关机复位保护。 |
| **图形与渲染管线** | 由 Adreno 750 内核驱动与 `UniXNU/NativeMetal` 原生 Metal 栈驱动（支持分块 GMEM、MSAA 帧缓冲读取、硬件可见性流、UBWC 4.0、一致性内存及预编译着色器种子），原生流畅渲染系统动画、动态壁纸、苹果地图及第三方 Metal 应用。 |
| **硬件视频解码** | 集成 SM8650 Iris33（VPU3.3）硬件视频编解码引擎并桥接 `VideoToolbox`，支持 H.264 与 HEVC 硬件加速解码，主流短视频应用及浏览器流媒体播放正常。 |
| **无线局域网与热点** | 原生驱动 WCN7850 无线网卡（2.4 GHz / 5 GHz，802.11ac VHT80 2×2 MIMO），支持开机自动连接已保存网络；支持 5 GHz 个人热点共享，可供多台外部设备并发接入互联网并在关闭后自动恢复 Wi-Fi。 |
| **蜂窝数据与短信** | 集成 SM8650 基带（MPSS）与 IPA v5.5 硬件聚合数据通路，支持 5G NR / 4G LTE 移动数据上网、制式切换、飞行模式恢复及“信息”应用短信收发。 |
| **扬声器音频** | 通过 ADSP AudioReach 音频子系统与双路 CS35L41 功放驱动上下立体声扬声器，以原生内置扬声器形态对接系统，支持侧边按键、控制中心滑块与静音切换。 |
| **键盘布局适配** | 针对设备屏幕宽度完成系统及第三方应用的键盘几何校准与居中对齐，打字响应无延迟。 |
| **USB 通信与调试** | 原生驱动 SM8650 DWC3 控制器并实现标准 Apple USB 设备协议（`usbmuxd` / `lockdownd`），支持主机信任配对、实时系统日志采集及经 USB 通道的低延迟画面预览与调试交互。 |
| **温控与电源管理** | 集成 SM8650 TSENS 温度采集、四域 CPU/GPU 动态调频与 PMIC 电量/充电状态监测，接入系统原生热管理机制。 |
| **账号与应用生态** | 支持 Apple ID / iCloud 账号登录（首次设备认证经由 macOS 中继后持久化于本机数据卷）、App Store 应用下载安装及端侧自动解密重签原生运行；支持可选本地私有 FairPlay 凭证自恢复机制（仅限本机使用）。 |

---

## 待适配子系统

以下硬件及系统特性尚未实装，列入后续开发计划（详参见 [开发路线图](docs/roadmap.md)）：

| 阶段 | 待适配项目 |
| :---: | :--- |
| **阶段一** | GPS 卫星定位（`QMI_LOC`）、传感器集群（加速度计/陀螺仪/磁力计/环境光/距离感应，ADSP SSC）、麦克风录音（AudioReach TX） |
| **阶段二** | 蓝牙（WCN7850 HCI 与 A2DP 音频）、VoLTE 蜂窝语音通话、锁屏密码（持久化 Keybag） |
| **阶段三** | 前后置相机与 ISP 图像管线、面容 ID |

---

## 仓库结构

```text
.
├── board.toml                  # 板级声明与官方固件来源元数据
├── configs/                    # XNU 内核配置（houji_ios18_defconfig）
├── dts/                        # Xiaomi 14 (SM8650) 设备树源码
├── profiles/os/                # iOS 18.6.2 (22G100) 系统配置与 D73AP ADT 模板
├── drivers/                    # 板级内核驱动（Display/DPU10/HID、Iris33、USB、UFS/ADSP/Baseband/Audio/Torch/Haptics）
├── package-gpu/                # Adreno 750 电源/GMU、CPU/GPU DVFS 与 TSENS 温控包
├── patches/
│   ├── xnu-11417/              # xnu-11417.140.69 补丁序列（series）
│   ├── drivers/                # NativeMetal V2、Adreno740、GopFramebuffer、RamBlock 补丁
│   ├── mesa/                   # Adreno IR3 着色器编译器优化补丁
│   ├── uefi/ & xnuprelink/     # DarwinBoot UEFI 与 XnuPrelink 补丁
│   └── unixnu/                 # UniXNU 构建框架 iOS 18 适配补丁
├── uefi/sharkyboot/            # 独立双系统 UEFI 启动菜单源码与打包脚本
├── tools/                      # CoreAudio 音频/触觉 HAL 插件（tools/audio）与账号/解密组件（tools/sapd）
├── userland/                   # 键盘几何、手电筒与触觉时钟用户态桥接库
├── scripts/                    # 驱动构建、NativeMetal 打包、着色器种子生成与 5 阶段镜像打包脚本
├── proprietary-files.txt       # 外部专有输入清单（仅声明路径与校验，不含任何二进制）
├── .github/workflows/          # GitHub Actions 源码构建工作流（最小只读权限）
└── docs/                       # 完整构建指南、模块架构文档、合规规范与路线图
```

---

## 快速构建与文档导航

开始本地构建前，请先阅读以下完整文档：

- **[文档总索引](docs/README.md)** — 全部架构与操作文档入口
- **[构建与打包指南](docs/build-guide.md)** — 从零拉取上游源码、编译内核与 `NativeMetal` V2、生成本地着色器种子及打包启动镜像的完整流程
- **[合规与分发规范](docs/compliance-and-redistribution.md)** — 专有固件、Apple 系统资产与个人凭证的严格边界说明
- **[App Store 与账号配置说明](docs/appstore-fairplay-guide.md)** — Apple ID 首次认证中继、应用自动解密重签与本地种子自恢复说明
- **[待适配路线图](docs/roadmap.md)** — 后续硬件子系统优先级与验收标准

---

## 风险提示与免责声明

本项目仅供技术研究与学习交流使用。对移动设备执行引导加载程序解锁、分区调整或非官方系统测试存在数据丢失风险，请在操作前完整备份原厂分区及个人数据。本项目与 Apple Inc.、Xiaomi Corporation 及 Qualcomm Incorporated 均无任何关联。

</details>

<details>
<summary><strong>English (Click to expand / collapse)</strong></summary>

An independent community device support repository for running **iOS 18.6.2 (`22G100`, `arm64e`, 4 KiB pages)** on the **Xiaomi 14 (`houji`, Qualcomm Snapdragon 8 Gen 3 / SM8650)** under the [UniXNU](https://github.com/UniXNU/UniXNU) framework.

This repository contains **source code, kernel/driver patches, build scripts, and documentation only**. In accordance with UniXNU redistribution policy, **no Apple IPSW/disk images, Qualcomm or OEM proprietary firmware blobs, compiled binaries, boot images, or personal credentials are included**. See [Compliance and Redistribution Policy](docs/compliance-and-redistribution.md).

---

## Platform Overview

| Item | Specification |
| :--- | :--- |
| **Target Device** | Xiaomi 14 (`houji`, Qualcomm SM8650 / Adreno 750 / WCN7850 / UFS 4.0) |
| **Target OS** | iOS 18.6.2 (Build `22G100`, `arm64e`, 4 KiB virtual pages) |
| **Kernel** | `xnu-11417.140.69` (Darwin 24.6.0) with 34-root `XnuPrelink` |
| **Device Profile** | `iPhone15,2` (`D73AP`, Dynamic Island & 120 Hz edge-to-edge display geometry) |
| **Graphics Stack** | `Adreno740` kernel driver + `UniXNU/NativeMetal` (native Metal pipeline, no translation layer) |
| **License** | Per-component open-source licenses under the UniXNU ecosystem |

---

## Verified Capabilities

Every item listed below has been verified end-to-end on physical Xiaomi 14 (`houji`) hardware.

| Subsystem | Verification Summary |
| :--- | :--- |
| **Boot & Dual-Boot** | Supports non-destructive RAM-only Fastboot booting without modifying stock partitions; also provides a standalone UEFI dual-boot menu (`SharkyBoot`) that preserves stock HyperOS and cold-boots iOS 18.6.2, HyperOS, Recovery, or Fastboot untethered via hardware keys. |
| **Storage & Persistence** | Native SM8650 UFS 4.0 controller driver (multi-slot concurrent queues with zero-copy DMA) mounting a read-only system volume and a persistent 100 GiB writable APFS Data volume on a dedicated partition (`sda34`); installed applications, media, and settings persist across reboots with working storage breakdown and device capacity reporting. |
| **Display Output** | Native SM8650 DPU 10.0 hardware scanout (UBWC 4.0 compressed framebuffers and hardware-interrupt VSync enabled by default) up to 120 Hz, presenting `iPhone15,2` (`D73AP`) Dynamic Island, rounded corners, and status bar layout. |
| **Backlight Control** | Integrated with native brightness control for smooth physical backlight adjustment from Control Center and Settings, along with screen-off sleep and wake. |
| **Touch & Gestures** | Native S3910 touch controller driver supporting multi-touch and full-screen edge gestures (swipe home, app switcher, edge back, Control Center, and Notification Center). |
| **Hardware Keys** | Side power button supports lock and low-latency single-press wake from sleep; volume buttons control system volume and navigate the UEFI boot menu. |
| **Linear Haptics** | Native PM8550B high-voltage linear actuator driver exposed as a built-in `Actuator` CoreAudio/CoreHaptics device, delivering responsive tactile feedback across home-screen long-press, typing, charging, toggles, and power-off prompts. |
| **Flashlight** | Native PM8550 flash LED driver bridged to `AVFlashlight`, supporting on/off switching and multi-level brightness adjustment from the Lock Screen, Control Center, and Dynamic Island with current clamping and shutdown safety reset. |
| **Graphics Pipeline** | Adreno 750 kernel driver paired with `UniXNU/NativeMetal` (GMEM tiled rendering, 2x/4x MSAA framebuffer fetch, hardware visibility streams, UBWC 4.0, IO-coherent buffers, and precompiled shader seed cache) driving system animations, live wallpapers, Apple Maps, and third-party Metal apps natively. |
| **Hardware Video Decode** | SM8650 Iris33 (VPU3.3) video engine bridged to `VideoToolbox`, supporting hardware-accelerated H.264 and HEVC decoding across mainstream video apps and web browsers. |
| **Wi-Fi & Hotspot** | Native WCN7850 wireless driver (2.4 GHz / 5 GHz, 802.11ac VHT80 2x2 MIMO) with automatic reconnection to saved networks on boot; supports 5 GHz Personal Hotspot sharing for multiple concurrent clients with automatic STA recovery upon disabling. |
| **Cellular Data & SMS** | SM8650 MPSS baseband and IPA v5.5 hardware aggregation pipeline supporting 5G NR / 4G LTE mobile data, RAT switching, Airplane Mode recovery, and SMS messaging via Messages. |
| **Stereo Speakers** | ADSP AudioReach playback pipeline paired with dual CS35L41 amplifiers driving the top and bottom stereo speakers, exposed as a native built-in speaker with hardware button, Control Center slider, and mute support. |
| **Keyboard Layout** | System-wide keyboard width calibration and centering matched to panel geometry with zero-lag input. |
| **USB & Diagnostics** | Native SM8650 DWC3 controller implementing standard Apple USB device protocols (`usbmuxd` / `lockdownd`), supporting host trust pairing, live syslog capture, and low-overhead USB screen preview and diagnostic input. |
| **Thermal & Power** | SM8650 TSENS thermal monitoring, 4-domain CPU/GPU dynamic frequency scaling, and PMIC battery/charging telemetry integrated with native `thermalmonitord`. |
| **App Ecosystem & Accounts** | Supports Apple ID / iCloud sign-in (one-time initial device attestation via macOS relay, persisted locally thereafter), App Store downloads, and on-device automatic decryption/re-signing for native app launch, with optional strictly private local FairPlay seed self-recovery. |

---

## Planned Subsystems

The following hardware and OS features are not yet implemented and are tracked in the [Roadmap](docs/roadmap.md):

| Phase | Pending Capabilities |
| :---: | :--- |
| **Phase 1** | GPS Location Services (`QMI_LOC`), Sensor Hub Suite (Accelerometer / Gyroscope / Magnetometer / ALS / Proximity via ADSP SSC), Microphone Recording (AudioReach TX) |
| **Phase 2** | Bluetooth (WCN7850 HCI & A2DP Audio), VoLTE Cellular Voice Calls, Lock Screen Passcode (Persistent Keybag) |
| **Phase 3** | Front & Rear Camera System + ISP Pipeline, Face ID |

---

## Repository Layout

```text
.
├── board.toml                  # Board definition and official firmware metadata
├── configs/                    # XNU kernel defconfig (houji_ios18_defconfig)
├── dts/                        # Xiaomi 14 (SM8650) device tree sources
├── profiles/os/                # iOS 18.6.2 (22G100) OS profile and D73AP ADT template
├── drivers/                    # Board kernel drivers (Display/DPU10/HID, Iris33, USB, UFS/ADSP/Baseband/Audio/Torch/Haptics)
├── package-gpu/                # Adreno 750 power/GMU, CPU/GPU DVFS, and TSENS thermal package
├── patches/
│   ├── xnu-11417/              # xnu-11417.140.69 patch series
│   ├── drivers/                # NativeMetal V2, Adreno740, GopFramebuffer, and RamBlock patches
│   ├── mesa/                   # Adreno IR3 shader compiler optimization patches
│   ├── uefi/ & xnuprelink/     # DarwinBoot UEFI and XnuPrelink patches
│   └── unixnu/                 # UniXNU build framework iOS 18 support patches
├── uefi/sharkyboot/            # Standalone dual-boot UEFI menu source and packaging scripts
├── tools/                      # CoreAudio audio/haptics HAL plugin (tools/audio) and account/decryption tools (tools/sapd)
├── userland/                   # Keyboard geometry, flashlight, and haptics clock bridge library
├── scripts/                    # Driver build, NativeMetal V2 build, shader seed pack, and 5-stage boot packer scripts
├── proprietary-files.txt       # External proprietary inputs manifest (paths & verification only; zero blobs)
├── .github/workflows/          # Read-only GitHub Actions source build workflows
└── docs/                       # Build guide, subsystem documentation, compliance policy, and roadmap
```

---

## Documentation

- **[Documentation Index](docs/README.md)** — Full guide and architecture overview
- **[Build & Packaging Guide](docs/build-guide.md)** — End-to-end instructions for building XNU, `NativeMetal` V2, shader seed packs, and boot images
- **[Compliance & Redistribution Policy](docs/compliance-and-redistribution.md)** — Strict boundaries for proprietary firmware, Apple assets, and personal credentials
- **[App Store & Account Setup Guide](docs/appstore-fairplay-guide.md)** — Initial Apple ID attestation relay, on-device decryption/re-signing, and private seed recovery
- **[Development Roadmap](docs/roadmap.md)** — Prioritized roadmap for remaining hardware subsystems

---

## Disclaimer

This project is intended strictly for technical research and educational experimentation. Unlocking the bootloader, repartitioning storage, or booting unofficial system software carries a risk of data loss. Always back up stock partitions and personal data before proceeding. This project is not affiliated with Apple Inc., Xiaomi Corporation, or Qualcomm Incorporated.

</details>
