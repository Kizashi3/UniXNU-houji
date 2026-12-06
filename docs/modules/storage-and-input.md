# 原生 UFS 存储、系统应用与输入设备

本文档说明 Xiaomi 14（`houji`）的原生 UFS 存储驱动、APFS 双窗口持久化介质、统一储存空间上报、原生多点触控与物理按键子系统。

---

## 一、原生 UFS 存储与 APFS 介质架构

### 1. SM8650 NativeUfs 驱动（`vendor/drivers/NativeUfs/`）

- 实现 SM8650 UFS 控制器初始化、ARM SMMU-500 翻译表接管（`SmmuTakeover.h`）、SCSI 命令队列（`RootQueue.h` / `RootCommands.h` / `TransferPoll.h`）以及 `SHNGROOT` 保留窗口解析与块设备发布（`RootLayout.h` / `RootPublication.h` / `RootWindowRead.h`）。
- 通过 `vendor/enable-nativeufs.py` 在构建阶段注入并链接至内核，同时附带 `NativeUfs/battery/` 只读 ADSP 电池遥测模块。

### 2. `NativeRamBlock` 内存块载体（`vendor/drivers/NativeRamBlock/`）

- 承载来自 UEFI Payload 的 `GpuAddon`（`NGPUADD2`）与内存盘镜像，通过 `NativeRamBlock: GpuAddon ready` 向早期初始化阶段暴露只读解包源，避免直接覆盖 UFS 中的旧基线目录。

### 3. 双窗口 APFS 卷与 32 个预置系统应用

- **`win[0]`（只读系统根卷）**：由 `.github/workflows/merged-root.yml` 将 Apple 20H392 `OS`、`Cryptex1,SystemOS` 与 `Cryptex1,AppOS` 合并为单一 APFS 根容器（不超过 `10,527,662,080 B`），并恢复全部 32 个 Apple 预置系统应用至 `/Applications`。
- **`win[1]`（`225 GiB` 可写 Data 卷）**：由 `.github/workflows/data-seed-225g.yml` 调用 `scripts/make-data-seed-225g.py` 生成并通过 Apple 原生 `fsck_apfs` 往返校验，提供系统设置、相册截图、Wi-Fi 凭证与本地数据的持久存储。
- **统一储存容量上报（`patches/xnu/zzz-houji-ios16-storage-reporting.patch`）**：修正双窗口拓扑下的 `getvolattrlist` 容量统计，使「设置 → 通用 → 关于本机」与「iPhone 储存空间」均正常打开不闪退，统一呈现 `256 GB` 标称容量与真实的可用可写空间。

---

## 二、原生触控、边沿手势与物理按键（`vendor/drivers/HoujiHID/`）

| 文件 | 职责 |
| --- | --- |
| `HoujiNativeTouch.cpp` / `HoujiNativeTouch.h` | Xiaomi 14 触控 IC 原生低延迟多点触控采集与坐标映射 |
| `houji-edge-latch.S` | 汇编级原生边沿手势挂钩（`_houji_native_edge_hook` / `_houji_native_edge_resume`），向手势管线补齐 `0x800` 边沿标记位，确保底部返回桌面/多任务、顶部控制中心与通知中心以及左侧边缘返回手势准确触发 |
| `SweetHID.cpp` & `IOHIDEvent*.cpp` | HID 事件服务队列与用户态 `IOHIDEventServiceUserClient` 桥接 |
| `HoujiPmicButtons.cpp` | Qualcomm PMIC 物理按键驱动（电源键短按锁屏/熄屏与唤醒、音量加/减键调节音量、电源+音量加系统截屏）及硬件 RTC 时钟同步 |
| `scripts/build-houji-hid.py` | 编译 `HoujiHID` 全部对象并生成 `libHoujiHID.a` 静态库链接入内核 |

### 键盘几何适配

- 配合 `1200 × 2670` 屏幕比例，内核对 `UIKitCore` 键盘变换进行几何校正（`400 × 890` 逻辑布局），使系统键盘在锁屏密码、Wi-Fi 密码与 Safari 输入框内显示完整、键位精确对准。

### `SHNGROOT` 介质头与 `HJSPRS01` 稀疏部署工具

- [scripts/deploy-shngroot-userdata.py](../../scripts/deploy-shngroot-userdata.py)：按 `vendor/drivers/NativeUfs/RootLayout.h` 逐字节生成并校验 `4096 B` `SHNGROOT` 头部（含双窗口偏移、512 B 扇区属性与尾部 SHA-256），并输出 TWRP 写入方案。
- [scripts/restore-hjsprs-data.py](../../scripts/restore-hjsprs-data.py)：校验并稀疏展开 `owner-data-225g.hjsprs.gz`（逐块 SHA-256 校验，支持本地稀疏文件展开与 TWRP 块设备直接偏移写入）。
