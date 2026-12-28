# 无线局域网、个人热点、原生蓝牙、5G/4G 蜂窝基带、VoLTE/VoNR 通话与 GPS 定位

本文档说明 **Xiaomi 14（`houji`，SM8650）** 在 iOS 18.6.2（`22G100`）上的 **WCN7850 原生 Wi-Fi / 5 GHz SoftAP 个人热点**、**WCN7850 原生蓝牙与 A2DP 音频**、**MPSS 5G/4G 蜂窝基带 / IPA v5.5** 与 **MPSS `QMI_LOC` GPS 定位服务** 的架构、本地固件准备、启用方式、实机验收日志与故障排查。

---

## 一、架构与核心源码映射

### 1. WCN7850 原生 Wi-Fi 与 5 GHz 个人热点

| 组件 / 补丁 | 作用说明 |
| :--- | :--- |
| `patches/xnu-11417/houji-wifi-native.patch`、`houji-wifi-kern-event-mcl.patch`、`houji-wifi-build-wiring.patch` | SM8650 WCN7850 PCIe/MHI/QMI/WMI 原生驱动，从内核 `__WIFI_FW` 只读段加载经 SHA-256 校验的固件包 |
| `patches/xnu-11417/zzyz2-houji-wifi-perf-vht.patch` | 启用 2.4 GHz / 5 GHz 802.11n/ac VHT80 2×2 MIMO，并修复 A-MSDU 非首子帧处理以消除高吞吐丢包 |
| `patches/xnu-11417/zzyz5-houji-wifi-rssi-bounds.patch` | 实现 `APPLE80211_IOC_RSSI_BOUNDS`，修复 `wifid` 信号阈值判定，支持冷启后自动回连已存网络 |
| `patches/xnu-11417/zzyz9-houji-wifi-softap.patch` | 实现 `ap1` 5 GHz（信道 149，WPA2-CCMP）软接入点与蜂窝 `pdp_ip0` NAT 共享，支持多设备并发接入，关闭热点后自动恢复 STA 客户端 |
| `patches/uefi/darwinboot-houji-arm64e.patch` | `HoujiWifiBindAdt()` 在 UEFI 引导期向 ADT 写入 WCN7850 PCIe 硬件拓扑与 MAC 地址 |
| `scripts/embed-wifi-firmware.py` | 打包后处理阶段将本地 `houji-wcn7850.gwfw`（魔数 `GWFWPK1\0`）写入内核 `__WIFI_FW` 只读段并校验摘要 |

### 2. WCN7850 原生蓝牙与 A2DP 音频

| 组件 / 补丁 | 作用说明 |
| :--- | :--- |
| `drivers/HoujiBluetooth/`（`HoujiBluetoothProbe.cpp`、`HoujiGeniUart.cpp`、`HoujiBtHciShim.c`、`qbt/`） | SM8650 `QUP2_SE6` 3 Mbaud GENI UART DMA（`0x898000`、GIC SPI 461、APPS SMMU 旁路 SID `0x423`）、`btqca` WCN7850 固件引导（`hmtbtfw20.tlv` + `hmtnv20.bin`，Board ID `0x0000`）、Qualcomm IBS 低功耗休眠唤醒（Host RTS 保持 + GPIO 27 下降沿唤醒中断 + `0xFD` 唤醒字节回注）与 Skywalk `com.apple.uart.sk.bluetooth` H4 传输通道 |
| `userland/HoujiBlueTool.c` + `userland/HoujiBtType0.c` + `scripts/patch-22G100-bluetoothd.py` | 洁净室 Type0 标准 BT 5.x HCI 能力适配与 H4 预停机桥接，使 22G100 `bluetoothd` 无需专有 Broadcom VSC 即可完成 Classic/BLE 发现、配对与断连复启（零 Apple 二进制入库） |
| `patches/xnu-11417/zzzb-houji-bluetooth.patch` | 解除 `disabled.plist` 对 `bluetoothd` 的禁用，蓝牙启用时默认开放 `BTAudioHALPlugin.driver` 以支持 A2DP 音频路由，并联合挂载 `gpuaddon` 中的 `/usr/lib/HoujiBtType0.dylib` 与修补后的 `/usr/sbin/bluetoothd` |
| `scripts/extract-houji-firmware.py` + `scripts/build-houji-runtime.py` | 从原厂 `bluetooth.img`（`bluetooth_a`）提取并校验 WCN7850 蓝牙固件至 `.cache/firmware/bluetooth/`，打包期自动构建并签名蓝牙用户态组件入 `NGPUADD2` 与 TrustCache |

