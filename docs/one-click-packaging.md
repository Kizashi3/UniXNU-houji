# 一键出包脚本使用指南（`scripts/package.sh` + `board.toml`）

本文档专门面向希望通过标准一键出包流程构建 **Xiaomi 14（`houji`，SM8650）— iOS 18.6.2（`22G100`，`arm64e`）** 启动镜像的开发者，完整说明**构建主机环境要求、目录结构、外部专有输入准备、配置项说明、端到端执行步骤、产物校验、安全实机测试、可选扩展及常见故障排查**。

> [!IMPORTANT]
> 本仓库的一键出包流程已于全隔离洁净室环境（零构建缓存、`UniXNU@0ae58170` + `NativeMetal@24d15979` + `Kizashi3/uefi-houji`）下完整跑通，且产出的**未经任何二次修改**的 `boot.img` 已在小米 14 实机上通过仅 RAM 引导（`fastboot boot`）验证进入 iOS 18.6.2 桌面（USB、120 Hz DPU 10.0 UBWC 4.0 直出、`NativeMetal` V2、WCN7850 Wi-Fi、触控、音频、电量与温控均正常）。
>
> 开始前请务必先阅读 [合规与分发规范](compliance-and-redistribution.md)：所有 Apple IPSW 资产、高通/小米专有固件、APFS Data 种子及个人 FairPlay 凭证均仅存放于本地忽略目录，**严禁提交至 Git 仓库或公开发布**。

---

## 1. 主机环境要求

### 1.1 硬件与操作系统

| 项目 | 最低要求 | 推荐配置 | 说明 |
| :--- | :--- | :--- | :--- |
| **主机系统** | macOS 14 Sonoma（x86_64 / arm64） | macOS 15 Sequoia（Apple Silicon / Intel） | 依赖 Xcode iPhoneOS SDK、macOS `/usr/bin/aea` 及 Mach-O 工具链 |
| **Xcode / SDK** | Xcode 16.2（含 iPhoneOS 18 SDK） | Xcode 16.4+（含 iPhoneOS 18 SDK） | `fileset-22G100-symbols.json` 已内置跨 Xcode 16.2/16.4+ KPI 审查锚点 |
| **磁盘可用空间** | 40 GiB | 60 GiB+ | 含 XNU 源码、首次 RELEASE LTO 参考内核、Mesa、Rust 目标目录与 22G100 供体 DMG |
| **内存** | 16 GiB | 32 GiB | XNU LTO 链接与 `NativeMetal` Fat LTO 峰值内存占用较高 |
| **网络环境** | 可访问 GitHub、Apple CDN 与小米官方固件源 | 稳定宽带（首次拉取约 7–10 GiB） | 首次拉取后均可复用本地缓存离线重编 |

### 1.2 必需命令行工具

```bash
# 1. 基础构建与编译依赖（Homebrew）
brew install git python@3.12 dtc unifdef cmake ninja bison glslang llvm lld mtools erofs-utils

# 2. Apple AEA 磁盘镜像解密密钥提取工具（用于自动解密官方 22G100 IPSW 中的 OS DMG）
brew install blacktop/tap/ipsw

# 3. 实机纯内存测试工具（可选，仅在测试机直连本机时需要）
brew install android-platform-tools

# 4. Python 依赖（供 FAT32 封装与构建脚本使用）
python3 -m pip install --user pyfatfs

# 5. Rust 工具链（供编译 UniXNU/NativeMetal V2 arm64e-apple-ios）
#    需支持 -Z build-std=core,alloc（如 rustup nightly / 1.98.0 + rust-src）
rustup component add rust-src
```

