# UniXNU-houji 技术文档索引

本目录提供 **Xiaomi 14（代号 `houji`，Qualcomm SM8650）iOS 16.7.16（Build 20H392 / Darwin 23.6）** 社区移植项目的完整技术文档、从零复现构建指南与 UniXNU 合规边界说明。

> **重要合规声明**：本仓库严格遵循 [UniXNU 官方仓库规范](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md)，仅包含开源源码、XNU 补丁系列、板级驱动、构建配置与校验脚本，**不分发任何 Apple IPSW、kernelcache、APFS 系统镜像、Data 种子、TrustCache、Qualcomm 专有固件或预编译 `boot.img`**。详见 [合规与分发规范](compliance-and-redistribution.md)。

---

## 文档导航

### 核心指南

| 文档 | 内容摘要 |
| --- | --- |
| [完整构建与打包指南](build-guide.md) | 第三方开发者基于本仓库从零准备专有输入、构建 XNU 内核、用户态 GPU Addon、APFS 根卷与 Data 种子、组装纯内存启动镜像及回滚的完整流程 |
| [合规与分发规范](compliance-and-redistribution.md) | UniXNU 仓库规范对照、允许上传与严禁分发清单、`proprietary-files.txt` 与 `.cache/firmware/` 机制、GitHub Actions 产物规范与开源许可说明 |

### 子系统与模块说明

| 模块文档 | 覆盖范围与对应源码路径 |
| --- | --- |
| [引导链与 UEFI 交接](modules/boot-and-uefi.md) | Mu-Silicium UEFI、DarwinBoot、`HoujiInitrdDxe` CRC32、ADT 生成（`scripts/make-houji-adt.py`）、`< 1024 B` 启动参数预算、`SHNGROOT` 双窗口与 `ramoops` 持久化日志 |
| [XNU 补丁与预链接](modules/xnu-patches.md) | 全部 57 个 `patches/xnu/*.patch` 分类索引、20H392 `Libm`/AMFI 预链接校验、`NativeAES` 绑定（`ci-hooks/`）及 CI 后二进制补丁阶段 |
| [120 Hz 显示与现代背光架构](modules/display-and-backlight.md) | `AppleCLCD` / `SweetSurface` / `HoujiFramebuffer` 4 缓冲异步无撕裂 120 Hz 管线、`CA_DISABLE_DETACHED` 单层合成、`new-backlight-architecture` 现代背光与 MIPI DSI DCS `0x51` |
| [Adreno 750 GPU 与图形加速](modules/gpu-and-graphics.md) | SM8650 Adreno 750 GMU/SMMU/OPP 调频（`package-gpu/`、`scripts/build-houji-gpu.py`）、Metal → `metal2vulkan` → Turnip Darwin 用户态栈、`NGPUADD2` 与 TrustCache 合并 |
| [SM8650 温控闭环与电源治理](modules/thermal-and-power.md) | TSENS v2 + 4 域 EPSS LMH、34 通道 `D22AP` `IOHIDEventService` 热传感器对接 `thermalmonitord`、CPU/GPU DVFS 限频、只读 ADSP PMIC GLINK 实时电量与空闲功耗治理 |
| [WCN7850 原生 Wi-Fi 与网络协议栈](modules/wifi-and-networking.md) | PCIe/MHI/QMI/WMI 原生数据面（`patches/xnu/houji-wifi-native.patch`）、32 位原子 DMA 指针、双频切换与 BearSSL WPA2/WPA3-SAE、iOS 16 NECP ABI 与 `__WIFI_FW` 外置固件段嵌入 |
| [原生 UFS 存储、系统应用与输入设备](modules/storage-and-input.md) | `vendor/drivers/NativeUfs/` + SMMU-500、合并 `Cryptex1,AppOS` 与 32 个预置应用、`225 GiB` 稀疏 APFS Data 种子、统一储存容量上报、原生触控 v46 与 PMIC 物理按键 |
| [CI 工作流、宿主机单测与诊断校验](modules/ci-and-verification.md) | 4 个合规 GitHub Actions 工作流、宿主机 C/C++ 单元测试（`package-gpu/tests/`）、上机前镜像门禁（`verify-boot-image.py`）、合规检查（`verify-houji-compliance.py`）与 TWRP 日志导出 |