### 3. SM8650 MPSS 5G/4G 蜂窝基带与 IPA v5.5

| 组件 / 补丁 | 作用说明 |
| :--- | :--- |
| `drivers/NativeUfs/battery/`（`HoujiAdspTransport.cpp`、`QcomGlink.c`、`QcomQrtr.c`、`QcomMdt.c`、`QcomTftp.h`、`QcomRmtfs.h`） | 通过 PAS/MDT 加载原厂只读分区中的 MPSS 调制解调器，提供只读内存快照 RMTFS、静态 TFTP 与 GLINK/QRTR/QMI 通信；内置 QMI `0x423`（QWES Smart Transmit）应答服务防止基带自检复位 |
| `drivers/NativeUfs/battery/HoujiIpaV55.cpp` | 驱动 SM8650 IPA v5.5 / GSI v5.0 与独立 APPS SMMU 上下文，启用 QMAPv5 硬件聚合收发，承载 5G NR / 4G LTE 数据通路 |
| `drivers/NativeUfs/battery/baseband/` + `patches/xnu-11417/zzyz4-houji-baseband-stageb.patch` | 适配 22G100 `Mav22` QMUX 与 `NAS` 客户端池多路复用（`nasmux`），支持**实体双卡双待（DSDS）与双槽 5G 流量自由切换**（BSP `0xb00c` `TLV 0x53/0x54=1`、`TLV 0x50/0x51=3` 映射 `kCardProvisionedStateProvisioned`、`TLV 0x46/0x47` 卡2 ICCID/IMSI、BSP `0xa000/0xa001` `TLV 0x10` SubscriptionID、8 路并发 `pdp_ip0..7` 与分卡 `NAS/DSD` 隔离）、设置内 5G/4G 切换、信号上报、飞行模式恢复（含 WDS `0x0022` DISCONNECTED 合成与 `NAS 0x00e2 -> 0x0033` LTE 重选）、Audio QMI `0xe1/0x0038` 与短信（SMS）收发 |
| `userland/HoujiVoiceOnAp.cpp` + `patches/xnu-11417/zzzc-houji-voice-on-ap.patch` + `zzzd-houji-skywalk-nonnative-null.patch` | 洁净室 `__DATA,__interpose` 启用原生 AP 侧 `VoiceOnAP`（`AVCRTPStackController` / `avconferenced` RTP/RTCP + AMR-WB/EVS），并保护非 Skywalk BSD `pdp_ip1` 建立 QoS 流量规则时的空 `NA(ifp)` 路径；配合 `HoujiAudio` `Receiver`/`Codec` 单声道、`GPIO 70` 听筒切换与 `HoujiNativeProx` 贴耳灭屏实现 5G SA VoNR / 4G VoLTE 双向通话 |
| `patches/uefi/darwinboot-houji-mpss-low.patch` | 在低物理地址空间为 MPSS 预留连续内存窗口（`mpss-page=`），满足基带引导与 RMTFS/TFTP 内存约束 |
| `drivers/NativeUfs/battery/baseband/coachz_bb_gps.h` + `userland/HoujiLocationEureka.c` + `patches/xnu-11417/zzza-houji-location-eureka.patch` | 拦截 `locationd` 虚拟 `QMI_PDS (0x06)` 请求并桥接 MPSS `QMI_LOC (0x10)`，配合 `board.toml` `gps-capable = 1` 与 4K 签名 `HoujiLocationEureka.dylib` 使 `locationd` 启用 `CLEurekaController` 完成卫星定位 |

