<div align="center">

# UniXNU-houji

**Xiaomi 14（`houji`，SM8650）— iOS 18.6.2（`22G100`，`arm64e`）社区设备移植仓库**

<p>
  <img src="https://img.shields.io/badge/Device-Xiaomi%2014%20(SM8650)-1f2937?style=flat-square" alt="Device" />
  <img src="https://img.shields.io/badge/OS-iOS%2018.6.2%20(22G100)-0f4c81?style=flat-square" alt="OS" />
  <img src="https://img.shields.io/badge/Kernel-xnu--11417.140.69-374151?style=flat-square" alt="Kernel" />
  <img src="https://img.shields.io/badge/Graphics-NativeMetal%20V2-1d4ed8?style=flat-square" alt="Graphics" />
  <img src="https://img.shields.io/badge/Display-120%20Hz%20UBWC%204.0-047857?style=flat-square" alt="Display" />
</p>

<p>
  <strong>简体中文</strong> &nbsp;|&nbsp; <a href="README.en.md">English</a>
</p>

<p>
  <a href="#platform-overview">平台概览</a> &nbsp;·&nbsp;
  <a href="#screenshots">实机截图</a> &nbsp;·&nbsp;
  <a href="#hardware-status">硬件与特性状态</a> &nbsp;·&nbsp;
  <a href="#repository-layout">仓库结构</a> &nbsp;·&nbsp;
  <a href="#quick-build">快速构建与文档</a> &nbsp;·&nbsp;
  <a href="#acknowledgments">致谢与许可</a>
</p>

</div>

---