> [!NOTE]
> **关于 `mig` / `iig` 版本兼容（Xcode 16.2 或 Xcode 26+ 主机必读）**：
> - `xnu-11417.140.69` 需要支持 `-mach_msg2` 的 `mig`/`migcom` 以及与 DriverKit-440 匹配的 `iig`。
> - 若当前 Xcode 自带的 `mig` 或 `iig` 与 `xnu-11417` 不匹配（例如出现 `clang: error: unknown argument: '-mach_msg2'` 或 `use of undeclared identifier 'IORPCMessageFromMach'`），只需将兼容 `xnu-11417` 的 `mig`、`iig` 置于 `~/local-xnu-tools/bin/`（对应的 `migcom` 置于 `~/local-xnu-tools/libexec/`）并将该目录加到 `PATH` 最前方。
> - 主内核脚本 `build-xnu-4k-baseline.sh` 与参考内核补丁 `0003-unixnu-ios18-fileset-ref-stubs.patch` 都会自动检测并透传 `MIG` / `MIGCOM` / `IIG`，无需手动改 Makefile。

---

## 2. 推荐目录结构与仓库检出

`board.toml` 默认假设本仓库与上游 `UniXNU`、UEFI 仓库 `uefi-houji` **并列存放**在同一父目录（例如 `~/houji-workspace/`）：

```text
houji-workspace/
├── UniXNU/                         # UniXNU/UniXNU @ 0ae5817064e64896e2bdb1b73ec5bbce6d7d68ff
│   ├── drivers/NativeMetal/        # UniXNU/NativeMetal @ 24d15979cf470f90b312c2c5db42f41a80638e0b
│   └── unixnu.local.toml           # 本机构建输入配置（从本仓库示例复制，不入库）
├── uefi-houji/                     # Kizashi3/uefi-houji（Mu-Silicium BootShim / EDK II）
└── UniXNU-houji/                   # 本仓库（Kizashi3/UniXNU-houji）
    └── .cache/firmware/            # 本机提取的原厂专有固件（已 .gitignore）
        ├── gpu/
        ├── wifi/
        ├── bluetooth/
        ├── video/
        └── uefi/
```

执行以下命令拉取固定基线（不会对上游仓库产生任何推送或远程改写）：

```bash
mkdir -p ~/houji-workspace && cd ~/houji-workspace

# 1. 本设备仓库
git clone https://github.com/Kizashi3/UniXNU-houji.git

# 2. 固定基线的 UniXNU 主框架及其子模块
git clone https://github.com/UniXNU/UniXNU.git
git -C UniXNU checkout 0ae5817064e64896e2bdb1b73ec5bbce6d7d68ff
git -C UniXNU submodule update --init --recursive

# 3. 固定基线的 NativeMetal 渲染栈（原始未打补丁基线，打包时会自动在临时暂存区打补丁）
git clone https://github.com/UniXNU/NativeMetal.git UniXNU/drivers/NativeMetal
git -C UniXNU/drivers/NativeMetal checkout 24d15979cf470f90b312c2c5db42f41a80638e0b

# 4. 小米 14 Mu-Silicium UEFI 仓库（供 BootShim 与 EDK II 构建）
git clone https://github.com/Kizashi3/uefi-houji.git
```

---

## 3. 准备本地专有输入（`.cache/firmware/`）

按 [proprietary-files.txt](../proprietary-files.txt) 在 `UniXNU-houji/.cache/firmware/` 下准备硬件专有输入：

### 3.1 自动化下载并流式提取小米 14 原厂固件

本仓库内置的下载与流式解包脚本可直接从官方 HyperOS 线刷包及 `linux-firmware` 提取 GPU / DTB / Wi-Fi / 蓝牙 / Iris33 固件，无需 `root` 挂载且会自动校验哈希：

```bash
cd ~/houji-workspace/UniXNU-houji

# 1. 并发拉取 board.toml 锁定的官方小米 14 线刷包与 linux-firmware gen70900_sqe.fw
python3 scripts/download-houji-firmware.py

# 2. 流式提取 GPU、DTB、Wi-Fi、视频固件并在校验后自动删除源压缩包
python3 scripts/extract-houji-firmware.py --delete-archive
```

确认 `.cache/firmware/` 下包含以下文件（未列出的可选项见第 7 节）：