---

## 二、前置条件与关键配置项

### 1. 所需本地专有输入（仅放 `.cache/firmware/`，严禁入库）

1. **WCN7850 Wi-Fi 固件包**（`.cache/firmware/wifi/houji-wcn7850.gwfw`）
   - 来源：小米 14 原厂 `/vendor/firmware_mnt/image/kiwi/` 中的 `amss20.bin`、`regdb.bin`（`regdb_xiaomi.bin`）、`bdwlan.e*`（`bd_n3.elf`）、`phy_ucode20.elf`（SHA-256 校验值见 [proprietary-files.txt](../../proprietary-files.txt)）。
   - 可通过 `scripts/download-houji-firmware.py` 与 `scripts/extract-houji-firmware.py` 从官方线刷包自动提取原始文件。
2. **WCN7850 原生蓝牙固件**（`.cache/firmware/bluetooth/`）
   - 来源：小米 14 原厂 `bluetooth.img`（`bluetooth_a`）中的 `hmtbtfw20.tlv`（`266,260 B`）与 `hmtnv20.bin`（`9,492 B`，Board ID `0x0000`），SHA-256 校验值见 [proprietary-files.txt](../../proprietary-files.txt)。
   - 运行 `scripts/extract-houji-firmware.py` 时会自动从官方线刷包中的 `bluetooth.img` 提取并校验；构建时由 `scripts/build-houji-runtime.py` 自动打包进运行时插件。
3. **MPSS / IPA 底层基带镜像**
   - 无需拷贝至宿主机或内核镜像，系统运行时由内核驱动直接从设备原厂只读分区按需加载。
4. **可选 Stage B 蜂窝用户态扩展**（仅启用完整蜂窝数据/短信时需要）
   - 需在本地目录（通过环境变量 `HOUJI_EXTRA_ADDON_DIR` 指定）提供 `baseband/Mav22/...` 与 `compat/CommCenter`（严禁提交至 Git）。

### 2. 关键内核启动参数与 ADT 配置（`board.toml`）

| 参数 / ADT 项 | 默认值（洁净室） | 作用 |
| :--- | :--- | :--- |
| `houji-mpss-probe=3` | 开启 | 探测并初始化 SM8650 MPSS 与 QRTR/QMI 服务 |
| `houji-mpss-low=1` | 开启 | 使用 UEFI 预留的低物理地址窗口加载 MPSS |
| `houji-rmtfs=1` | 开启 | 启用内存只读快照 RMTFS 与 TFTP 文件服务供基带读取 `mcfg` / NV 配置 |
| `[adt.chosen.bytes] mac-address-wifi0` | `"02484f554a49"` | Wi-Fi 接口 `en0` 的固定 MAC 地址 |
| `[adt.chosen.u32] coachz-baseband` | **`0`**（洁净室默认关闭） | 设为 `1` 时启用 `CommCenter` 联合挂载与 Stage B 蜂窝桥接 |
| `[adt.chosen.bytes] coachz-cellular-compat-sha256` | **注释（默认不设置）** | `coachz-baseband = 1` 时必填，须等于本地 `compat/CommCenter` 文件的 64 位小写十六进制 SHA-256 |

---

## 三、实操启用步骤

### 场景 A：默认洁净室模式（启用原生 Wi-Fi，关闭未随包分发的 Stage B `CommCenter`）

