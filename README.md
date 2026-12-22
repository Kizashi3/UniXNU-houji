<div align="center">

# UniXNU-houji

**Xiaomi 14（`houji`，Qualcomm SM8650）— iOS 18.6.2（`22G100`，`arm64e`）社区设备移植仓库**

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
  <a href="#平台概览">平台概览</a> &nbsp;·&nbsp;
  <a href="#实机截图">实机截图</a> &nbsp;·&nbsp;
  <a href="#已验证功能">已验证功能</a> &nbsp;·&nbsp;
  <a href="#待适配子系统">待适配子系统</a> &nbsp;·&nbsp;
  <a href="#仓库结构">仓库结构</a> &nbsp;·&nbsp;
  <a href="#快速构建与文档导航">快速构建</a> &nbsp;·&nbsp;
  <a href="#致谢与许可">致谢与许可</a>
</p>

</div>

---

本仓库面向 **Xiaomi 14（代号 `houji`，骁龙 8 Gen 3 / SM8650）**，基于 [UniXNU](https://github.com/UniXNU/UniXNU) 开源体系提供 **iOS 18.6.2（`22G100`，`arm64e`，4 KiB 页）** 的完整板级移植支持。

> [!IMPORTANT]
> 本仓库**仅托管开源内核补丁、板级驱动源码、用户态适配组件、构建脚本与技术文档**。严格遵循 UniXNU 合规规范，仓库中不包含任何 Apple IPSW/系统镜像、高通或厂商专有固件二进制、预编译产物、启动镜像或个人凭证，详见 [合规与分发规范](docs/compliance-and-redistribution.md)。

<br />

<h2 align="center">平台概览</h2>

| 规格项 | 参数说明 |
| :--- | :--- |
| **目标硬件** | Xiaomi 14（`houji`，Qualcomm SM8650 / Adreno 750 / WCN7850 / UFS 4.0） |
| **目标系统** | iOS 18.6.2（Build `22G100`，`arm64e`，4 KiB 虚拟页） |
| **系统内核** | `xnu-11417.140.69`（Darwin 24.6.0）+ 34-root `XnuPrelink` |
| **设备形态定义** | `iPhone15,2`（`D73AP`，灵动岛与 120 Hz 全面屏几何参数） |
| **图形渲染栈** | `Adreno740` 内核驱动 + `UniXNU/NativeMetal`（原生 Metal 渲染管线，无转译层） |
| **许可证** | 多许可证开源组件集合，详见 [COPYING.md](COPYING.md) |

<br />

<h2 align="center">实机截图</h2>

<p align="center"><sub>以下界面均截自 Xiaomi 14（<code>houji</code>）实机运行 iOS 18.6.2（<code>22G100</code>），个人账号信息已脱敏处理。</sub></p>

<table>
  <tr>
    <th align="center" width="20%">主屏幕</th>
    <th align="center" width="20%">控制中心</th>
    <th align="center" width="20%">系统设置</th>
    <th align="center" width="20%">关于本机</th>
    <th align="center" width="20%">App Store</th>
  </tr>
  <tr>
    <td align="center" width="20%"><img src="docs/assets/01-homescreen.jpg" width="100%" alt="主屏幕" /></td>
    <td align="center" width="20%"><img src="docs/assets/02-control-center.jpg" width="100%" alt="控制中心" /></td>
    <td align="center" width="20%"><img src="docs/assets/03-settings.jpg" width="100%" alt="系统设置" /></td>
    <td align="center" width="20%"><img src="docs/assets/04-about.jpg" width="100%" alt="关于本机" /></td>
    <td align="center" width="20%"><img src="docs/assets/05-appstore.jpg" width="100%" alt="App Store" /></td>
  </tr>
</table>

<br />

<h2 align="center">已验证功能</h2>

<p align="center"><sub>下表按核心硬件与系统重要程度由高至低排列，所有条目均已在 Xiaomi 14（<code>houji</code>）实机完成端到端验证。</sub></p>

| 子系统 | 实机验证说明 |
| :--- | :--- |
| **处理器、温控与电源管理** | 完整启用 SM8650 八核多处理器（`1×X4 + 5×A720 + 2×A520`）与 `arm64e` PAC 指针认证；集成四域 CPU/GPU 动态调频、TSENS 温度传感与 PMIC 电量/充电遥测，并接入系统原生热管理机制。 |
| **图形与渲染管线（GPU）** | 由 Adreno 750 内核驱动与 `UniXNU/NativeMetal` 原生 Metal 栈驱动（支持分块 GMEM、MSAA 帧缓冲读取、硬件可见性流、UBWC 4.0、一致性内存及预编译着色器种子），原生流畅渲染系统动画、动态壁纸、苹果地图及第三方 Metal 应用。 |
| **蜂窝数据与短信（基带）** | 集成 SM8650 基带（MPSS）与 IPA v5.5 硬件聚合数据通路，支持 5G NR / 4G LTE 移动数据上网、制式切换、飞行模式恢复及“信息”应用短信收发。 |
| **无线局域网与热点（网络）** | 原生驱动 WCN7850 无线网卡（2.4 GHz / 5 GHz，802.11ac VHT80 2×2 MIMO），支持开机自动连接已保存网络；支持 5 GHz 个人热点共享，可供多台外部设备并发接入互联网并在关闭后自动恢复 Wi-Fi。 |
| **屏幕显示** | 基于 SM8650 DPU 10.0 实现硬件图层直扫输出（默认启用 UBWC 4.0 帧缓冲压缩与硬件中断垂直同步），支持最高 120 Hz 刷新率；整机按 `iPhone15,2`（`D73AP`）规范呈现灵动岛、屏幕圆角与状态栏布局。 |
| **存储与数据持久化** | 原生驱动 SM8650 UFS 4.0 控制器（多槽位并发队列与零拷贝 DMA），于设备独立分区（`sda34`）挂载只读系统卷与 100 GiB 可写 APFS 用户数据卷；已安装应用、相册与系统配置在重启后完整保留，“关于本机”容量信息及“iPhone 储存空间”分类统计正常。 |
| **引导与双系统** | 支持通过 Fastboot 纯内存临时引导（不改写原厂分区）；亦提供基于 UEFI（SharkyBoot）的独立双系统启动菜单方案，保留原厂 HyperOS 不变，脱离数据线即可通过实体按键冷启 iOS 18.6.2、HyperOS、Recovery 或 Fastboot。 |
| **触控与交互手势** | 原生驱动 S3910 触控芯片，支持多点触控，完整支持全面屏底部上滑回桌面、多任务悬停、侧边返回及顶部控制/通知中心下拉手势。 |
| **账号与应用生态** | 支持 Apple ID / iCloud 账号登录（首次设备认证经由 macOS 中继后持久化于本机数据卷）、App Store 应用下载安装及端侧自动解密重签原生运行；支持可选本地私有 FairPlay 凭证自恢复机制（仅限本机使用）。 |
| **硬件视频解码** | 集成 SM8650 Iris33（VPU3.3）硬件视频编解码引擎并桥接 `VideoToolbox`，支持 H.264 与 HEVC 硬件加速解码，主流短视频应用及浏览器流媒体播放正常。 |
| **扬声器音频** | 通过 ADSP AudioReach 音频子系统与双路 CS35L41 功放驱动上下立体声扬声器，以原生内置扬声器形态对接系统，支持侧边按键、控制中心滑块与静音切换。 |
| **背光控制** | 接入系统原生亮度调节链路，支持通过控制中心与系统设置平滑调节面板物理亮度，支持自动息屏与休眠唤醒。 |
| **物理按键** | 侧边电源键支持锁屏与低延迟快速唤醒（息屏单次点按即亮屏）；音量加/减键同步调节系统音频并在 UEFI 启动菜单中执行选项切换。 |
| **线性马达触觉** | 驱动 PM8550B 高压线性马达并注册为系统内置 `Actuator` 触觉设备，覆盖桌面图标长按、键盘敲击、充电提示、系统开关与关机界面等场景的即时震动反馈。 |
| **闪光灯照明** | 驱动 PM8550 闪光灯控制通道并桥接 `AVFlashlight`，支持在锁屏界面、控制中心与灵动岛开关照明及多档位亮度调节，具备电流上限与关机复位保护。 |
| **USB 通信与调试** | 原生驱动 SM8650 DWC3 控制器并实现标准 Apple USB 设备协议（`usbmuxd` / `lockdownd`），支持主机信任配对、实时系统日志采集及经 USB 通道的低延迟画面预览与调试交互。 |
| **键盘布局适配** | 针对设备屏幕宽度完成系统及第三方应用的键盘几何校准与居中对齐，打字响应无延迟。 |

<br />

<h2 align="center">待适配子系统</h2>

<p align="center"><sub>以下硬件及系统特性尚未实装，列入后续迭代计划，详见 <a href="docs/roadmap.md">开发路线图</a>。</sub></p>

| 阶段 | 待适配项目 |
| :---: | :--- |
| **阶段一** | GPS 卫星定位（`QMI_LOC`）、传感器集群（加速度计 / 陀螺仪 / 磁力计 / 环境光 / 距离感应，ADSP SSC）、麦克风录音（AudioReach TX） |
| **阶段二** | 蓝牙（WCN7850 HCI 与 A2DP 音频）、VoLTE 蜂窝语音通话、锁屏密码（持久化 Keybag） |
| **阶段三** | 前后置相机与 ISP 图像管线、面容 ID |

<br />

<h2 align="center">仓库结构</h2>

```text
.
├── board.toml                  # 板级声明、UniXNU 一键出包配置与官方固件校验元数据
├── unixnu.local.toml.example   # 本地构建覆盖配置模板（实际 unixnu.local.toml 已忽略）
├── configs/                    # XNU 内核配置（houji_ios18_defconfig）
├── dts/                        # Xiaomi 14 (SM8650) 设备树源码
├── profiles/os/                # iOS 18.6.2 (22G100) 系统配置与 D73AP ADT 模板
├── drivers/                    # 板级内核驱动（Display/DPU10/HID、Iris33、USB、UFS/ADSP/Baseband/Audio/Torch/Haptics）
├── package-gpu/                # Adreno 750 电源/GMU、CPU/GPU DVFS 与 TSENS 温控包
├── patches/
│   ├── xnu-11417/              # xnu-11417.140.69 补丁序列（series，共 107 项）
│   ├── drivers/                # NativeMetal V2、Adreno740、GopFramebuffer、RamBlock 补丁
│   ├── mesa/                   # Adreno IR3 着色器编译器优化补丁
│   ├── uefi/ & xnuprelink/     # DarwinBoot UEFI 与 XnuPrelink 补丁
│   └── unixnu/                 # UniXNU 构建框架 iOS 18 适配补丁与覆盖层
├── uefi/sharkyboot/            # 独立双系统 UEFI 启动菜单源码与打包脚本
├── tools/                      # CoreAudio 音频/触觉 HAL 插件（tools/audio）与账号/解密组件（tools/sapd）
├── userland/                   # 键盘几何、手电筒与触觉时钟用户态桥接库
├── scripts/                    # 一键出包入口、工作区初始化、驱动/NativeMetal 构建与 5 阶段打包脚本
├── proprietary-files.txt       # 外部专有输入清单（仅声明路径与校验，不含任何二进制）
├── COPYING.md                  # 分目录开源许可与版权说明
└── docs/                       # 构建指南、合规规范、模块架构文档、路线图与实机截图资源
```

<br />

<h2 align="center">快速构建与文档导航</h2>

在本地 macOS 主机旁并列检出固定版本的 `UniXNU` 与 `Kizashi3/uefi-houji` 后，可按如下两条命令初始化工作区并检验 / 触发一键出包（详细步骤请参阅 [构建与打包指南](docs/build-guide.md)）：

```bash
# 1. 幂等注入 iOS 18.6.2 配置与补丁至本地 ../UniXNU 检出（不改写上游仓库）
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU

# 2. 检验补丁序列与配置（正式出包请去掉 --no-deps --check 并传入 --uefi ../uefi-houji）
scripts/package.sh --no-deps --check
```

<h3 align="center">核心文档（<code>docs/</code>）</h3>

| 文档 | 说明 |
| :--- | :--- |
| [docs/README.md](docs/README.md) | 全部技术文档与模块说明的总索引 |
| [docs/build-guide.md](docs/build-guide.md) | 从零拉取上游源码、编译内核与 `NativeMetal` V2、离线生成着色器种子及打包启动镜像的完整流程 |
| [docs/compliance-and-redistribution.md](docs/compliance-and-redistribution.md) | 专有固件、Apple 系统资产与个人凭证的合规边界与非分发红线 |
| [docs/appstore-fairplay-guide.md](docs/appstore-fairplay-guide.md) | Apple ID / iCloud 首次认证中继、App Store 下载安装、端侧自动解密重签与可选本地种子恢复说明 |
| [docs/roadmap.md](docs/roadmap.md) | 尚未适配子系统（GPS、传感器、麦克风、蓝牙、VoLTE、锁屏密码、相机、面容 ID）的开发路线图 |
| [docs/modules/boot-and-uefi.md](docs/modules/boot-and-uefi.md) | DarwinBoot UEFI、SM8650 低地址 MPSS 内存预留、Fastboot 纯内存引导与 SharkyBoot 独立双系统方案 |
| [docs/modules/kernel-and-prelink.md](docs/modules/kernel-and-prelink.md) | `xnu-11417.140.69` 补丁序列、34-root `XnuPrelink`、4K AMFI 与全面屏边缘手势补丁说明 |
| [docs/modules/display-and-graphics.md](docs/modules/display-and-graphics.md) | SM8650 DPU 10.0 UBWC 4.0 直扫、Adreno 750 内核栈、`NativeMetal` V2 与 Iris33 硬件视频解码 |
| [docs/modules/storage-usb-input.md](docs/modules/storage-usb-input.md) | UFS 4.0 32 槽零拷贝 DMA、APFS 持久化存储、DWC3 USB 栈、S3910 触控、实体按键与键盘布局 |
| [docs/modules/connectivity-and-cellular.md](docs/modules/connectivity-and-cellular.md) | WCN7850 VHT80 Wi-Fi 与 5 GHz SoftAP 个人热点、MPSS 5G/4G 基带与 IPA v5.5 硬件数据通路 |
| [docs/modules/audio-haptics-power.md](docs/modules/audio-haptics-power.md) | ADSP AudioReach + 双 CS35L41 立体声外放、PM8550 手电筒、PM8550B 线性马达与 TSENS/DVFS 温控电源 |

<h3 align="center">构建与打包脚本（<code>scripts/</code>、<code>tools/</code>、<code>uefi/</code>）</h3>

| 阶段 | 脚本路径 | 功能说明 |
| :--- | :--- | :--- |
| **一键打包入口** | [`scripts/prepare-unixnu-workspace.py`](scripts/prepare-unixnu-workspace.py) / [`scripts/package.sh`](scripts/package.sh) / [`board.toml`](board.toml) / [`unixnu.local.toml.example`](unixnu.local.toml.example) | 遵循 UniXNU 规范的标准一键发布入口（`unixnu release`），读取 `board.toml` 串联依赖、补丁、内核/驱动/UEFI、`NativeMetal` V2 运行时（[`build-houji-runtime.py`](scripts/build-houji-runtime.py)）、后置预链接（[`prelink-and-postprocess-houji.py`](scripts/prelink-and-postprocess-houji.py)）与 `boot.img` 校验 |
| **固件获取** | [`scripts/download-houji-firmware.py`](scripts/download-houji-firmware.py) / [`scripts/extract-houji-firmware.py`](scripts/extract-houji-firmware.py) | 按 `board.toml` 固定校验从官方原厂包流式提取本地构建所需 GPU 固件至 `.cache/firmware/` |
| **内核与驱动构建** | [`scripts/build-houji-source-storage.py`](scripts/build-houji-source-storage.py) / [`scripts/build-houji-display-hid.py`](scripts/build-houji-display-hid.py) / [`scripts/build-houji-gpu.py`](scripts/build-houji-gpu.py) / [`scripts/build-houji-usb.py`](scripts/build-houji-usb.py) / [`scripts/build-houji-iris.py`](scripts/build-houji-iris.py) | 编译 UFS/ADSP/基带/音频/手电筒/线性马达、DPU10/显示/触控、Adreno 750 GPU、DWC3 USB 与 Iris33 静态库（自动幂等应用对应子模块补丁） |
| **图形栈与着色器种子** | [`scripts/build-houji-nativemetal.py`](scripts/build-houji-nativemetal.py) / [`scripts/build-houji-air-seed.py`](scripts/build-houji-air-seed.py) | 应用 `NativeMetal` V2 与 Mesa IR3 补丁编译 4 KiB 签名 `NativeAdrenoMetal.bundle`，并可基于本地供体根文件系统离线预编译 `air-cache.nmpack` 着色器种子 |
| **用户态组件构建** | [`scripts/build-houji-audio-hal.py`](scripts/build-houji-audio-hal.py) / [`tools/audio/build-houji-audio-hal.py`](tools/audio/build-houji-audio-hal.py) / [`tools/sapd/build-macos-ios.sh`](tools/sapd/build-macos-ios.sh) | 编译 CoreAudio 扬声器与线性马达 HAL 插件（`HoujiAudio.driver`）及账号/端侧解密组件 |
| **插件与 TrustCache 更新** | [`scripts/pack-nativemetal-addon.py`](scripts/pack-nativemetal-addon.py) | 将新编译的 `NativeAdrenoMetal.bundle` 与 `air-cache.nmpack` 封装入 `NGPUADD2` 插件包并同步更新外部 TrustCache Bundle 的 SHA-256 CDHash |
| **5 阶段镜像打包** | [`scripts/pack-ios18-boot.py`](scripts/pack-ios18-boot.py) | 统一串联并强校验 34-root `XnuPrelink` → [`patch-22G100-4k-amfi.py`](scripts/patch-22G100-4k-amfi.py) → [`patch-22g100-edge-latch.py`](scripts/patch-22g100-edge-latch.py) → [`embed-wifi-firmware.py`](scripts/embed-wifi-firmware.py) / [`embed-iris-firmware.py`](scripts/embed-iris-firmware.py) / 可选 [`embed-fp-seed.py`](scripts/embed-fp-seed.py) → [`make-houji-ios18-bootimg.py`](scripts/make-houji-ios18-bootimg.py)（含 [`fix-houji-payload-crc.py`](scripts/fix-houji-payload-crc.py) 校验修正） |
| **双系统 UEFI 打包** | [`uefi/sharkyboot/patch_silent_uefi.py`](uefi/sharkyboot/patch_silent_uefi.py) / [`uefi/sharkyboot/patch_dualboot_img.py`](uefi/sharkyboot/patch_dualboot_img.py) | 静默化 UEFI 启动画面并配合 `SharkyBootDxe.c` 封装独立双系统 `boot_a` 镜像 |

<br />

<h2 align="center">致谢与许可</h2>

感谢以下开源项目与社区移植工作为本仓库提供的核心框架、驱动实现、编译器基础设施及技术研究参考：

- **核心框架与图形基础设施**：[UniXNU](https://github.com/UniXNU/UniXNU)、[UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal)、[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)、[Apple Open Source](https://github.com/apple-oss-distributions)、[Linux Kernel](https://github.com/torvalds/linux) 与 [Mesa / Freedreno](https://gitlab.freedesktop.org/mesa/mesa)。
- **骁龙平台移植与子系统参考**：[UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)（小米平板 6S Pro / SM8550 参考板级），以及 RedMagic（`NX769J` / `NX789J`）、`coachz` 基带桥接研究与社区高通 iOS 移植探索者的公开技术资料。
- **应用生态与构建工具链**：[unfairplay](https://github.com/DrWhax/unfairplay)、[fairplay-decrypt](https://github.com/EthanArbuckle/fairplay-decrypt)、[ipatool](https://github.com/majd/ipatool)、[apple-auth](https://github.com/apple-auth/apple-auth)、[Unicorn Engine](https://github.com/unicorn-engine/unicorn)、[Mbed TLS](https://github.com/Mbed-TLS/mbedtls)、[Procursus ldid](https://github.com/ProcursusTeam/ldid) 与 [blacktop/ipsw](https://github.com/blacktop/ipsw)。

本仓库包含来自多个开源许可体系的代码与补丁，各文件及目录均完整保留其原作者版权声明与上游许可条款，详见 [COPYING.md](COPYING.md)。

<br />

<h2 align="center">风险提示与免责声明</h2>

> [!WARNING]
> 本项目仅供技术研究与学习交流使用。对移动设备执行引导加载程序解锁、分区调整或非官方系统测试存在数据丢失风险，请在操作前完整备份原厂分区及个人数据。本项目与 Apple Inc.、Xiaomi Corporation 及 Qualcomm Incorporated 均无任何关联。
