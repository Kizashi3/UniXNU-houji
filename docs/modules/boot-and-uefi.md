# 引导链与双系统 UEFI 架构

## 一、DarwinBoot UEFI 适配（`patches/uefi/`）

Xiaomi 14（SM8650）采用 64 位 `arm64e` UEFI 引导链加载 XNU 内核、ADT、TrustCache、Data Ramdisk 与 `NGPUADD2` 用户态插件包：

- **`darwinboot-houji-arm64e.patch`**：适配 SM8650 `arm64e` 入口、`HoujiWifiBindAdt()` PCIe/MAC 信息注入及 `HOUJIXNU` 卷引导。
- **`darwinboot-houji-mpss-low.patch`**：在低物理地址空间为 SM8650 调制解调器（MPSS）预留内存窗口（`mpss-page=`），满足基带引导与 RMTFS/TFTP 内存约束。
- **`scripts/make-houji-ios18-bootimg.py` + `scripts/fix-houji-payload-crc.py`**：封装 178 MiB 启动镜像并写入 3 项标准 UEFI 菜单（`iOS 18.6.2` / `Reboot` / `Shutdown`）及合规校验和。

## 二、两种引导形态

### 1. Fastboot 纯内存引导（无损开发模式）

通过 `fastboot boot <boot.img>` 直接在内存中启动 iOS 18.6.2，不改写原厂 `boot_a` 分区。可搭配 `houji-bcb=recovery` 实现关机/重启自动返回 TWRP，便于自动化回归测试与内核调试。

### 2. SharkyBoot 独立双系统冷启（`uefi/sharkyboot/`）

为实现脱离数据线的日常独立启动，仓库包含完整的 SharkyBoot 双系统 UEFI 组件：

- **`uefi/sharkyboot/SharkyBootDxe.c`**：原生 1.5× Retina 启动菜单 DXE 驱动，通过音量键选择、电源键确认，支持四项冷启目标：**iOS 18.6.2**、**HyperOS（原厂系统）**、**TWRP Recovery** 与 **Fastboot**；同时内置 `HOUJIXNU` RAM-disk 探测保护，插线执行 `fastboot boot` 时可自动放行。
- **`uefi/sharkyboot/patch_silent_uefi.py` & `patch_dualboot_img.py`**：消除早期调试背景色块与冗余串口输出，并将独立 ESP 分区（`sda35` / `unixnu_esp`，512 MiB FAT32）中的 `/EFI/UniXNU/` 负载与原厂 `boot_a` 安全合并。