1. 将封装好的 WCN7850 固件包放至 `UniXNU-houji/.cache/firmware/wifi/houji-wcn7850.gwfw`（或导出环境变量 `HOUJI_WIFI_GWFW=/path/to/houji-wcn7850.gwfw`）。
2. 按 [一键出包脚本使用指南](../one-click-packaging.md) 运行 `scripts/package.sh --no-deps`。`prelink-and-postprocess-houji.py` 会自动检测 `.gwfw` 并调用 `scripts/embed-wifi-firmware.py` 将其写入 `__WIFI_FW` 只读段。
3. 此时底层 MPSS/QRTR 仍会正常探测硬件槽位，但 `coachz-baseband = 0` 保证系统不会拉起未签入 TrustCache 的 `compat/CommCenter`，可稳定进入桌面并使用 2.4/5 GHz Wi-Fi。

### 场景 B：启用完整 5G/4G 蜂窝网络、短信与 5 GHz 个人热点共享

> [!WARNING]
> **必须同时满足三个条件**（本地目录提供 `compat/CommCenter` + 签入合并版 TrustCache + ADT 校验值与开关匹配），切勿只改 `coachz-baseband = 1` 而不打包扩展目录。

1. 在本地工作目录（例如 `~/houji-local-addons/`）按以下结构放齐 Stage B 基带组件：
   ```text
   ~/houji-local-addons/
   └── baseband/Mav22/
       ├── ...
       └── compat/CommCenter
   ```
2. 计算本地 `compat/CommCenter` 的 SHA-256：
   ```bash
   shasum -a 256 ~/houji-local-addons/baseband/Mav22/compat/CommCenter
   ```
3. 在本地临时修改 `board.toml`（注意不要把私有哈希提交到公开仓库）：
   - 将 `[adt.chosen.u32]` 中的 `coachz-baseband = 0` 改为 `coachz-baseband = 1`；
   - 取消注释 `[adt.chosen.bytes]` 中的 `coachz-cellular-compat-sha256 = "<上面算出的64位hex>"`。
4. 导出 `HOUJI_EXTRA_ADDON_DIR` 并重新一键打包（`build-houji-runtime.py` 会自动把扩展树打入 `NGPUADD2` 并把所有 Mach-O CDHash 写入合并版 TrustCache）：
   ```bash
   HOUJI_EXTRA_ADDON_DIR=~/houji-local-addons bash scripts/package.sh --no-deps
   ```
5. 使用 `fastboot boot` 纯内存引导测试，在「设置 → 蜂窝网络」确认 5G/4G 信号与数据连通后，开启「个人热点」即可通过 5 GHz（信道 149）共享移动网络。

---

## 四、实机验收方法与健康日志特征

启动进入 iOS 18.6.2 后，通过 USB 拉取 `syslog` 检查以下关键日志：

