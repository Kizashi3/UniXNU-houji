# 内核补丁序列与 34-Root XnuPrelink

## 一、XNU 11417.140.69 补丁体系（`patches/xnu-11417/`）

内核基于 Apple OSS **`xnu-11417.140.69`（Darwin 24.6.0，`arm64e`，4 KiB 页）**，通过 `patches/xnu-11417/series` 顺序管理全部平台与子系统补丁，核心涵盖：

- **4 KiB 虚拟页与 `arm64e` PAC 支持**：适配 SM8650 8 核 SMP（GICv3、PSCI、边缘中断）、4 KiB 签名哈希缓存及 `cs_native4k_prepare()` 快速路径。
- **系统服务与沙盒兼容**：`houji-ios18-daemon-polish.patch`、`houji-vmm-filter-backlight-ca-env.patch`、`zzyi-houji-compositor-jetsam.patch`（CoreAnimation 环境变量与壁纸/Poster/Widget `256 MB` Jetsam 下限）、`zzyk-houji-boot80-perf-wallpaper-cache.patch`。
- **存储与容量信息闭环**：`zzyz6-houji-about-storage-spaceattr.patch`（`APFSIOC_GET_VOLUME_ROLE`、`APFSIOC_DIR_STATS_OP` 目录统计与设备容量对齐）。
- **无线与基带内核栈**：`houji-wifi-native.patch`、`zzyz2-houji-wifi-perf-vht.patch`（VHT80 2×2 MIMO 与 A-MSDU）、`zzyz5-houji-wifi-rssi-bounds.patch`（自动回连）、`zzyz9-houji-wifi-softap.patch`（5 GHz SoftAP 热点）、`zzyz4-houji-baseband-stageb.patch`（QMUX/Mav22 基带桥接）。
- **音频、账号与私有种子支持**：`zzyz3-houji-audio-hal-mount.patch`（CoreAudio HAL 联合挂载）、`zzyz7-houji-rt-quantum-coreaudio.patch`（实时音频 quantum 适配）、`zzyz-houji-sapd-optin.patch` 与 `zzyz8-houji-fp-seed.patch`（默认关闭的可选 `__FP_SEED` 只读段加载器）。

## 二、34-Root `XnuPrelink` 与后置处理（`scripts/pack-ios18-boot.py`）

1. **预链接（Stage 1）**：基于 `profiles/os/ios-18.6.2-22G100/profile.toml` 与 `patches/xnuprelink/` 链接全部 34 个供体内核扩展根（含 `APFS`、`AMFI`、`Sandbox`、`IOSurface`、`IOGPUFamily`、`IOMobileGraphicsFamily`、`IOHIDFamily`、`IOUSBDeviceFamily`、`AppleUSBXDCI`、`AppleUSBDeviceMux` 等），要求实现零未解析符号、零桩函数与零 vtable 漂移。
2. **4K AMFI 与 CoreTrust 补丁（Stage 2）**：`scripts/patch-22G100-4k-amfi.py` 适配 4 KiB 页栈保护并放行本地 ad-hoc 重签应用。
3. **22G100 边缘手势锁存补丁（Stage 3）**：`scripts/patch-22g100-edge-latch.py` 启用全面屏边缘触发路径并在打包期执行强校验。
4. **后置只读段固件嵌入（Stage 4）**：将 WCN7850 固件嵌入 `__WIFI_FW`、将 Iris33 固件嵌入 `__IRIS_FW`；仅当本地显式指定 `--fp-seed` 时才写入私有 `__FP_SEED` 段。