面向 **Xiaomi 14（`houji`，骁龙 8 Gen 3 / SM8650）** 的 [UniXNU](https://github.com/UniXNU/UniXNU) 板级移植仓库，支持运行 **iOS 18.6.2（`22G100`，`arm64e`，4 KiB 页）**。

> [!IMPORTANT]
> 本仓库仅托管开源内核补丁、板级驱动源码、用户态适配组件、构建脚本与文档；不包含任何 Apple IPSW/系统镜像、专有固件、预编译产物、启动镜像或个人凭证，详见 [合规与分发规范](docs/compliance-and-redistribution.md)。

<br />

<h2 id="platform-overview" align="center">平台概览</h2>

| 规格项 | 参数 |
| :--- | :--- |
| **目标硬件** | Xiaomi 14（`houji`，SM8650 / Adreno 750 / WCN7850 / UFS 4.0） |
| **目标系统** | iOS 18.6.2（`22G100`，`arm64e`，4 KiB 页） |
| **系统内核** | `xnu-11417.140.69`（Darwin 24.6.0）+ 34-root `XnuPrelink` |
| **设备形态** | `iPhone15,2`（`D73AP`，灵动岛与 120 Hz 全面屏几何） |
| **图形管线** | `Adreno740` 内核驱动 + `UniXNU/NativeMetal` V2 |
| **许可证** | 多许可证开源组件集合，详见 [COPYING.md](COPYING.md) |

<br />

<h2 id="screenshots" align="center">实机截图</h2>

<p align="center"><sub>截自 Xiaomi 14（<code>houji</code>）实机运行 iOS 18.6.2（<code>22G100</code>），个人账号信息已脱敏。</sub></p>

<table>
  <tr>
    <th align="center" width="33%">主屏幕</th>
    <th align="center" width="33%">控制中心</th>
    <th align="center" width="33%">系统设置</th>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="docs/assets/01-homescreen.jpg" width="100%" alt="主屏幕" /></td>
    <td align="center" width="33%"><img src="docs/assets/02-control-center.jpg" width="100%" alt="控制中心" /></td>
    <td align="center" width="33%"><img src="docs/assets/03-settings.jpg" width="100%" alt="系统设置" /></td>
  </tr>
  <tr>
    <th align="center" width="33%">蓝牙</th>
    <th align="center" width="33%">关于本机</th>
    <th align="center" width="33%">App Store</th>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="docs/assets/06-bluetooth.jpg" width="100%" alt="蓝牙" /></td>
    <td align="center" width="33%"><img src="docs/assets/04-about.jpg" width="100%" alt="关于本机" /></td>
    <td align="center" width="33%"><img src="docs/assets/05-appstore.jpg" width="100%" alt="App Store" /></td>
  </tr>
</table>

<br />

<h2 id="hardware-status" align="center">硬件与特性状态（iOS 18.6.2）</h2>

<p align="center"><sub>按子系统重要程度排序，未适配项规划详见 <a href="docs/roadmap.md">开发路线图</a>。</sub></p>

| 项目 | 状态 | 关键特性 |
| :--- | :---: | :--- |
| CPU | ✅ 可用 | SM8650 8 核（`1×X4 + 5×A720 + 2×A520`），`arm64e` PAC，Edge 调度，4 域 DVFS，TSENS 温控 |
| GPU | ✅ 可用 | Adreno 750（`NativeMetal` V2），GMEM / MSAA / UBWC 4.0，一致性内存，着色器预编译种子 |
| 蜂窝、短信与通话 | ✅ 可用 | SM8650 MPSS 基带 + IPA v5.5 硬件聚合，**实体双卡双待（DSDS）5G NR / 4G LTE 数据自由切换**与短信，**5G SA VoNR / 4G VoLTE 双向通话**（`VoiceOnAP`、听筒/免提秒切、贴耳灭屏、飞行模式恢复） |
| Wi-Fi 与热点 | ✅ 可用 | WCN7850 2.4/5 GHz（VHT80 2×2 MIMO），开机自连，5 GHz 个人热点多设备共享 |
| 屏幕显示 | ✅ 可用 | 120 Hz，DPU 10.0 UBWC 4.0 硬件直扫，硬件 VSync，自动旋转与横屏/壁纸模糊适配，D73AP 灵动岛与圆角 |
| 存储 | ✅ 可用 | 原生 UFS 4.0（32 槽零拷贝 DMA），独立 `sda34` 根分区，100 GiB 持久化 APFS Data |
| 引导与双系统 | ✅ 可用 | Fastboot 纯内存引导，SharkyBoot UEFI 独立双系统菜单（保留原厂 HyperOS） |
| 触控 | ✅ 可用 | S3910 SPI 多点触控，全面屏边缘上滑回桌面、多任务悬停与侧滑返回 |
| Apple 服务 | ✅ 可用 | Apple ID / iCloud，App Store 下载与端侧自动解密重签，可选本地凭证自恢复 |
| 视频编解码 | ✅ 可用 | `Iris33`（VPU3.3）+ `VideoToolbox` 硬件解码（H.264 / HEVC）与相机 H.264 硬件录像编码 |
| 扬声器与听筒音频 | ✅ 可用 | ADSP AudioReach + 双 CS35L41 立体声外放与 `GPIO 70` 原生听筒切换，`HoujiAudio` HAL（`Speaker`/`Receiver`）与按键/静音联动 |
| 背光与电源 | ✅ 可用 | 原生 `CoreBrightness` 自动亮度（屏下漏光补偿）与滑块联动，自动息屏/休眠唤醒，PMIC 电量遥测 |
| 物理按键 | ✅ 可用 | 电源键锁屏与单次点按稳定低延迟亮屏（带抬起唤醒双向互锁），音量键调节与 UEFI 启动菜单选择 |
| 线性马达 | ✅ 可用 | PM8550B 高压线性马达，原生 `Actuator` 触觉（长按 / 打字 / 充电 / 开关） |
| 手电筒 | ✅ 可用 | PM8550 闪光灯 + `AVFlashlight`，锁屏 / 控制中心 / 灵动岛多档位调光 |
| USB 通信 | ✅ 可用 | DWC3 Device，Apple `usbmuxd` / `lockdownd`，主机信任配对与低延迟调试 |
| 键盘适配 | ✅ 可用 | 系统与第三方应用全面屏键盘几何校准与居中对齐 |
| 定位与传感器 | ✅ 可用 | MPSS `QMI_LOC` GPS 定位；ADSP `sensorspd` + SSC 传感器集群（自动旋转、小米 14 `akm_rotv` 25 Hz 指南针、原生自动亮度、防误触低通滤波抬起唤醒、通话贴耳熄屏距感） |
| 麦克风 | ✅ 可用 | `WCD939x` SoundWire + AudioReach `CODEC_DMA` 48 kHz 采集，独立内置 `Codec` HAL 输入（语音备忘录录音与播放正常） |
| 蓝牙 | ✅ 可用 | WCN7850 原生蓝牙 5.x（QUP2_SE6 3 Mbaud UART DMA + IBS 低功耗唤醒），Classic/BLE 扫描配对、A2DP 蓝牙音箱/耳机音频与开关复启 |
| 锁屏密码 | ⏳ 待适配 | 持久化 Keybag 与锁屏认证 |
| 相机（前后四摄） | 🔧 待优化 | **基本拍照和录制可用**；SM8650 双 `IFE-Lite` 硬件并发 + Adreno 750 Metal ISP + Iris33 H.264 录像，后置 `0.6x / 1x / 2x / 3.2x`（`OVX9000` / `S5KJN1`）与前置 `OV32B40`（多摄切焦过渡、对焦与画质待持续优化） |
| 面容 ID | ⏳ 待适配 | 基于前置摄像头图像流对接 `BiometricKit` 录入与解锁验证 |

<br />

<h2 id="repository-layout" align="center">仓库结构</h2>

```text
.
├── board.toml                  # 板级声明、UniXNU 一键出包配置与固件校验元数据
├── unixnu.local.toml.example   # 本地构建覆盖模板（实际 unixnu.local.toml 已忽略）
├── configs/                    # XNU 内核配置（houji_ios18_defconfig）
├── dts/ & soc/sm8650/          # Xiaomi 14 (SM8650) 设备树源码
├── profiles/os/                # iOS 18.6.2 (22G100) 系统配置与 D73AP ADT 模板
├── drivers/ & package-gpu/     # 板级内核驱动（Camera 双 IFE-Lite、Display/DPU10/HID、Bluetooth、Iris33、USB、UFS/ADSP/Baseband/Audio/Torch/Haptics、Adreno 750）
├── patches/                    # xnu-11417 (112 项)、NativeMetal V2 (9 项)、Adreno740、GopFramebuffer、RamBlock、Mesa IR3、UEFI、XnuPrelink、UniXNU 补丁
├── uefi/sharkyboot/            # 独立双系统 UEFI 启动菜单源码与打包脚本
├── tools/ & userland/          # 四摄相机 HAL（HoujiCameraHal / Metal ISP）、CoreAudio HAL 插件（HoujiAudio）、VoiceOnAP 通话桥接、账号/解密服务（sapd）、蓝牙 Type0/BlueTool、GPS Eureka 与键盘/触觉用户态桥接库
├── scripts/                    # 一键出包入口、工作区初始化、驱动/NativeMetal 构建与 5 阶段打包脚本
├── proprietary-files.txt       # 外部专有输入清单（仅声明路径与校验，不含任何二进制）
├── COPYING.md                  # 分目录开源许可与版权说明
└── docs/                       # 构建指南、合规规范、模块架构文档、路线图与实机截图
```

<br />

<h2 id="quick-build" align="center">快速构建与文档导航</h2>

在本地 macOS 主机并列检出固定版本的 `UniXNU` 与 `Kizashi3/uefi-houji` 后，即可按以下两步初始化并触发一键出包（完整环境要求与分步教程见 [一键出包脚本使用指南](docs/one-click-packaging.md) 与 [构建与打包指南](docs/build-guide.md)）：

```bash
# 1. 幂等注入 iOS 18.6.2 配置与补丁至本地 ../UniXNU（不改写上游仓库）
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU

# 2. 检验补丁序列与配置（正式出包请去掉 --no-deps --check 并配置 unixnu.local.toml）
scripts/package.sh --no-deps --check
```

<h3 align="center">文档索引（<code>docs/</code>）</h3>

| 文档 | 说明 |
| :--- | :--- |
| [docs/README.md](docs/README.md) | 全部技术文档与模块说明总索引 |
| [docs/one-click-packaging.md](docs/one-click-packaging.md) | `scripts/package.sh` 一键出包环境要求、固件与 `unixnu.local.toml` 配置、实机引导及常见排错 |
| [docs/build-guide.md](docs/build-guide.md) | 拉取上游、编译内核与 `NativeMetal` V2、生成着色器种子及打包镜像全流程 |
| [docs/compliance-and-redistribution.md](docs/compliance-and-redistribution.md) | 专有固件、Apple 资产与个人凭证合规边界 |
| [docs/appstore-fairplay-guide.md](docs/appstore-fairplay-guide.md) | Apple ID / iCloud 认证中继、App Store 自动解密重签与本地种子恢复 |
| [docs/roadmap.md](docs/roadmap.md) | 待适配硬件子系统开发路线图 |
| [docs/modules/boot-and-uefi.md](docs/modules/boot-and-uefi.md) | DarwinBoot UEFI、MPSS 内存预留与 SharkyBoot 双系统 |
| [docs/modules/kernel-and-prelink.md](docs/modules/kernel-and-prelink.md) | `xnu-11417` 补丁、34-root `XnuPrelink`、4K AMFI 与边缘手势补丁 |
| [docs/modules/display-and-graphics.md](docs/modules/display-and-graphics.md) | DPU 10.0 UBWC 4.0、Adreno 750、`NativeMetal` V2 与 Iris33 硬解 |
| [docs/modules/storage-usb-input.md](docs/modules/storage-usb-input.md) | UFS 4.0、APFS 持久化、DWC3 USB、S3910 触控、SSC 传感器集群、按键与键盘适配 |
| [docs/modules/connectivity-and-cellular.md](docs/modules/connectivity-and-cellular.md) | WCN7850 Wi-Fi / 5 GHz 热点、WCN7850 原生蓝牙与 A2DP、MPSS 5G/4G 基带与 VoLTE/VoNR 通话、IPA v5.5 与 GPS 定位 |
| [docs/modules/audio-haptics-power.md](docs/modules/audio-haptics-power.md) | AudioReach 立体声扬声器与 WCD939x 麦克风、PM8550 手电筒、PM8550B 线性马达与温控电源 |

<h3 align="center">构建与打包脚本</h3>

| 阶段 | 脚本 | 说明 |
| :--- | :--- | :--- |
| **一键出包** | [`prepare-unixnu-workspace.py`](scripts/prepare-unixnu-workspace.py) / [`package.sh`](scripts/package.sh) / [`board.toml`](board.toml) / [`unixnu.local.toml.example`](unixnu.local.toml.example) | UniXNU 标准发布入口（`unixnu release`），串联依赖、补丁、内核、运行时（[`build-houji-runtime.py`](scripts/build-houji-runtime.py)）、后置预链接（[`prelink-and-postprocess-houji.py`](scripts/prelink-and-postprocess-houji.py)）与 `boot.img` 校验 |
| **固件提取** | [`download-houji-firmware.py`](scripts/download-houji-firmware.py) / [`extract-houji-firmware.py`](scripts/extract-houji-firmware.py) | 按 `board.toml` 固定校验流式提取本地 GPU 固件至 `.cache/firmware/` |
| **驱动静态库** | [`build-houji-source-storage.py`](scripts/build-houji-source-storage.py) / [`build-houji-display-hid.py`](scripts/build-houji-display-hid.py) / [`build-houji-gpu.py`](scripts/build-houji-gpu.py) / [`build-houji-usb.py`](scripts/build-houji-usb.py) / [`build-houji-iris.py`](scripts/build-houji-iris.py) | 编译 UFS/ADSP/基带/音频/手电筒/马达、显示/触控、GPU、USB 与 Iris33 静态库 |
| **图形与着色器** | [`build-houji-nativemetal.py`](scripts/build-houji-nativemetal.py) / [`build-houji-air-seed.py`](scripts/build-houji-air-seed.py) | 构建 4 KiB 签名 `NativeAdrenoMetal.bundle` 与可选离线 `air-cache.nmpack` 种子 |
| **用户态组件** | [`build-houji-camera-hal.py`](scripts/build-houji-camera-hal.py) / [`build-houji-audio-hal.py`](scripts/build-houji-audio-hal.py) / [`tools/audio/build-houji-audio-hal.py`](tools/audio/build-houji-audio-hal.py) / [`tools/sapd/build-macos-ios.sh`](tools/sapd/build-macos-ios.sh) | 构建 `HoujiCameraHal.dylib`（Metal ISP）、CoreAudio `HoujiAudio.driver` HAL 与账号/解密服务 |
| **插件与镜像打包** | [`pack-nativemetal-addon.py`](scripts/pack-nativemetal-addon.py) / [`pack-ios18-boot.py`](scripts/pack-ios18-boot.py) / [`make-houji-ios18-bootimg.py`](scripts/make-houji-ios18-bootimg.py) | 封装 `NGPUADD2` 与 TrustCache，执行 5 阶段预链接后处理与 `CRC32` 锁定 `boot.img` |
| **双系统 UEFI** | [`patch_silent_uefi.py`](uefi/sharkyboot/patch_silent_uefi.py) / [`patch_dualboot_img.py`](uefi/sharkyboot/patch_dualboot_img.py) | 静默化 UEFI 并配合 `SharkyBootDxe.c` 封装独立双系统 `boot_a` 镜像 |

<br />

<h2 id="acknowledgments" align="center">致谢与许可</h2>

感谢以下开源项目与社区移植工作提供的框架、驱动、工具链与研究资料：

- **核心框架与图形**：[UniXNU](https://github.com/UniXNU/UniXNU)、[UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal)、[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)、[Apple Open Source](https://github.com/apple-oss-distributions)、[Linux Kernel](https://github.com/torvalds/linux)、[Mesa / Freedreno](https://gitlab.freedesktop.org/mesa/mesa)。
- **骁龙移植与子系统参考**：[UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)、RedMagic（`NX769J` / `NX789J`）、`coachz` 基带桥接研究及社区高通 iOS 移植项目。
- **生态与工具链**：[unfairplay](https://github.com/DrWhax/unfairplay)、[fairplay-decrypt](https://github.com/EthanArbuckle/fairplay-decrypt)、[ipatool](https://github.com/majd/ipatool)、[apple-auth](https://github.com/apple-auth/apple-auth)、[Unicorn Engine](https://github.com/unicorn-engine/unicorn)、[Mbed TLS](https://github.com/Mbed-TLS/mbedtls)、[Procursus ldid](https://github.com/ProcursusTeam/ldid)、[blacktop/ipsw](https://github.com/blacktop/ipsw)。

本仓库包含多种开源许可代码，各文件与目录均保留原有版权与许可条款，详见 [COPYING.md](COPYING.md)。

<br />

<h2 id="disclaimer" align="center">风险提示与免责声明</h2>

> [!WARNING]
> 本项目仅供技术研究与学习交流。解锁 Bootloader、调整分区或引导非官方系统存在数据丢失风险，请提前完整备份原厂分区与个人数据。本项目与 Apple Inc.、Xiaomi Corporation 及 Qualcomm Incorporated 均无任何关联。