| 检查项 | 预期健康日志关键字 | 判定标准 |
| :--- | :--- | :--- |
| Wi-Fi 固件与 PCIe 初始化 | `HOUJI WIFI: firmware pack mapped read-only and digest verified`、`HOUJI WIFI: PCIe/MHI/QMI/WMI ready;` | 摘要校验通过且 `en0` 出现 |
| Wi-Fi 吞吐与 VHT80 | `HOUJI WIFI PERF: phy=10 nss=2 rx=... tx=... rxk=346800 txk=346800` | 5 GHz 2×2 协商速率正常、无连续丢包 |
| Wi-Fi 扫描与自动回连 | `HOUJI WIFI: scan queued`、`HOUJI WIFI REQ #... (wifid)` | 重启后无需手动点击即可自动回连已知网络 |
| 原生蓝牙与 A2DP 音频 | `HOUJI-BT: WCN7850 ready`、`HOUJI-BT-STATS: ... err=0/0/0` | 设置页与关于本机正常显示蓝牙开关与 `02:48:4F:55:4A:4A` 地址；Classic/BLE 扫描配对、蓝牙音箱/耳机 A2DP 播放与开关复启正常，无串口/DMA 报错 |
| MPSS / QRTR / SIM 槽位 | `HOUJI CELL: QRTR servers=... dms=1 uim=1 nas=1 wds=1 UIM slots=2 first_slot_state=1` | 核心 QMI 服务全部上线、SIM 卡识别正常 |
| RMTFS / TFTP 服务 | `HOUJI CELL: TFTP RRQ path=readonly/firmware/image/modem_pr/...` | 基带正常拉取运营商配置文件且无重启循环 |
| 5G VoNR / 4G VoLTE 通话与双卡 5G DSDS | `AVCRTPStackController::handleNotifyIpVersionResp_block_invoke Success`、`COACHZ baseband: activation register answered, dsds=1 5g=1 card_prov=3`、`HOUJI-AUDIO: route -> RECEIVER (gpio70=0... topGain=13)`、`HOUJI-PROX-HID ... mask=0x40 mode=2` | 双卡槽均加载对应运营商配置并支持卡1/卡2 5G 数据自由切换（并发 `pdp_ip0..7` 零丢包）；真实手机号双向呼出/呼入双方人声清晰，听筒与免提秒切，贴耳自动灭屏、离耳亮屏，飞行模式开关重拨立通 |
| GPS 定位服务 | `HOUJI-LOC-EUREKA: ready=1`、`@ClxGps, state, 1, Eureka`、`COACHZ gps: LOC resp err=0` | 地图与指南针出现准确蓝标与经纬度，`locationd` 零崩溃 |
| 无 AMFI 查杀 | 检索 `killing com.apple.coretelephony` 命中数 = **0** | `CommCenter` 未被沙盒或 AMFI 强杀 |

---

## 五、常见故障与排错

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| `embed-wifi-firmware.py` 报 `Firmware digest mismatch` | 本地 `houji-wcn7850.gwfw` 内部组件版本或打包顺序与内核固定摘要不一致 | 对照 `proprietary-files.txt` 校验 4 份原始 `kiwi/` 固件 SHA-256，重新封装后构建 |
| 设置中 Wi-Fi 开关灰色或无法扫描 | 未提供 `.cache/firmware/wifi/houji-wcn7850.gwfw`（跳过了 `__WIFI_FW` 嵌入），或未应用 `darwinboot-houji-arm64e.patch` | 补齐 `.gwfw` 并确认 `prelink.log` 出现 `[houji-prelink 4a] Embed WCN7850 firmware` |
| 卡死在白苹果且电脑完全识别不到 USB | 在未通过 `HOUJI_EXTRA_ADDON_DIR` 打包 `compat/CommCenter` 的情况下启用了 `coachz-baseband = 1` | 洁净室保持 `coachz-baseband = 0`；启用蜂窝时必须通过 `HOUJI_EXTRA_ADDON_DIR` 完整签名打包 |
| 蜂窝有信号但运行几分钟后断流重启 | 缺少 QMI `0x423` Smart Transmit 应答或 MPSS 内存窗口未对齐 | 确认保留 `houji-mpss-low=1`、`houji-rmtfs=1` 与 `darwinboot-houji-mpss-low.patch` |
| 热点第一台设备能连但无网，或第二台设备报“密码错误” | 旧版 SoftAP 补丁的 WPA2 密钥安装或 NAT 转发状态异常 | 确认完整合入最新 `zzyz9-houji-wifi-softap.patch` 并开启蜂窝数据（`pdp_ip0` 就绪）后再开热点 |
| 蓝牙开关无法打开、扫描为空或 A2DP 无声 | 缺少 `.cache/firmware/bluetooth/`（`hmtbtfw20.tlv` / `hmtnv20.bin`）、未合入 `zzzb-houji-bluetooth.patch` 或未运行 `patch-22G100-bluetoothd.py` | 运行 `extract-houji-firmware.py` 补齐蓝牙固件并重跑一键打包，确认 `HOUJI-BT-STATS` 报错计数为 `0/0/0` 且 `BTAudioHALPlugin.driver` 已放行 |
