# 开发路线图（Xiaomi 14 / SM8650 — iOS 18.6.2）

本文档记录 Xiaomi 14（`houji`）在 iOS 18.6.2（`22G100`）上的硬件与系统特性推进路线图。已验证能力请参阅 [README.md](../README.md)。

---

## 阶段总览

| 阶段 | 子系统 | 关键硬件 / 技术路径 | 前置依赖 | 状态 |
| :---: | :--- | :--- | :--- | :---: |
| **阶段一（已完成）** | GPS 卫星定位 | MPSS QRTR/QMI `QMI_LOC (0x10)` + 虚拟 `QMI_PDS (0x06)` 桥接（`coachz_bb_gps.h`）+ `HoujiLocationEureka.dylib` (`CLEurekaController`) | 无 | ✅ 已验证 |
| **阶段一（已完成）** | 传感器集群 | ADSP `sensorspd` FastRPC 反向文件服务（`HoujiFastrpc` + `HoujiPersistExt4` 读取 LUN 5 `persist` ext4）+ 8 路 SSC（含小米 14 `akm_rotv` 25 Hz 9 轴 OIS 补偿指南针）+ `HoujiNativeSensors` (`IOHIDDevice`) + `HoujiNativeAls` (`AppleEmbeddedHIDEventService` 直连原生 `CoreBrightness` 自动亮度，配实时 `bl` 屏下漏光补偿) + 横屏旋转/壁纸 UBWC 4.0 三联修复 + `houji_ssc_boot_ready` 热拔核门控 | 无 | ✅ 已验证 |
| **阶段一（已完成）** | 麦克风录音 | SM8650 `WCD939x` SoundWire（`VA-Macro` / `TX-Macro` / `LPI pinctrl` / PRM 时钟）+ AudioReach `CODEC_DMA-LPAIF_RXTX-TX-3` 48 kHz 采集 + `HoujiAudio.driver` 独立内置 `Codec` 输入设备（`imic`）与自同步 FIFO 读指针（语音备忘录录音与播放正常） | 无 | ✅ 已验证 |
| **阶段二（已完成）** | 蓝牙（配对与音频） | QUP2_SE6 3 Mbaud GENI UART DMA + APPS SMMU 旁路 + WCN7850 `btqca` 固件（`hmtbtfw20.tlv` / `hmtnv20.bin`）+ Qualcomm IBS 低功耗唤醒（GPIO 27）+ Skywalk UART / Type0 `bluetoothd` 适配（`HoujiBlueTool` / `HoujiBtType0` / `patch-22G100-bluetoothd.py`）+ `BTAudioHALPlugin` A2DP 音频路由（Classic/BLE 扫描配对、蓝牙音箱/耳机外放与开关复启正常） | 无 | ✅ 已验证 |
| **阶段二（已完成）** | VoLTE / VoNR 通话与实体双卡 5G DSDS | 洁净室 `HoujiVoiceOnAp.cpp` + `zzzc`/`zzzd` 内核补丁启用原生 AP 侧 `VoiceOnAP`（`AVCRTPStackController` / `avconferenced` RTP/RTCP + AMR-WB/EVS）+ `coachz_baseband`（BSP `0xb00c` 双卡 DSDS/5G 能力与 `TLV 0x50/0x51=3` 双槽开通态、8 路并发 `pdp_ip0..7`、分卡 `NAS/DSD` 隔离、Audio QMI `0xe1/0x0038`、WDS `0x0022` 飞行模式恢复、`NAS 0x00e2 -> 0x0033` LTE 重选）+ `HoujiAudio` 原生 `Receiver`/`Codec` 单声道与 `GPIO 70` 听筒切换 + `HoujiNativeProx` 贴耳灭屏（双卡 5G 数据自由切换、5G SA VoNR / 4G VoLTE 双向通话、听筒/免提秒切与飞行模式恢复正常） | 阶段一（麦克风、距离感应） | ✅ 已验证 |
| **阶段二** | 屏幕录制、硬件视频编码与 `M2Scaler` | 打通控制中心录屏与 `M2Scaler` 快路径、完善 Iris33 硬件编码与无线镜像 | 无 | 🔧 待推进 |
| **阶段二** | 锁屏密码 | 适配 `AppleKeyStore` 持久化 Keybag 解锁流程，替代当前免密启动配置并确保与 FairPlay / USB 配对兼容 | 无 | 🔧 待推进 |
| **阶段二** | 隔空投送（AirDrop / `awdl0`） | 基于 WCN7850 Wi-Fi 与 BLE 广播打通 `awdl0` 对接 `sharingd` 双向传图/文件 | 阶段二（蓝牙 BLE） | 🔧 待推进 |
| **阶段三（基本可用）** | 前后置四摄相机与 ISP | SM8650 CCI I2C + CSIPHY + 双 `IFE-Lite` 并发采集与独立 SMMU 环形缓冲（`drivers/HoujiCamera`）+ Adreno 750 Metal 计算着色器 ISP + Iris33 H.264 硬件录像编码 + `HoujiCameraHal` 对接 `cameracaptured`（前后四摄 `0.6x/1x/2x/3.2x` **基本拍照和录制可用**；多摄切焦过渡、对焦与画质待持续优化） | 无 | 🔧 待优化 |
| **阶段三** | 面容 ID | 基于前置摄像头图像流对接 `BiometricKit` 录入与解锁验证 | 阶段三（前置相机）、阶段二（锁屏密码） | 🔧 待推进 |

---

## 说明

- 各阶段均要求在保持现有 120 Hz 显示、NativeMetal 渲染、Wi-Fi/热点、5G/4G 蜂窝数据、立体声外放与低待机温度无回归的前提下迭代推进。
- 上述模块完成后，可将原厂 `boot_a` 切换回已验证留档的 SharkyBoot 独立双系统冷启方案。