| 路径（相对于 `UniXNU-houji/.cache/firmware/`） | 用途 | 是否必需 |
| :--- | :--- | :--- |
| `gpu/gmu_gen70900.bin`、`gpu/gen70900_sqe.fw`、`gpu/gen70900_aqe.fw`、`gpu/gen70900_zap.mbn` | Adreno 750 GPU 固件（`build-houji-gpu.py`） | **必需** |
| `uefi/houji.dtb` | 小米 14 原厂合并后板级 DTB（供 `mkbootimg` 与 ADT 生成） | **必需** |
| `uefi/SILICIUM_UEFI-arm64e.fd` | 预编译 DarwinBoot/Silicium `arm64e` UEFI 固件卷 | 可选（提供后可跳过 EDK II 编译，极大提速） |
| `wifi/houji-wcn7850.gwfw` | 封装后的 WCN7850 Wi-Fi 固件包（嵌入 `__WIFI_FW` 只读段） | 推荐（无此文件时跳过 Wi-Fi 固件嵌入） |
| `bluetooth/hmtbtfw20.tlv`、`bluetooth/hmtnv20.bin` | WCN7850 原生蓝牙固件（提取自原厂 `bluetooth.img`） | 推荐（提供即启用原生蓝牙与 A2DP 音频） |
| `video/vpu33_4v.mbn` | Iris33 VPU3.3 硬件视频解码固件（嵌入 `__IRIS_FW` 只读段） | 推荐（无此文件时跳过视频固件嵌入） |

### 3.2 Apple iOS 18.6.2（`22G100`）供体资产与 Data 种子

- **IPSW 供体**：`scripts/package.sh` 默认按 `profiles/os/ios-18.6.2-22G100/profile.toml` 通过 HTTP Range 按需流式拉取 Apple 官方 `iPhone15,2_18.6.2_22G100_Restore.ipsw` 的必需分段（含 `KernelCache`、3 枚 `TrustCache` 与 `043-18532-102.dmg.aea`），并自动调用 `ipsw` + `/usr/bin/aea` 解密缓存至 `UniXNU/out/ipsw/22G100/`。
  - 如本地已有解压好的 `kernelcache.release.iphone15.macho` 或本地完整 `.ipsw`，可在 `unixnu.local.toml` 中通过 `kernelcache = "..."` 或 `ipsw = "..."` 直接复用。
- **持久化 APFS Data 种子（`data-22G100-100g.dbr`）**：
  - > [!CAUTION]
    > **若设备已经完成过首次安装并拥有持久化 APFS Data 分区（`sda34`），必须继续复用你当初的 `data-22G100-100g.dbr`（在 `unixnu.local.toml` 中配置 `data_ramdisk = "..."`），切勿重新生成新的 Data 种子！** 否则 Data Volume UUID 会变化导致已有用户数据无法挂载。
  - 若为**全新设备的首次安装**，在首次执行 `scripts/package.sh` 时追加 `--init-data`，将由构建系统绑定新 Data UUID 并生成首次安装种子；生成后请妥善备份并在后续构建中通过 `data_ramdisk` 固定复用。

---

## 4. 配置 `unixnu.local.toml`

`unixnu` 默认读取 `../UniXNU/unixnu.local.toml`（也可放在任意位置并通过 `--config /path/to/unixnu.local.toml` 显式指定）：

```bash
cp ~/houji-workspace/UniXNU-houji/unixnu.local.toml.example ~/houji-workspace/UniXNU/unixnu.local.toml
```

编辑 `~/houji-workspace/UniXNU/unixnu.local.toml`，按本机实际路径填写：

```toml
[build]
# 本地 Kizashi3/uefi-houji（Mu-Silicium）路径
uefi = "/Users/<you>/houji-workspace/uefi-houji"

# 可选：若已有预编好的 arm64e DarwinBoot/Silicium UEFI 卷，配置后可跳过 EDK II 构建
# fd = "/Users/<you>/houji-workspace/UniXNU-houji/.cache/firmware/uefi/SILICIUM_UEFI-arm64e.fd"

# 小米 14 原厂板级 DTB（默认使用设备仓库内 .cache/firmware/uefi/houji.dtb）
dtb = "/Users/<you>/houji-workspace/UniXNU-houji/.cache/firmware/uefi/houji.dtb"

# 可选：若已有解压好的 iOS 18.6.2 (22G100) iPhone15,2 kernelcache Mach-O，可跳过重复解压
# kernelcache = "/path/to/kernelcache.release.iphone15.macho"

# 已有安装必须指向原持久化 100 GiB APFS Data 种子（全新首次安装请注释此行并传 --init-data）
data_ramdisk = "/path/to/data-22G100-100g.dbr"

# 必填：每台设备专属的 8 位十六进制平台种子（严禁提交至仓库；也可通过环境变量 UNIXNU_UNIQUE_CHIP_ID 传入）
unique_chip_id = "11223344"
```

