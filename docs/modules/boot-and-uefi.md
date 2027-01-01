# 引导链、纯内存测试与 SharkyBoot 双系统 UEFI

本文档说明 **Xiaomi 14（`houji`，SM8650）** 的 `arm64e` DarwinBoot UEFI 引导链、`boot.img` 物理内存布局、开发期纯内存 `fastboot boot` 调试，以及脱离电脑的 **SharkyBoot 独立双系统冷启** 配置与排错。

---

## 一、架构与核心文件映射

| 文件 / 补丁 | 作用说明 |
| :--- | :--- |
| `patches/uefi/darwinboot-houji-arm64e.patch` | 放宽 `ParseKernel()` 对 `arm64e` PAC `cpusubtype` 标志位（`& 0x00ffffff`）的校验 |
| `patches/uefi/darwinboot-houji-mpss-low.patch` | 在低物理地址空间为 MPSS 基带预留连续页窗口（`mpss-page=`） |
| `patches/uefi/darwinboot-houji-sm8650-handoff.patch` | 补齐实测 `DarwinBoot@59fcf5d`（`DarwinBootPkg`）所需的 SM8650 改动：`0x8C0000000ULL` 高位 DDR 内核窗口 + `Cpu->SetMemoryAttributes(..., EFI_MEMORY_WB)`、`Entry.S` 关 MMU 前 `dc cvac` 清理 `DarwinEnter`，以及 `HoujiWifiBindAdt()`（`GpuPowerAdt.h` / `HoujiWifiAdtHandoff.h` / `WifiPcieReport.h`） |
| `board.toml`（`[firmware]`、`[bootimg]`、`[payload]`） | 声明 UEFI EDK II 构建参数、Android `boot.img` v0 加载地址、`176 MiB` `HOUJIXNU` 载荷与 `CRC32 = 0x0525501f` 校验锁 |
| `scripts/make-houji-ios18-bootimg.py` + `scripts/fix-houji-payload-crc.py` | 封装 178 MiB 启动镜像、写入 UEFI 菜单（`iOS 18.6.2` / `Reboot` / `Shutdown`）并锁定整卷 CRC32 |
| `uefi/sharkyboot/SharkyBootDxe.c` | 原生 1.5× Retina 双系统图形启动菜单 DXE 驱动（支持音量键选择、电源键确认） |
| `uefi/sharkyboot/patch_silent_uefi.py` | 安全静默化 `SILICIUM_UEFI-arm64e.fd` 中的帧缓冲串口输出与 `GraphicsConsoleDxe`，同时保持 `SimpleFbDxe` GOP 完好 |
| `uefi/sharkyboot/patch_dualboot_img.py` | 将原厂 96 MiB HyperOS `boot.img`、`BootShim.Dualboot.bin` 与静默化 UEFI FD 合并封装为保留 AVB0+AVBf 结构的双系统 `boot_a` 镜像 |

---

## 二、物理内存与镜像布局（实机验证值）

`board.toml` `[bootimg.image]` 锁定了小米 14 实机安全加载地址，严禁随意修改：

| 字段 | 数值 | 说明 |
| :--- | :--- | :--- |
| `header_version` / `pagesize` | `0` / `2048` | Android Boot Image v0 格式 |
| `base` / `kernel_offset` | `0x10000000` / `0x8000` | UEFI BootShim + FD 加载基址 `0x10008000` |
| `ramdisk_offset` | `0x98000000` | `payload.img` 物理地址 `0xa8000000`，避开 UEFI FD（`0xa2d00000`，3 MiB）与 ramoops（`0xa7000000`，4 MiB） |
| `tags_offset` | `0x100` | 设备树 `houji.dtb` 加载地址 `0x10000100` |
| `payload` 卷标 / 大小 / CRC32 | `HOUJIXNU` / `176 MiB` / `0x0525501f` | 整卷 FAT32 严格校验（`184,549,376 B`），最终 `boot.img` 典型约 `186,447,872 B`（随 `dtb`/`fd` 压缩长度略有浮动，上限 `201,326,592 B`） |

---

## 三、实操启用方式

### 方式 1：Fastboot 纯内存临时启动（推荐，零风险开发调试）

此方式完全不刷写原厂 `boot_a/boot_b` 与 `sda33`（`userdata`）系统数据分区：

