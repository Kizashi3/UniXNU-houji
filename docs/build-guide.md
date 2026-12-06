# 从零构建 Xiaomi 14 (`houji`) iOS 16 移植包完整指南

本文档面向希望基于 `UniXNU-houji` 仓库**完全自主复现** Xiaomi 14（SM8650）iOS 16.7.16（Build 20H392）移植包的开发者，详细说明：

1. 本仓库提供什么、构建者必须自行准备哪些专有输入；
2. 内核、用户态 GPU Addon、APFS 系统根卷与 `225 GiB` 可写 Data 种子的完整构建链路；
3. CI 后的内核二进制修补、WCN7850 固件段嵌入、TrustCache 合并、FAT Payload 打包与宿主机门禁校验；
4. 纯内存 `fastboot boot` 启动、`SHNGROOT` 存储布局说明以及安全回滚纪律。

> **合规提醒**：按 UniXNU 规范，本仓库**绝不分发** Apple IPSW、kernelcache、系统根卷、Data 种子、Qualcomm 固件或可直接刷入的 `boot.img`。所有专有文件必须由构建者从 Apple 官方 CDN 与自持 Xiaomi 14 原厂系统包中提取，置于本地 Git 忽略目录 `.cache/firmware/` 中并经 SHA-256 校验后参与构建。详见 [合规与分发规范](compliance-and-redistribution.md)。

---

## 快捷方式：Fork + GitHub Actions 一键出包（推荐）