---

## 5. 执行一键出包

### 步骤 1：初始化本地 `UniXNU` 工作区（幂等）

将本仓库的 `ios-18.6.2-22G100` OS 配置、脚本覆盖层、Mesa IR3 补丁、`XnuPrelink` 符号夹具以及 `Adreno740` / `DarwinBoot` / `build-fileset-release-reference.py` 补丁注入本地 `../UniXNU`：

```bash
cd ~/houji-workspace/UniXNU-houji
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU
```

看到 `READY: .../UniXNU is configured for Xiaomi 14 iOS 18.6.2 (22G100).` 即表示工作区准备完成（可安全重复运行）。

### 步骤 2：预检配置与 111 项 XNU 补丁序列（不触发编译）

```bash
bash scripts/package.sh --no-deps --check
```

此步骤会验证 `board.toml`、`houji_ios18_defconfig` 以及全部 111 项 `patches/xnu-11417/` 补丁均可无冲突应用。

### 步骤 3：全量一键构建并打包 `boot.img`

```bash
# 若已按第 1 节安装完本机依赖，推荐加 --no-deps 跳过 Homebrew 自动检查
bash scripts/package.sh --no-deps

# 若在非默认位置存放了配置文件：
# bash scripts/package.sh --no-deps --config /path/to/unixnu.local.toml

# 若为全新设备的首次安装（无既有 data_ramdisk）：
# bash scripts/package.sh --no-deps --init-data
```

### 一键流程内部自动执行的 6 个阶段

| 阶段 | 执行内容 | 预计耗时（首次 / 增量） |
| :--- | :--- | :--- |
| **`deps` / `preflight`** | 检查工具链、加载 `houji_ios18_defconfig` 与本地路径配置 | < 5 秒 |
| **`patches`** | 按 `series` 顺序校验并应用 112 项 `xnu-11417` 内核补丁 | ~10 秒 |
| **`runtime`**（`build-houji-runtime.py`） | 编译 Mesa IR3 编译器归档、`NativeMetal` V2（4 KiB 签名 `arm64e`）、`HoujiAudio.driver` CoreAudio HAL、键盘几何修正库、GPS Eureka 及蓝牙 Type0/BlueTool 适配组件，封装 `NGPUADD2` 与合并版 TrustCache | ~6–10 分钟 / ~30 秒 |
| **`kernel`** | 编译 10 项板级静态库（`corecrypto`、`ArmDTPlatform`、`ArmCpu`、`libpthread`、`houji-source-storage`、`houji-display-hid`、`houji-gpu`、`houji-usb`、`houji-iris`）及 `xnu-11417.140.69` 内核 | ~10–15 分钟 / ~1 分钟 |
| **`prelink`**（`prelink-and-postprocess-houji.py`） | 首次自动构建 `iOS 18.6 / Darwin 24.6.0` RELEASE LTO 参考内核（含 `LC_DYLD_CHAINED_FIXUPS`），随后执行 34-root `XnuPrelink`（零未解析）、4K AMFI + CoreTrust 补丁、全面屏边缘手势锁存补丁（硬断言 `PASS:`）及 WCN7850 / Iris33 固件只读段嵌入 | ~15–20 分钟（仅首次参考内核） / ~2 分钟 |
| **`payload` / `pack` / `verify`** | 编译 `houji.dts` -> `hardware.dtb` -> Apple DeviceTree（ADT），封装 `176 MiB` `HOUJIXNU` FAT32 载荷并锁定整卷 `CRC32 = 0x0525501f`，按实机 v0 内存布局打包 `boot.img` 并输出 SHA-256 与清单 | ~15 秒 |

