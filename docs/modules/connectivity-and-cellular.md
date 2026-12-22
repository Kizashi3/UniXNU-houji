# 无线局域网、个人热点与 5G/4G 蜂窝基带

## 一、WCN7850 原生 Wi-Fi 与 5 GHz 个人热点（`patches/xnu-11417/`）

- **高速无线局域网（`houji-wifi-native.patch`, `zzyz2-houji-wifi-perf-vht.patch`）**：
  - 原生驱动 Qualcomm WCN7850 PCIe 无线网卡，通过 `__WIFI_FW` 只读段加载本地打包的板级固件；
  - 支持 2.4 GHz / 5 GHz 频段与 802.11n/ac VHT80 2×2 MIMO，并修复 A-MSDU 非首子帧处理以消除高吞吐丢包。
- **开机自动回连（`zzyz5-houji-wifi-rssi-bounds.patch`）**：
  - 实现 `APPLE80211_IOC_RSSI_BOUNDS`，修正 `wifid` 信号阈值判定，使系统冷启后可无人值守自动重连已存 Wi-Fi 网络。
- **5 GHz SoftAP 个人热点（`zzyz9-houji-wifi-softap.patch`）**：
  - 实现 `ap1` 5 GHz（信道 149，WPA2-CCMP）软接入点与蜂窝 `pdp_ip0` NAT 共享，支持多台外部设备并发接入互联网，关闭热点后自动恢复 STA 客户端连接。

## 二、SM8650 蜂窝基带（MPSS）与 IPA v5.5（`drivers/NativeUfs/battery/` + `zzyz4-houji-baseband-stageb.patch`）

- **平台通信与加载（`HoujiAdspTransport.cpp`, `QcomGlink.c`, `QcomQrtr.c`, `QcomMdt.c`, `QcomTftp.h`, `QcomRmtfs.h`）**：
  - 通过 PAS/MDT 完成 MPSS 调制解调器引导，提供只读内存快照 RMTFS 与静态 TFTP 服务，并打通 GLINK / QRTR / QMI 跨核通信；
  - 实现 QMI `0x423`（QWES Smart Transmit 许可证响应服务），避免基带定时自检复位。
- **硬件数据通路（`HoujiIpaV55.cpp`）**：
  - 驱动 SM8650 IPA v5.5 / GSI v5.0 与独立 APPS SMMU 上下文，启用 QMAPv5 硬件聚合收发，承载 5G NR 与 4G LTE 移动数据网络。
- **`CommCenter` 协议桥接与稳定性（`battery/baseband/` + `zzyz4-houji-baseband-stageb.patch`）**：
  - 适配 22G100 `Mav22` QMUX 与 `NAS` 客户端池多路复用（`nasmux`），支持设置中 5G / 4G 制式切换、实时信号强度上报、飞行模式恢复以及“信息”应用短信（SMS）收发。