```bash
# 1. 通过一键出包生成 boot.img（已有预编 UEFI 卷时在 unixnu.local.toml 中配置 fd 跳过 EDK II 编译）
bash scripts/package.sh --no-deps

# 2. 小米 14 进入 Fastboot 模式后仅 RAM 引导（严禁使用 fastboot flash）
fastboot boot ../UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/boot/boot.img
```

- **进入系统桌面的存储前提**：纯 RAM 引导在仅有原厂安卓分区布局的机器上可验证到 UEFI + `kernel.macho` + `NativeUfs` GPT 扫描，但因默认携带 `houji-root-partition=ios18` 且绝不回退到原厂 `userdata`，必须提前在设备预置独立 `ios18`（`sda34`）`SHNGROOT` 根卷才能完整进入 iOS 18.6.2 桌面（只读核验命令见 [storage-usb-input.md](storage-usb-input.md#只读确认-ios18-根卷前提仅安卓分区布局时的行为说明)）。
- **重启回程与 `houji-bcb` 行为（见 `drivers/NativeUfs/NativeUfs.cpp` `houjiBcbCommand` / `houjiInstallExit`）**：
  - **省略 `houji-bcb`（当前 `board.toml` 默认行为）**：挂载 `ios18` 根卷后，内核默认按 **`bootonce-bootloader`** 向 `misc`（LBA `1024`）写入一次性 Fastboot 标记（`HOUJI-BOOTEXIT: arm 'bootonce-bootloader' rc=1`），因此**首次重启会被 ABL 拦进 Fastboot**；ABL 清除该一次性标记后，执行 `fastboot reboot` 或再次重启即进入安卓桌面。（若仅有原厂安卓分区而无 `ios18`，驱动在 `readRootLayout()` 提前返回，不会写 `misc`。）
  - **显式追加 `houji-bcb=off`（或 `houji-bcb=0`）**：跳过写 `misc`（`HOUJI-BOOTEXIT: arm 'off' rc=-2`），完全不改写 BCB，关机/重启可直接按原厂引导链回到安卓桌面。
  - **显式追加 `houji-bcb=recovery`**（回归调试推荐，可在本地 `unixnu.local.toml` 的 `kernel_args` 中追加）：向 `misc` 写入 `boot-recovery`（`HOUJI-BOOTEXIT: arm 'boot-recovery' rc=1`），重启或 panic 后**进入 TWRP Recovery**（便于免按键执行 `adb reboot bootloader` 再次 `fastboot boot` 或只读提取日志）；此时在 TWRP 中点击「重启系统」即可正常回到安卓桌面。

### 方式 2：复用或重编 `SILICIUM_UEFI-arm64e.fd` 与 `BootShim`

- **复用预编 UEFI（推荐提速）**：将已验证的 `SILICIUM_UEFI-arm64e.fd` 置于 `.cache/firmware/uefi/SILICIUM_UEFI-arm64e.fd`，并在 `../UniXNU/unixnu.local.toml` 中设置 `fd = "..."`（或在命令行传 `--fd ...`）。
- **从源码重编 UEFI 与 `DarwinBoot` 路径说明**：
  - 注释掉 `unixnu.local.toml` 中的 `fd` 字段，确保 `uefi = "../uefi-houji"` 指向 `Kizashi3/uefi-houji@2f660c5` 检出；
  - `scripts/prepare-unixnu-workspace.py` 会将 `patches/uefi/` 下全部 3 份补丁按顺序打入 `UniXNU/drivers/DarwinBoot`（`DarwinBoot@59fcf5d`，路径 `DarwinBootPkg/Driver/DarwinBoot.inf`），使源码树与实测 `darwinboot-mpss92` 保持逐字节一致；
  - 注意 `Kizashi3/uefi-houji@2f660c5` 中的 `Platforms/Xiaomi/houjiPkg/houji.dsc` / `Include/DXE.inc` 默认引用的是该仓库内置的 `UniXNUPkg/Driver/DarwinBoot/DarwinBoot.inf`（较早快照，不含 `arm64e` 与 `mpss-page=` 补丁）；若从 `uefi-houji` 完整重编 `SILICIUM_UEFI-arm64e.fd`，请将构建目标切到打完 `patches/uefi/*.patch` 后的 `DarwinBootPkg/Driver/DarwinBoot.inf`（EDK II `AARCH64 / RELEASE`），或单独编译 `DarwinBoot.efi` 替换基础 FD 内的驱动。
- **`BootShim` 编译参数**（源码位于 `Kizashi3/uefi-houji@2f660c5` `BootShim/BootShim.S`，由 `UniXNU/scripts/unixnu/bootimg.py` 自动执行）：
  ```bash
  clang --target=aarch64-none-elf -c \
    -DFD_BASE=0xA2D00000 \
    -DFD_SIZE=0x00300000 \
    -DREQUIRES_KERNEL_HEADER=1 \
    BootShim/BootShim.S -o shim.o
  llvm-objcopy -O binary shim.o bootshim.bin
  ```
  > 实机日用镜像中的静默 `bootshim.bin`（`ad33596a…`）相比上述源码原编产物（`140fdb81…`），仅将 `_FillFrame`（`0x124`）与 `_Delay`（`0x148`）改为 `ret`（`c0 03 5f d6`），仅用于去除早期红屏闪烁，不影响任何启动逻辑。
- **重建 `SILICIUM_UEFI.fd` 时的 Vendor DXE 派发策略与已知临时规避说明**：
  - **DXE 派发顺序与 29 个高通 vendor 驱动审计结论**：保持公开的 9 条 EDK II 核心 `Include/APRIORI.inc`（`144 B`）；将高通 vendor 驱动（`EnvDxeEnhanced` 至 `ButtonsDxe`，不含本身无 DEPEX 的 `ShmBridgeDxeLA` / `ScmDxeCompat` / `TzDxeLA`）的 `DXE_DEPEX` 设为 `TRUE`（`06 08`），并严格保持 `Include/DXE.inc` 的 FV FFS 线性顺序（可消除 `DALModEnv.c+115` 断言）。实测可用的 `b0b17257…` FD 中不包含 `SPMI` / `PmicDxe` / `RscDxe` / `RscRtDxe`；全部 29 个高通 vendor 驱动中 **27 个与官方 `OS3/OS4` 原厂逐字节一致**，仅有 `ClockDxe`（1 处 4 字节）与 `UFSDxe`（3 处共 16 字节）存在以下已知改动。
  - **`ClockDxe` 卡在 `Clock_InitCESTA` 的定位与临时规避（1 处 4 字节）**：在 `houji` 上重建 UEFI 时，因 `SPMI` 与 `PmicDxe` 在 `DXE.inc` 中由于 `0x0C775008` external abort 仍处于禁用状态，直接放入官方 `OS3.0.307.0.WNCCNXM` 原厂 `ClockDxe.efi`（`229,376 B`，SHA-256 `f498e08bf978b36af750a3958c83b788d39f786069d31d6483d4df66d4ce69ba`）会在 `Loading driver ... ClockDxe` 后静默卡死——具体停在 `Clock_InitCESTA()`（`0xA6F4`）逐条 rail 循环调用 `0xA668` 处。调试阶段可先将原厂 `ClockDxe.efi` 文件偏移 `0xA810`（`RVA 0xA810`）的 4 字节由 `96 ff ff 97`（`bl 0xa668`）替换为 `e0 03 1f 2a`（`mov w0, wzr`，替换后整文件 PE SHA-256 为 `e92f2fecf8a6fdd28eea4f73c13b309c5e1a1a50fa6f70510fbcf2ff9f45367c`），跳过 `0xA668` 以定位确认已越过 `ClockDxe`（放行后续 `ICBDxe → DALTLMM → I2C`）。
  - **`UFSDxe` 在 `fastboot boot` 下的已知问题与 3 处改动（共 16 字节）**：
    - **依赖边界**：**纯 `fastboot boot` 内存引导路径不强依赖 `UFSDxe`**（`HOUJIXNU` FAT32 卷由 `HoujiInitrdDxe` 直接从内存 `0xa8000000` 挂出，内核启动后由 `NativeUfs` 重新接管初始化 UFS）；但 **SharkyBoot 独立双系统冷启（方式 3）需要 `UFSDxe`** 以读取真实 UFS 上的 `sda35`（`unixnu_esp`）。
    - **逐比特对照**（官方 `OS3/OS4` 原厂 `UFSDxe.efi` `151,552 B` SHA-256 `80a0b88654b2c962c95031723d08c9e2c2d90b86807636e3e0118f43ed2fc4a1` ↔ 实测版 `da42c0f63f32828d8f45c2aa2efec1d6856ad67646875e98438f26ba4d86ebe1`）：
      1. `0x0b008..0x0b00f`（8 B，`ufs_open()` 首次打开 `W-LUN 0xD0`）：原厂 `91 06 00 94; 80 fd ff 35`（先发 `TEST UNIT READY`）→ `21 00 80 52; db 06 00 94`（改为先发 `START STOP UNIT (0x1B, ACTIVE=1)`）。原因：经过 `fastboot boot` 移交前，ABL `ExitBootServices` / `UFSSuspend` 会将 UFS 置入 Sleep/PowerDown 休眠态，随后自建 UEFI 未经断电复位直接先发 `TEST UNIT READY` 会稳定返回 `Sense 02 / ASC 04/02 (LOGICAL UNIT NOT READY, INITIALIZING COMMAND REQUIRED)`、`ufs_error_log: 28b` 并触发 `ASSERT UFS.c +2544`；改为对 `0xD0` 先发 `START STOP UNIT (ACTIVE)` 唤醒即可恢复正常（Sense 解析器 `0x0be30` 保持原厂未改）。
      2. `0x13670`（4 B，`GPTListenerAllocMem()` / `GPTListener.c +163`）与 `0x141b0`（4 B，`RPMBListenerAllocMem()` / `RpmbListener.c +160`）：原厂 `80 01 f8 b6`（`tbz x0, #0x3f, +0x30`）→ `14 00 00 14`（`b +0x50`）。在 `ShmBridgeDxeLA` 未成功注册 `gEfiShmBridgeProtocolGuid`（`9C1EB71F-DD6C-4ED5-9F6A-5CC0CA789F16`）时跳过 TZ Listener 缓冲分配的 `ASSERT_EFI_ERROR` 直接返回 `EFI_SUCCESS`。

> [!WARNING]
> **上述 `ClockDxe.efi`（`0xA810`）与 `UFSDxe.efi`（`0x13670` / `0x141b0`）改动均不是根因修复**。`ClockDxe` `0xA810` 跳过了 CESTA 逐条 rail 配置（本质上依赖 PMIC / RSC），仅作为“在 `houji` 上重建 UEFI 时先定位确认越过 `ClockDxe`，再回头补齐 PMIC / RSC”的已知临时规避手段，彻底根治路径是先解决 `0x0C775008` SPMI arbiter 访问异常并正常拉起 `SPMI` / `PmicDxe` / RSC 协议栈；`UFSDxe` `0x13670` / `0x141b0` 同理，若 `ShmBridgeDxeLA` 成功拉起并注册 `9C1EB71F-…` 协议，这两处 4 字节也可彻底移除。

### 方式 3：SharkyBoot 独立双系统冷启（进阶，需提前备份原厂分区）

> [!CAUTION]
> 独立双系统涉及 `sda35`（`unixnu_esp`）与原厂 `boot_a` 分区。操作前**务必在 TWRP 中完整备份原厂 `boot_a`、`boot_b`、`init_boot_a`、`vendor_boot_a` 及 `misc` 分区**并拷贝至电脑保存！

1. **创建独立 ESP 分区**：在设备预留空间创建 `512 MiB` FAT32 分区（`sda35`，分区名 `unixnu_esp`），将构建产出的 `kernel.macho`、ADT、TrustCache、`data.dbr`、`gpuaddon` 与 `unixnu.toml` 放置于 `/EFI/UniXNU/`。
2. **静默化 UEFI 固件卷**（去除启动画面色块与串口文字涂屏）：
   ```bash
   python3 uefi/sharkyboot/patch_silent_uefi.py \
     .cache/firmware/uefi/SILICIUM_UEFI-arm64e.fd \
     /tmp/SILICIUM_UEFI-arm64e-silent.fd
   ```
3. **封装保留 AVB 结构的双系统 `boot_a` 镜像**：
   - 使用 `uefi/sharkyboot/patch_dualboot_img.py` 将 96 MiB 原厂 HyperOS `boot.img`、`BootShim.Dualboot.bin` 与 `/tmp/SILICIUM_UEFI-arm64e-silent.fd` 合成 `houji-dualboot-boot_a.img`。
   - 先使用 `fastboot boot houji-dualboot-boot_a.img` **纯内存测试**四项冷启菜单（**iOS 18.6.2** / **HyperOS** / **TWRP Recovery** / **Fastboot**）均可正常切换，确认无误后再按需刷入 `boot_a`。
4. **与 `fastboot boot` 共存机制**：`SharkyBootDxe.c` 内置 `HOUJIXNU` RAM-disk 探测，当电脑端执行 `fastboot boot <新镜像>` 时会自动放行进入新镜像而不拦截。

---

## 四、验收与常见故障排查

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| `fastboot boot` 传输成功但在 `Booting` 阶段被 ABL 拒（如 `LoadImageAndAuthVB2` 报 `Invalid Parameter` / 提示 `os_version` 为零） | 设备 `vbmeta` 未关闭验证（verity/verification），或当前底包 ABL 严格校验 `boot.img` 头 `os_version` 字段 | 实机成功镜像为标准 v0（`os_version=0x00000000`，无 `AVBf` 页脚），需确认已解锁且关闭 `vbmeta` 验证；若仍报 `os_version` 为零，可在 `mkbootimg` 中测试显式补填 `--os_version` / `--os_patch_level` 对齐当前安卓底包 |
| `fastboot boot` 传输成功但黑屏/立刻重启进澎湃 | `houji.dtb` 缺失或未合并 DTBO；或 `ramdisk_offset` 与 UEFI FD / `ramoops` 物理区间重叠 | 使用 `extract-houji-firmware.py` 重新生成合并版 `.cache/firmware/uefi/houji.dtb`，并核对 `board.toml` `[bootimg.image]` 未被改动 |
| 自编 `SILICIUM_UEFI.fd` 停在 `Loading driver ... ClockDxe` 且其后无输出（或触发 `DALModEnv.c+115` 断言） | `SPMI`/`PmicDxe` 禁用状态下原厂 `ClockDxe.efi` 卡在 `Clock_InitCESTA()` 逐条 rail 调用（`0xA668`）；或高通 vendor 驱动 DEPEX / FFS 顺序偏离 `DXE.inc` | 保持 9 条 `APRIORI` + 高通 vendor 驱动 `TRUE`（`06 08`）DEPEX + 严格 `DXE.inc` 顺序；定位阶段可先按「方式 2」中 `ClockDxe.efi` `0xA810` 的 4 字节临时规避确认越过 `ClockDxe`（**它不是根因修复**），根治需解决 `0x0C775008` SPMI arbiter 异常并补齐 PMIC / RSC 栈 |
| 自编 `SILICIUM_UEFI.fd` 在 `UFSDxe` 报 `Sense 02 / 04 02` + `ufs_error_log: 28b` + `ASSERT UFS.c +2544`，或报 `ASSERT RpmbListener.c +160` / `GPTListener.c +163` | `fastboot boot` 移交前 ABL `UFSSuspend` 使 UFS 处于休眠态，原厂 `UFSDxe` 先发 `TEST UNIT READY` 触发 `04/02`；或 `ShmBridgeDxeLA` 未注册 `9C1EB71F-…` 协议 | 纯 `fastboot boot` 内存引导路径可不依赖 `UFSDxe`；需要启用 `UFSDxe` 时参照「方式 2」中 `0x0b008..0x0b00f`（先发 `START STOP UNIT ACTIVE`）与 `0x13670`/`0x141b0` 说明（后两处非根因修复，根治需拉起 `ShmBridgeDxeLA`） |
| UEFI 菜单卡住或报 `HOUJIXNU` 卷校验失败 | 手动修改了 `payload.img` 内容但未重新锁定 FAT32 整卷 CRC32 | 运行 `scripts/fix-houji-payload-crc.py` 修正至 `0x0525501f`（通过 `scripts/package.sh` 打包会自动完成） |
| `patch_dualboot_img.py` 报 `Expected 96 MiB stock boot.img` | 输入的不是从设备完整提取的 96 MiB（`0x6000000`）原厂 `boot_a` 镜像（含尾部 `AVB0`+`AVBf`） | 在 TWRP 中通过 `dd if=/dev/block/by-name/boot_a` 提取完整 96 MiB 原厂镜像 |
| 早期内核尚未起 USB 就崩溃，看不到日志 | 早期日志保存在物理内存 `0xA7000000`（4 MiB `ramoops`）与 `sda34` 尾部 32 MiB 持久日志环 | 重启进入 TWRP 后查看 `/sys/fs/pstore/` 或读取 `sda34` 尾部 32 MiB 日志环定位 panic 调用栈 |
