# 文档总索引（Xiaomi 14 / SM8650 — iOS 18.6.2）

本目录提供 **Xiaomi 14（`houji`，SM8650）** 在 **iOS 18.6.2（`22G100`，`arm64e`）** 上的构建说明、合规边界、模块架构及后续开发路线文档。

## 核心指南

| 文档 | 内容说明 |
| :--- | :--- |
| [one-click-packaging.md](one-click-packaging.md) | 标准一键出包指南（`scripts/package.sh` + `board.toml`）：macOS 主机环境要求、依赖安装、固件与 `unixnu.local.toml` 配置、全流程命令与排错 |
| [build-guide.md](build-guide.md) | 端到端源码构建指南：上游源码与补丁、XNU 内核编译、`NativeMetal` V2 与离线着色器种子构建、5 阶段镜像打包与启动方式 |
| [compliance-and-redistribution.md](compliance-and-redistribution.md) | UniXNU 合规边界、专有固件与 Apple 资产红线、私有 FairPlay 凭证隔离规则及 CI 最小权限规范 |
| [appstore-fairplay-guide.md](appstore-fairplay-guide.md) | Apple ID / iCloud 首次认证中继、App Store 下载安装、端侧自动解密重签与可选本地种子自恢复说明 |
| [roadmap.md](roadmap.md) | 硬件与系统特性优先级路线图（GPS/传感器集群/麦克风/蓝牙/VoLTE·VoNR 通话已验证；相机基本拍照和录制可用待优化；待推进：录屏/硬编、锁屏密码、AirDrop、面容 ID） |

## 模块架构文档

| 模块文档 | 覆盖范围 |
| :--- | :--- |
| [modules/boot-and-uefi.md](modules/boot-and-uefi.md) | DarwinBoot UEFI、SM8650 低地址 MPSS 预留、Fastboot 纯内存启动与 SharkyBoot 独立双系统菜单 |
| [modules/kernel-and-prelink.md](modules/kernel-and-prelink.md) | `xnu-11417.140.69` 补丁序列、34-root `XnuPrelink`、4K AMFI / CoreTrust 补丁与后置只读固件段 |
| [modules/display-and-graphics.md](modules/display-and-graphics.md) | SM8650 DPU 10.0 双中断 UBWC 4.0 直扫、Adreno 750 内核栈、`NativeMetal` V2 管线与 Iris33 VPU3.3 硬件解码 |
| [modules/storage-usb-input.md](modules/storage-usb-input.md) | UFS 4.0 32 槽位零拷贝 DMA、APFS 持久化存储、DWC3 USB 设备栈、S3910 触控、SSC 传感器集群、实体按键与键盘布局适配 |
| [modules/connectivity-and-cellular.md](modules/connectivity-and-cellular.md) | WCN7850 VHT80 Wi-Fi 与 5 GHz SoftAP 热点、WCN7850 原生蓝牙与 A2DP 音频、MPSS 5G/4G 基带与 VoLTE/VoNR 语音通话、IPA v5.5 QMAPv5、短信与 GPS 定位 |
| [modules/audio-haptics-power.md](modules/audio-haptics-power.md) | ADSP AudioReach + 双 CS35L41 立体声扬声器与 `GPIO 70` 听筒切换、WCD939x SoundWire 麦克风、PM8550 手电筒、PM8550B 线性马达与 TSENS/DVFS 温控电源 |