参照 [UniXNU 设备打包脚本规范](https://unixnu.com/zh/porting/packaging)，你无需手动提取原厂固件或拼接多个构建产物，只需通过个人 Fork 运行 **`.github/workflows/package.yml`** 即可一次性拿到本机专属的 `boot.img`、`payload.img`、`kernel.macho` 与 `package.manifest.json`：

1. **Fork 本仓库**至你的个人 GitHub 账号；
2. 在 Fork 仓库的 **Settings → Secrets and variables → Actions** 中添加 Secret：
   - `UNIXNU_UNIQUE_CHIP_ID`：8 位十六进制设备平台种子（必填，仅编入你自己的镜像 ADT，切勿提交到任何仓库）；
3. 在 **Actions → `package`** 中点击 **Run workflow**（默认构建 `os=16`，UEFI 源码仓默认拉取纯源码 [`Kizashi3/uefi-houji`](https://github.com/Kizashi3/uefi-houji)）；
4. 工作流将并行执行：
   - `preflight-firmware`：按 `board.toml` `[firmware.image]` 与 `[firmware.linux_firmware]` 并发分段拉取官方小米线刷包与 `linux-firmware`，现场解出 `uefi.img`、`houji.dtb`、Adreno 750 GPU 固件与 WCN7850 Wi-Fi 固件，并立即删除原线刷包；
   - `uefi`：检出纯源码 `Kizashi3/uefi-houji`，由 `scripts/import-houji-uefi.py` 现场生成高通 DXE `.inf` 包装与 `GpuZapAssets.h`，编译 `BootShim.bin`、`SILICIUM_UEFI.fd`、`DarwinBoot.efi` 与 `BOOTAA64.EFI`；
   - `kernel`：复用 `houji-kernel.yml` 构建完整 XNU 内核；
   - `userland`：复用 `houji-m2v-userland.yml` 构建 120 Hz Metal→Vulkan 图形栈与 `NGPUADD2`；
   - `pack`：执行 `scripts/package.sh`（`deps → preflight → patches → build → pack → verify`），校验内核命令行 `< 1000 B`、`boot.img <= boot_partition_bytes` 与 `package.manifest.json` 完整性；
5. 下载有效期 1 天的私有产物 `images-16`，随即运行 `gh run delete <run-id>` 删除该次运行记录。

> 本地离线预检：`scripts/package.sh --check` 可在不启动构建的情况下校验 `board.toml`、配置选择与补丁顺序。
> 首次刷机前仍需先通过 `merged-root.yml` 与 `data-seed-225g.yml` 完成一次性 `userdata` 写入（详见下文阶段 4）。

---

## 总体构建流水线

```text
[用户自备外部输入（不入库）]
  ├─ Apple 官方 20H392 IPSW (iPhone10,3 / iOS 16.7.16)
  ├─ Xiaomi 14 原厂 HyperOS GPU/Wi-Fi 固件 -> .cache/firmware/{gpu,wifi}/
  ├─ Mu-Silicium houji UEFI 基础启动镜像 + 原厂 houji.dtb + ADT
  └─ 本机唯一平台种子 UNIXNU_UNIQUE_CHIP_ID（仅本机有效，严禁入库）
          │
          ├───► 阶段 2: XNU 内核与板级驱动构建 (macOS / houji-kernel.yml)
          │       └─► 输出: kernel.macho (预链接 20H392 + 57 补丁 + Adreno750/HID/UFS/Wi-Fi/温控)
          │
          ├───► 阶段 3: 用户态图形栈与 AppOS 构建 (macOS / houji-m2v-userland.yml)
          │       └─► 输出: houji-m2v2303.gpuaddon (NGPUADD2) + cdhashes.json + cryptex-app.trustcache
          │
          ├───► 阶段 4: 持久化 UFS 存储介质准备 (macOS / merged-root.yml + data-seed-225g.yml)
          │       ├─► win[0]: 合并 OS + SystemOS + AppOS + 32 预置应用的只读 APFS 系统根卷
          │       └─► win[1]: 225 GiB 稀疏可写 APFS Data 种子 (owner-data-225g.hjsprs.gz)
          │
          └───► 阶段 5: 宿主机组装与上机前门禁 (scripts/package-houji-m2v-image.py)
                  ├─► [1] 内核符号与字符串完整性核验
                  ├─► [2] 2 处 APFS 预链接兼容补丁
                  ├─► [3] 符号化 8 核 ARM64 SMP 复位绕过桩
                  ├─► [4] 符号化原厂边沿手势钩子 (_houji_native_edge_hook)
                  ├─► [5] 嵌入本地 WCN7850 固件包 (__WIFI_FW Mach-O 段)
                  ├─► [6] 校验 NGPUADD2、合并 TrustCache、重写 < 1024 B unixnu.toml
                  ├─► [7] GF(2) FAT 卷序列号 CRC32 求解 + verify-boot-image.py 门禁
                  └─► 最终产物: 本地 boot-houji-<tag>.img（仅限本机 fastboot boot，严禁二次分发）
```

---

## 阶段 0：宿主机环境与工具链准备

### 硬件与设备前置条件

- **目标设备**：已解锁 Bootloader 的 **Xiaomi 14（`houji`，SM8650，12 GiB RAM / 256 GiB UFS）**，具备可正常进入的 `fastboot` 与 **TWRP Recovery**（用于抓取持久化内核日志与备份还原）。
- **数据备份**：动手前务必完整备份手机中的个人数据、原厂 `boot` / `vendor_boot` 镜像及 GPT 分区表信息。

### 主机软件依赖

- **本地源码准备与镜像打包主机（Linux / Windows / macOS 均可）**：
  - Python `3.11+`
  - Python 依赖：`pip install capstone keystone-engine pyfatfs`
  - Android Platform Tools（`adb`、`fastboot`）
  - `git`、`curl`、`gcc`/`clang`（用于运行宿主机 C/C++ 单元测试）
- **XNU 内核、用户态与 APFS 卷构建环境（需要 macOS 或使用个人 Fork 的 GitHub Actions）**：
  - macOS（CI 使用 `macos-26` + Xcode `26.6` 构建内核与用户态；`macos-15` 用于 `hdiutil` APFS 合并与 Data 种子制作）
  - Rust `1.98.0`（含 `rust-src` 组件，用于编译 `metal2vulkan` 桥接库）
  - Homebrew 工具：`llvm`、`lld`、`cmake`、`ninja`、`unifdef`、`dtc`、`mtools`、`meson`、`pkg-config`

### 克隆仓库并创建本地覆盖配置

```bash
git clone https://github.com/UniXNU/UniXNU.git ../UniXNU
git clone https://github.com/Kizashi3/UniXNU-houji.git UniXNU-houji
cd UniXNU-houji
cp local.toml.example local.toml   # local.toml 已被 .gitignore 忽略，按本机路径填写
```

---

## 阶段 1：准备专有外部输入（`.cache/firmware/`）

所有外部专有文件均登记在根目录的 [proprietary-files.txt](../proprietary-files.txt) 中，必须放置于被 Git 忽略的 `.cache/firmware/` 目录下。

### 1.1 提取 Xiaomi 14 Adreno 750 GPU 固件（4 个文件）

从自持 Xiaomi 14 原厂 HyperOS 刷机包的 `vendor` / `odm` 分区，以及上游 `linux-firmware` 提取以下 4 个文件并放入 `.cache/firmware/gpu/`：

| 文件路径（相对 `.cache/firmware/`） | 大小 | 必需 SHA-256 | 来源 |
| --- | --- | --- | --- |
| `gpu/gmu_gen70900.bin` | `78,588 B` | `9685f62c42543befcaee68d25355e16bf55cdb0d573bddcc9f6633f59eec3f72` | Xiaomi 14 `/vendor/firmware/gmu_gen70900.bin` |
| `gpu/gen70900_sqe.fw` | `85,364 B` | `f756bafe5f69a87161c7c53385386374a791861a574c244e845baba677993842` | `linux-firmware` `qcom/gen70900_sqe.fw` |
| `gpu/gen70900_aqe.fw` | `33,176 B` | `25237c161d727b8ea92b4beb837a31651b44ea78bfc34d95672af8f346a45825` | Xiaomi 14 `/vendor/firmware/gen70900_aqe.fw` |
| `gpu/gen70900_zap.mbn` | `12,088 B` | `ab6035deaf3df20b52f1fc0b27b10f2ad392398e2eb802b68746d5511981931e` | Xiaomi 14 `/odm/firmware/gen70900_zap.mbn`（小米签名） |

若使用个人 Fork 的 GitHub Actions 构建内核，请将上述 4 个文件打包后写入仓库私密 Secret `HOUJI_GPU_FIRMWARE_TAR_B64`（严禁提交到仓库或公开 Release）：

```bash
tar -czf - -C .cache/firmware/gpu gmu_gen70900.bin gen70900_sqe.fw gen70900_aqe.fw gen70900_zap.mbn | base64 -w0
```

### 1.2 提取并本地打包 WCN7850 原生 Wi-Fi 固件（4 个文件）

从 Xiaomi 14 原厂 `/vendor/firmware_mnt/image/kiwi/` 提取以下 4 个文件放入 `.cache/firmware/wifi/`：

| 文件名 | 必需 SHA-256 |
| --- | --- |
| `amss20.bin` | `4db7b0e1aa7e4ec071708359c9d0db8d3d7872390cd8e88ffa0bbb30d560bcc8` |
| `regdb_xiaomi.bin` | `237fc60976e5eb383ef0832e67d530d8b032e08e974fbe88a35f25c8c5784210` |
| `bd_n3.elf` | `866c520d8f3546af587801e2f98e9280c9eeea55fd0d8be9aca76b4790d6f0c7` |
| `phy_ucode20.elf` | `97c6accd597026a116a36ed2a167a1d229bd00d62653bbe381c2ec814cbbe3a7` |

在本地生成 `GWFWPK1` 容器（输出位于 `.cache/firmware/wifi-pack/`，绝不提交）：

```bash
python3 scripts/make-houji-wifi-runtime-pack.py \
  .cache/firmware/wifi \
  .cache/firmware/wifi-pack
# 产物：.cache/firmware/wifi-pack/houji-wcn7850.gwfw
```

### 1.3 Apple iOS 16.7.16（Build 20H392）Restore IPSW 成员

目标恢复镜像为 `iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw`（已在 `board.toml` 与 `targets/iphone16.json` 中固定 Apple 官方 CDN URL 及 `kernelcache.release.iphone10b` 哈希）。本地如需按需提取成员，可使用流式 HTTP Range 脚本（无需完整下载或二次分发）：

```bash
python3 scripts/fetch-ipsw-members.py \
  --out-dir .cache/firmware/ipsw/20H392 \
  --member "kernelcache.release.iphone10b=2d6a13d040aaf87cec09bb6906d43e9bd8cea951e43d1aa1cd62707dfdc5aaec" \
  --member "087-86715-047.dmg=391f2df322c3172b021b2874f6da5c3e78b70b3df8f502e1a4af2b1d715c4608"
```

### 1.4 UEFI 固件、DarwinBoot WCN7850 交接、完整 ADT 与 TrustCache

1. **接入 Xiaomi 14 WCN7850 UEFI 交接与构建 DarwinBoot / UEFI**：
   - 将本仓库的 `HoujiWifiBindAdt()` 交接钩子写入 `UniXNU/drivers/DarwinBoot/DarwinBoot.c`：

   ```bash
   python3 scripts/stage-houji-darwinboot.py ../UniXNU/drivers/DarwinBoot
   ```

   - 按 [uefi/houji-wifi-handoff/README.md](../uefi/houji-wifi-handoff/README.md) 与 [houji-wcn7850-board.json](../uefi/houji-wifi-handoff/houji-wcn7850-board.json) 在 Mu-Silicium `Platforms/Xiaomi/houjiPkg` 中接入 10 路 SM8650 供电（含 `ldok6` `vdd-wlan-ant-share`）与 `F5B737F6-3B39-438D-84C0-17CB11070003` v5 协议，编译产出 `SILICIUM_UEFI.fd`（`0x300000 B`）、352 B `BootShim.bin`、`BOOTAA64.EFI` 与 `DarwinBoot.efi`。
   - 可选：通过 `./scripts/apply-uefi-log-qr.sh ../UniXNU` 应用 UEFI FAT 日志与二维码标记补丁，或使用 `scripts/patch-uefi-darwinboot.py` / `scripts/repack-uefi-kernel.py` 局部更新 UEFI 固件卷。

2. **从 Apple 20H392 IPSW 提取 D22AP DeviceTree 与官方 TrustCaches**（本地 `.cache/firmware/ipsw/20H392/`）：

   ```bash
   python3 scripts/fetch-ipsw-members.py \
     --out-dir .cache/firmware/ipsw/20H392 \
     --member "Firmware/all_flash/DeviceTree.d22ap.im4p" \
     --member "Firmware/087-86698-044.dmg.trustcache" \
     --member "Firmware/087-86593-047.dmg.trustcache" \
     --member "Firmware/087-86715-047.dmg.trustcache"
   ```

3. **生成完整 `p3w-4` 生产级 ADT（含 D22AP `/product`、8 核、WCN7850、GpuAddon 与 `ramoops`）**：

   ```bash
   UNIXNU_UNIQUE_CHIP_ID=<你的8位十六进制平台种子> \
   python3 scripts/make-houji-adt.py \
     --mode full \
     --apple-devicetree .cache/firmware/ipsw/20H392/DeviceTree.d22ap.im4p \
     --dram-size 0x200000000 \
     --cpu-count 8 \
     --panic-base 0xA7000000 \
     --panic-size 0x400000 \
     --output .cache/firmware/houji.adt
   ```

> 平台唯一种子 `UNIXNU_UNIQUE_CHIP_ID`（8 位十六进制）仅在构建者本地或个人 Fork 的私密 Secret 中提供，**绝不写入任何仓库文件**。

---

## 阶段 2：构建 XNU 内核与板级驱动

### 方式 A：通过个人 Fork 的 GitHub Actions（推荐）

1. Fork 本仓库并在仓库 Settings → Secrets 中配置 `HOUJI_GPU_FIRMWARE_TAR_B64`。
2. 在 Actions 中手动触发 **`houji XNU kernel`**（`.github/workflows/houji-kernel.yml`）。
3. 工作流自动完成以下动作：
   - 检出固定版本的 `UniXNU/UniXNU` 及 Apple OSS 源码（`unixnu.lock`，`xnu-10063.141.1` / `d8b80295`）；
   - 应用 `patches/xnu/*.patch`（全部 57 个内核补丁，含 SweetDisplay 120 Hz、WCN7850 原生 Wi-Fi、储存容量上报、NECP ABI 等）；
   - 应用 `patches/native-aes-2212.patch` 与 `ci-hooks/sitecustomize.py`；
   - 应用 `patches/prelink-ios16-libm-literal.patch` 并校验 20H392 原始 kernelcache 与 AMFI 初始化地址 `0xfffffff005703c54`；
   - 叠加编译 `NativeUfs`（含 ADSP PMIC GLINK 只读电池栈）、`NativeRamBlock`（含 `GpuAddon` 载体）、`HoujiFramebuffer`、`HoujiHID`（含原生触控、边沿手势、PMIC 按键、面板电源/现代背光与 34 通道热传感器）以及 `libHoujiGpu.a`（Adreno 750 GMU/SMMU + `HoujiDvfs` + `HoujiThermalProbe`）；
   - 将 `kernel.macho`、`kernel.macho.sha256`、`kernel.json` 与日志作为 **7 天短生命周期工作流 Artifact** 上传（不发布到公开 Release）。
4. 下载工作流 Artifact 后，按 UniXNU 建议及时清理已完成的私有运行记录。

### 方式 B：在本地 Linux 预检 + 本地 macOS 构建

在 Ubuntu/Linux 主机上可先执行离线源码树与静态一致性预检：

```bash
UNIXNU_ROOT=../UniXNU HOUJI_MU_ROOT=../Mu-Silicium ./scripts/prepare-houji-xnu.sh
```

在配备 Xcode 的 macOS 主机上，确保 `.cache/firmware/gpu/` 齐备（或设置 `UNIXNU_GPU_FIRMWARE_DIR`），参照 `.github/workflows/houji-kernel.yml` 的步骤顺序应用补丁并执行 `./unixnu build kernel -D .`。

---

## 阶段 3：构建用户态图形 Addon 与 `Cryptex1,AppOS`

在个人 Fork 的 Actions 中手动触发 **`houji m2v 120Hz userland (iOS 16 arm64)`**（`.github/workflows/houji-m2v-userland.yml`）：

1. 直接从 Apple 官方 20H392 CDN 提取 `Cryptex1,SystemOS`（获取 iOS 16 SDK/dyld 符号引用）与 `Cryptex1,AppOS`（提取未封装 APFS 镜像及官方 `AppTrustCache`）；
2. 以 `arm64-apple-ios16.7` 为目标交叉编译：
   - Mesa **Turnip Darwin**（`libvulkan_freedreno.dylib`，含 iOS 16 arm64 与 Adreno 750 补丁集）
   - **AdrenoMetal** 与 **UniXNU/metal2vulkan** 桥接库（应用 `patches/m2v-phase2/*.patch` 2 个 Phase 2 渲染/同步优化补丁，并执行 226 项 `metal2vulkan-runtime` 宿主机功能单测）
3. 打包生成独立的 **`houji-m2v2303.gpuaddon`**（`NGPUADD2` 容器，所有条目严格隔离于 `addons-m2v/` 路径下，附带 `cryptex-app.apfs`）、`cdhashes.json` 与 `cryptex-app.trustcache`，仅上传为短生命周期工作流 Artifact。

---

## 阶段 4：构建 APFS 系统根卷与 `225 GiB` 可写 Data 种子

Xiaomi 14 `houji` 在 `userdata` 分区尾部的 `SHNGROOT` 保留区内划分两个固定窗口：

- **`win[0]`（只读系统根卷，容量上限 `10,527,662,080 B`）**：通过手动触发 `.github/workflows/merged-root.yml` 在 `macos-15` 上直接从 Apple 官方 20H392 CDN 流式拉取 OS + `Cryptex1,SystemOS` + `Cryptex1,AppOS`，合并构建单一 APFS 系统根容器（包含全部 32 个 Apple 预置系统应用）。下载 Artifact 后合并 `part-*` 分片得到 `merged-root.raw`。
- **`win[1]`（`225 GiB` 可写持久 Data 卷）**：通过手动触发 `.github/workflows/data-seed-225g.yml` 调用 `scripts/make-data-seed-225g.py`，基于 Apple 20H392 OS 模板构建并经 `fsck_apfs` 往返校验生成 `owner-data-225g.hjsprs.gz`（稀疏还原格式）与 `seed-225g.json`。

> **重要说明**：
> - 持久化 Data 卷绑定的是首次初始化生成的 APFS 卷身份与内容，而非仅凭 UUID 可重新合成。请在本机妥善备份原始 Data 种子；Actions 产物仅保留 3 天，不能当作长期备份。
> - 仅在首次部署或有意重做持久化介质时，才在 TWRP 环境下按 `SHNGROOT` 几何偏移写入 `win[0]` / `win[1]`；日常内核、显示、GPU、温控与 Wi-Fi 迭代**完全无需触碰 UFS 分区**。

### 生成 `SHNGROOT` 4 KiB 头部并规划 TWRP 写入

将合并得到的 `merged-root.raw` 与稀疏种子 `owner-data-225g.hjsprs.gz` 交给 [scripts/deploy-shngroot-userdata.py](../scripts/deploy-shngroot-userdata.py)，自动计算精确偏移（`OS` 位于 `1 MiB`，`Data` 位于 `align4k(1 MiB + len(OS))`）、校验 `RootLayout.h` 全部约束并生成 `shngroot-header.bin` 与 TWRP 写入命令：

```bash
python3 scripts/deploy-shngroot-userdata.py plan-twrp \
  --os-image .cache/artifacts/merged-root/merged-root.raw \
  --data-hjsprs .cache/artifacts/data-seed/owner-data-225g.hjsprs.gz \
  --out-dir out/shngroot-plan
```

在 TWRP 中按生成的 `shngroot-plan.json` 顺序写入 `win[0]`（`merged-root.raw`）、通过 [scripts/restore-hjsprs-data.py](../scripts/restore-hjsprs-data.py) 直接稀疏展开写入 `win[1]`（无需在宿主机生成 225 GiB 实文件），最后写入 4096 字节的 `shngroot-header.bin` 到 `userdata` 偏移 `0`。


---

## 阶段 5：组装纯内存启动镜像与宿主机门禁

本仓库同时提供**从零组装完整启动镜像**（无需任何预建基础镜像）与**基于已有基础镜像快速迭代**两种方式：

### 方式 A：从零构建 TrustCache、FAT Payload 与完整 Android 启动镜像

1. **从零合并 `kernel.macho.trustcache`**（Apple Static + SystemOS + AppOS + 用户态 GPU CDHashes）：

```bash
python3 scripts/build-houji-trustcache.py \
  --module .cache/firmware/ipsw/20H392/087-86698-044.dmg.trustcache \
  --module .cache/firmware/ipsw/20H392/087-86593-047.dmg.trustcache \
  --module .cache/artifacts/userland/cryptex-app.trustcache \
  --cdhashes-json .cache/artifacts/userland/cdhashes.json \
  --out out/kernel.macho.trustcache
```

2. **使用已验证 `configs/unixnu.toml.template` 从零生成完整启动镜像**（自动格式化 `176 MiB` FAT32 卷、打包 Android v0 头部、GF(2) 修正 CRC32 并执行宿主机门禁）：

```bash
python3 scripts/build-houji-bootimg.py \
  --bootshim .cache/firmware/uefi/BootShim.bin \
  --uefi-fd .cache/firmware/uefi/SILICIUM_UEFI.fd \
  --dtb .cache/firmware/uefi/houji.dtb \
  --bootaa64 .cache/firmware/uefi/BOOTAA64.EFI \
  --darwinboot .cache/firmware/uefi/DarwinBoot.efi \
  --kernel out/staged/kernel-with-fw.macho \
  --adt .cache/firmware/houji.adt \
  --trustcache out/kernel.macho.trustcache \
  --gpuaddon .cache/artifacts/userland/houji-m2v2303.gpuaddon \
  --config-template configs/unixnu.toml.template \
  --payload-crc 0525501f \
  --tag custom-r1 \
  --keep-alive \
  --output out/boot-houji-custom.img
```

### 方式 B：基于本机已构建的基础 UEFI 镜像执行 7 步打包（含内核后置修补）

将阶段 2 下载的内核目录（含 `kernel.macho`）、阶段 3 下载的用户态目录（含 `houji-m2v2303.gpuaddon`、`cdhashes.json`、`cryptex-app.trustcache`），连同阶段 1 准备的本地基础 UEFI 镜像、`houji.adt` 与 `houji-wcn7850.gwfw`，传入 `scripts/package-houji-m2v-image.py`：

```bash
python3 scripts/package-houji-m2v-image.py \
  --kernel-run-dir .cache/artifacts/kernel \
  --userland-dir .cache/artifacts/userland \
  --base-image .cache/firmware/houji-uefi-base.img \
  --adt .cache/firmware/houji.adt \
  --fw-pack .cache/firmware/wifi-pack/houji-wcn7850.gwfw \
  --config-template configs/unixnu.toml.template \
  --config-template configs/unixnu.toml.template \
  --payload-crc 0525501f \
  --output-image out/boot-houji-custom.img \
  --tag custom-r1 \
  --keep-alive \
  --gpu-prime 0
```

脚本按固定 7 步顺序执行并强制通过宿主机门禁：

1. **内核符号与字符串核验**：确认 `HoujiWiFi`、`HOUJI-PMICBTN`、`HOUJI-BL: applied DCS=51`、`HOUJI-120HZ`、`HOUJI-COH`、`HOUJI-CPUF`、`HOUJI-GPU-ADDON` 及关键符号存在，且不含无关板级标识或高频 `shared_region` 调试日志。
2. **2 处 APFS 预链接兼容补丁**：修补 `apfs-fsidx` 与 `apfs-eligibility` 位点。
3. **Adreno 750 一致性确认**：采用内核原生 `ownedCoherent` + ASID 级 TLBI，无需旧版二进制 WC 补丁。
4. **8 核 ARM64 SMP 复位绕过桩**：定位 `common_start` 并在 `_LowResetVectorBase` 的 NOP 空洞注入经 Capstone 反汇编核验的二级核唤醒桩。
5. **原生边沿手势钩子**：将 `0xFFFFFFF0047479E4` 符号化跳转至 `_houji_native_edge_hook` 并在 `_houji_native_edge_resume` 恢复执行。
6. **嵌入 WCN7850 固件段**：调用 `scripts/embed-wifi-firmware-ci.py` 校验固件包 SHA-256 与内核内置摘要匹配后，追加只读 `__WIFI_FW` Mach-O 段。
7. **Payload 组装与门禁校验**：校验 `NGPUADD2` 容器严格隔离于 `addons-m2v/`、将 GPU CDHashes 与官方 `AppTrustCache` 追加至 `kernel.macho.trustcache`、重写 `EFI/UniXNU/unixnu.toml` 并断言 `boot-args < 1024 B`、调用 `scripts/fix-payload-crc.py` 求解 GF(2) FAT 卷序列号使整卷 CRC32 精确命中 UEFI 锚点，最终运行 `scripts/verify-boot-image.py` 验证通过后输出 `.img` 与 `.verify.json`。

---

## 阶段 6：纯内存引导、日志抓取与安全回滚

### 启动方式（仅纯内存 `fastboot boot`）

```bash
fastboot boot out/boot-houji-custom.img
```

- **严禁执行** `fastboot flash boot`、`fastboot erase` 或 `fastboot format`。纯内存 `fastboot boot` 不会改写手机原有 Android/HyperOS 引导分区，任意重启即可回到原厂系统或 TWRP。

### 在 TWRP 中导出持久化内核与控制台日志

内核异常或重启回到 TWRP 后，连接电脑并运行：

```bash
./scripts/twrp-export-xnu-logs.sh out/logs/custom-r1
```

脚本通过 `adb` 从持久化保留窗口提取完整启动日志（`kernel-log`、`console-log` 与 `ramoops` 头部摘要），便于离线分析与符号化。

### 宿主机验证与合规自检

提交任何修改前，请在本地运行完整自检：

```bash
# 1. UniXNU 仓库合规门禁（零二进制、零专有固件、零他板残留）
python3 scripts/verify-houji-compliance.py
python3 scripts/build-houji-trustcache.py --selftest
python3 scripts/restore-hjsprs-data.py selftest
python3 scripts/deploy-shngroot-userdata.py selftest

# 2. SM8650 温控策略与 CPU/GPU DVFS 宿主机单元测试
cc -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_thermal_host.c -o /tmp/houji_thermal_host && /tmp/houji_thermal_host
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_dvfs_host.cpp -o /tmp/houji_dvfs_host && /tmp/houji_dvfs_host
```