---

## 仓库目录总览

```text
UniXNU-houji/
├── AGENTS.md                       # 仓库协作与 UniXNU 合规强制准则
├── LICENSE                         # BSD-2-Clause-Patent 许可证
├── README.md                       # 双语项目概览与当前子系统状态
├── board.toml                      # Xiaomi 14 (houji / SM8650) 板级配置与 20H392 预链接锚点
├── proprietary-files.txt           # 外部专有输入声明清单（来源、用途与 SHA-256 校验值）
├── local.toml.example              # 本地非受控路径覆盖模板（复制为 git-ignored 的 local.toml）
├── unixnu.lock                     # 上游 Apple OSS 源码（xnu、corecrypto 等）精确提交锁定
├── .gitignore                      # 严格屏蔽固件、IPSW、镜像、缓存与本地配置
├── .github/workflows/              # 4 个只读权限、无公开 Release 二进制分发的 macOS CI 工作流
│   ├── houji-kernel.yml            # XNU 内核与板级驱动构建
│   ├── houji-m2v-userland.yml      # Turnip Darwin + AdrenoMetal + metal2vulkan + AppOS 构建
│   ├── merged-root.yml             # 合并 OS + SystemOS + AppOS 只读 APFS 根卷构建
│   └── data-seed-225g.yml          # 225 GiB 稀疏 APFS Data 种子构建与 fsck_apfs 校验
├── ci-hooks/                       # NativeAES 构造/析构基类绑定改写钩子
├── configs/
│   ├── houji_defconfig             # houji 内核构建开关配置
│   └── unixnu.toml.template        # 已验证 p3w-4 完整 DarwinBoot 配置与 < 1024 B 启动参数模板
├── docs/                           # 本技术文档目录
├── package-gpu/                    # Adreno 750 电源/命令/发布、CPU/GPU DVFS、TSENS 温控与宿主机单测
├── patches/
│   ├── xnu/                        # 57 个有序 XNU 内核补丁（含 SweetDisplay、WCN7850 Wi-Fi、储存容量上报等）
│   ├── drivers/Adreno740/          # 4 个上游 Adreno740 驱动适配补丁（A750 SQE、一致性内存、iOS 16 ABI）
│   ├── m2v-phase2/                 # 2 个 metal2vulkan 运行时优化补丁
│   ├── uefi/                       # UEFI 日志落盘与二维码标记补丁
│   └── *.patch                     # XNU IORPC、NativeAES、20H392 Libm 预链接、firehose 暂存补丁
├── scripts/                        # 驱动构建、ADT 生成、IPSW 成员流式拉取、固件打包、镜像组装与合规校验脚本
├── targets/
│   └── iphone16.json               # iOS 16.7.16 (20H392 / iPhone10,3 / d22ap) 目标系统身份描述
├── uefi/
│   └── houji-wifi-handoff/         # Xiaomi 14 WCN7850 UEFI -> XNU PCIe 交接头文件与 10 路供电硬件表
└── vendor/
    ├── drivers/
    │   ├── HoujiFramebuffer/       # 120 Hz 显示桥接与现代背光初始化驱动
    │   ├── HoujiHID/               # 原生触控、边沿手势汇编钩子、PMIC 按键、面板电源/背光与 34 通道热传感器
    │   ├── NativeRamBlock/         # RAMDisk 与 NGPUADD2 GPU Addon 内存块载体驱动
    │   └── NativeUfs/              # SM8650 原生 UFS 驱动与 ADSP PMIC GLINK 只读电池遥测栈
    └── gpu/
        ├── Sm8550Platform/         # 固定版本的 SM8550/SM8650 GMU 与 Command DB 平台库
        ├── linux-src/              # 11 个 Linux v6.16 开源寄存器/DTS/OPP 定义文件（GPL-2.0）
        └── generated/              # 由上述 Linux 开源文件派生的 C 头文件（不含任何专有固件字节）
```