构建成功后，所有最终产物位于 `../UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/`：

| 产物路径（相对 `out/houji/ios-18.6.2-22G100/houji_ios18/`） | 典型大小 | 说明 |
| :--- | :--- | :--- |
| `boot/boot.img` | 约 `186,447,872 B`（177.8 MiB，上限 `201,326,592 B`） | 可直接用于 `fastboot boot` 的完整 Android v0 启动镜像（体积随 `houji.dtb` 与 `SILICIUM_UEFI.fd` 压缩后长度略有浮动） |
| `payload/payload.img` | `184,549,376 B`（176 MiB） | `HOUJIXNU` FAT32 载荷（`CRC32 = 0x0525501f`） |
| `kernel/kernel.macho` | ~85 MB | 完成 34-root 预链接与后处理的最终 `arm64e` XNU 内核 |
| `package.manifest.json` | 数 KB | 本次构建全部输入、产物与 SHA-256 校验清单 |

---

## 6. 实机安全引导验证（仅 RAM 启动）

> [!WARNING]
> **测试新镜像时请始终使用 `fastboot boot`（纯内存临时启动），严禁直接 `fastboot flash` 刷写原厂 `boot_a` / `boot_b` 分区！** 纯内存引导不改动任何原厂 HyperOS 分区，异常时重启即可恢复原厂系统。

### 6.1 区分“临时加载启动镜像”与“进入系统桌面”的前提

首次在小米 14 上复现时，务必区分以下两个阶段：

1. **仅 RAM 临时加载启动镜像（UEFI → XNU → `NativeUfs`）**：
   - 即使手机**只有原厂安卓分区布局**（尚未创建 `ios18` 分区），`fastboot boot boot.img` 仍可验证 `BootShim` + `SILICIUM_UEFI.fd` + `DarwinBoot` 校验 `176 MiB` `HOUJIXNU` 载荷（`CRC32 = 0x0525501f`）、拉起 `kernel.macho` 与 UFS 4.0 驱动并扫描 GPT 分区表。
   - 由于 `board.toml` 默认携带 `native-ufs-root=1 houji-root-partition=ios18`，`drivers/NativeUfs/RootLayout.h` 在显式指定分区名时**严格只匹配 `ios18`，绝不回退到原厂 `userdata`（`sda33`）**。因此缺少 `ios18` 分区时内核会记录 `no matching root partition` 并在挂载根卷前停止（不写入任何安卓分区，也不会进入 iOS 桌面）；仅有空 `ios18` 分区而无合法 `SHNGROOT` v1 清单头时会在校验块 0 魔数阶段停止。
2. **完整进入 iOS 18.6.2 系统桌面**：
   - 要求实机已提前预置独立的 **`ios18` 分区（`sda34`）**，并在其中写入 22G100 只读 `SHNGROOT` 根卷（`SystemOS` + `OS`），同时隔离保留原厂 HyperOS `userdata`（`sda33`）只读不写。
   - 只读核验 `ios18` 分区与 `SHNGROOT` 首块魔数的命令见 [存储、USB 与输入指南](modules/storage-usb-input.md#只读确认-ios18-根卷前提仅安卓分区布局时的行为说明)。

### 6.2 实机启动与重启回程验收

将小米 14 进入 Fastboot 模式并连接电脑：

```bash
fastboot boot ../UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/boot/boot.img
```

满足 `ios18` 根卷前提时的正常启动表现：
- 约 15–30 秒内经过 UEFI 与白苹果进度条进入 iOS 18.6.2 主屏幕；
- USB 连接电脑可识别 `iPhone15,2 / D73AP / 18.6.2 (22G100)`；
- 120 Hz DPU 10.0 UBWC 4.0 直出、`NativeMetal` V2 渲染、WCN7850 Wi-Fi / 蓝牙、S3910 触控、实体按键、立体声扬声器、麦克风、手电筒与线性马达均可正常使用。

**重启回程与 `houji-bcb` 行为（以 `drivers/NativeUfs/NativeUfs.cpp` 实际实现为准）**：
- **省略 `houji-bcb`（当前 `board.toml` 默认状态）**：挂载 `ios18` 根卷后，`houjiInstallExit()` 会按默认目标 **`bootonce-bootloader`** 向 `misc` 分区（LBA `1024`）写入一次性 Fastboot 标记（`HOUJI-BOOTEXIT: arm 'bootonce-bootloader' rc=1`）。因此**首次重启会被高通 ABL 拦进 Fastboot**；ABL 消费并清除该一次性标记后，执行 `fastboot reboot` 或再次重启即可进入安卓桌面。（注：若手机仅有原厂安卓分区而无 `ios18`，`NativeUfs` 在 `readRootLayout()` 提前返回，尚未执行到 `houjiInstallExit()`，不会写 `misc`。）
- **显式追加 `houji-bcb=off`（或 `houji-bcb=0`）**：跳过写 `misc`（`HOUJI-BOOTEXIT: arm 'off' rc=-2`），不修改 BCB，重启可直接按原厂引导链回到安卓桌面。
- **显式追加 `houji-bcb=recovery`**（回归调试推荐）：向 `misc` 写入 `boot-recovery`（`HOUJI-BOOTEXIT: arm 'boot-recovery' rc=1`），重启或 panic 后进入 **TWRP Recovery** 便于免按键执行 `adb reboot bootloader` 或只读采集日志；在 TWRP 中选择「重启系统」即可正常回到安卓桌面。

### 6.3 实测参考环境与校验口径

| 项目 | 实测参考值 / 校验说明 |
| :--- | :--- |
| **机型与地区** | 小米 14 标准版（`houji`，SM8650），国行版（CN，`23127PN0CC`） |
| **构建期公开固件源** | `board.toml` `[firmware.image]` 锁定小米官方公开国行线刷包 **`OS3.0.307.0.WNCCNXM`**（`houji_images_OS3.0.307.0.WNCCNXM_20260921.0000.00_16.0_cn_59aa823eac.tgz`，`9,570,518,171 B`，MD5 `59aa823eacaa3a165cc71723621b2d0b`，SHA-256 `2ae5613baf929700ed0137da0f844a21ada61f39d37f7b753ea4e5f808c99ec1`），用于公开提取 `houji.dtb` 与硬件固件 |
| **实测机实际系统/底包** | 实测机日常运行社区第三方移植的 HyperOS 4 移植包（`OS4.0.36.0.XNCCNXM`，底层指纹 `swinfo.fingerprint=houji:14/OS4.0.2.0.XNCCN:user`，基带 `MPSS.DE.5.0-CN-1cb5074db8`；`d067747` 及后续回归均在该机内环境下实测） |
| **洁净室首次验收提交** | `Kizashi3/UniXNU-houji@d067747` + `Kizashi3/uefi-houji@2f660c5` + `UniXNU@0ae58170` + `NativeMetal@24d15979`（`d067747` 首次验收时为 `NativeMetal@abc03b3`，现文档基线统一至 `24d15979`） |
| **镜像大小与 SHA-256 口径** | `payload.img` 固定为 `184,549,376 B`（`176 MiB`）且整卷 `CRC32 = 0x0525501f`；最终 `boot.img` 上限 `201,326,592 B`（已实测的一组 `darwinboot-mpss92` 输入：`bootshim.bin` 352 B + `SILICIUM_UEFI-arm64e.fd` 3,145,728 B + `houji.dtb` 961,025 B 打包为 `186,447,872 B`，不同 `dtb`/`fd` 压缩后总字节数会略有浮动）。另因内嵌每台设备独立的 `unique_chip_id` 与本地 `data-22G100-100g.dbr`，不同构建环境的 `boot.img` SHA-256 天然不同，完整本地清单记录于 `boot.json` 与 `package.manifest.json` |

---

## 7. 可选扩展功能（默认关闭，按需本地启用）

洁净室默认配置（`board.toml`）刻意关闭了依赖外部专有二进制的扩展功能（默认未加 `houji-sapd=1` 且 `coachz-baseband = 0`），确保任何人零私有资产也能稳定开箱进桌面。若你本地已准备好对应扩展，可通过环境变量按需注入：

| 环境变量 / 配置 | 作用 | 使用条件 |
| :--- | :--- | :--- |
| `HOUJI_AIR_SEED_PACK=/path/to/air-cache.nmpack` | 注入离线预编译着色器种子包，大幅缩短冷启首次渲染着色器编译时间 | 先用 `scripts/build-houji-air-seed.py` 在本地生成 `air-cache.nmpack` |
| `HOUJI_EXTRA_ADDON_DIR=/path/to/extra-ngpu` | 将本地额外的 `NGPUADD2` 扩展树一并打包并自动签名入合并版 TrustCache | 1. 启用 Apple ID 中继（`sapd`）：目录内提供 `usr-libexec/sapd-ios`、`usr-libexec/redwood_anisetted` 与 `xpc/launchd.plist.sig`，并在 `unixnu.local.toml` 中设置 `kernel_args = ["houji-sapd=1"]`（详参见 [App Store 与账号配置说明](appstore-fairplay-guide.md)）<br>2. 启用 Stage B 蜂窝基带：目录内提供 `baseband/Mav22/...` 与 `compat/CommCenter`，并在本地覆写 `coachz-baseband = 1` 与对应 `coachz-cellular-compat-sha256` |
| `HOUJI_FP_SEED_DIR=/path/to/private-fp-seed` | 将本机私有 FairPlay 凭证只读段（`__FP_SEED`）嵌入内核 | **严格私有，绝不可提交或分享给他人** |

---

## 8. 常见问题排查

| 现象 / 报错 | 原因 | 解决方法 |
| :--- | :--- | :--- |
| `ipsw not found on PATH` | 自动解密苹果官方 AEA 格式 OS DMG 时缺少 `ipsw` CLI | 执行 `brew install blacktop/tap/ipsw` 并确保 `/opt/homebrew/bin` 或 `/usr/local/bin` 在 `PATH` 中 |
| `clang: error: unknown argument: '-mach_msg2'` 或 `IORPCMessageFromMach` 未定义 | Xcode 自带 `mig` / `iig` 版本与 `xnu-11417` 不匹配 | 将兼容 `xnu-11417` 的 `mig`、`iig` 置于 `PATH` 前部（对应 `migcom` 置于 `../libexec/migcom`）后重跑 |
| `the platform seed is not stored in any repository: pass --unique-chip-id` | 未配置 `unique_chip_id` | 在 `../UniXNU/unixnu.local.toml` 的 `[build]` 下添加 `unique_chip_id = "<8位十六进制>"`，或导出 `UNIXNU_UNIQUE_CHIP_ID` |
| `No preserved Data seed` | 未提供已有 Data 种子，且未传 `--init-data` | 已有设备配置 `data_ramdisk = "/path/to/data-22G100-100g.dbr"`；全新首次安装追加 `--init-data` |
| `git failed (128): fatal: not a git repository` | `../UniXNU` 是通过 `git archive` 解压而非 `git clone` 检出 | 使用 `git clone` 检出 `UniXNU` 并初始化子模块（见第 2 节） |
| 亮苹果标后几秒自动重启进原厂系统 | 启用了 `houji-sapd=1` 但未通过 `HOUJI_EXTRA_ADDON_DIR` 提供 `sapd-ios` 与 `launchd.plist.sig` | 确认洁净室未额外传入 `houji-sapd=1`，或补全 `HOUJI_EXTRA_ADDON_DIR` 资产后重打包 |
| 长时间停留在白苹果且电脑识别不到 USB | 启用了 `coachz-baseband = 1` 但未将 `compat/CommCenter` 打入 TrustCache，导致 `CommCenter` 被 AMFI 循环查杀 | 洁净室保持 `coachz-baseband = 0`，仅在通过 `HOUJI_EXTRA_ADDON_DIR` 完整打包基带扩展时开启 |