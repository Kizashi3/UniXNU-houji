# 开发路线图（Xiaomi 14 / SM8650 — iOS 18.6.2）

本文档记录 Xiaomi 14（`houji`）在 iOS 18.6.2（`22G100`）上尚未实装的硬件与系统特性，按依赖关系与实现优先级划分阶段。已验证能力请参阅 [README.zh.md](../README.zh.md)。

---

## 阶段总览

| 阶段 | 子系统 | 关键硬件 / 技术路径 | 前置依赖 |
| :---: | :--- | :--- | :--- |
| **阶段一** | GPS 卫星定位 | 复用 MPSS QRTR/QMI 通道对接 `QMI_LOC (0x10)` 并桥接 `locationd` | 无 |
| **阶段一** | 传感器集群 | 复用 ADSP/SLPI GLINK/QRTR 实现 `SNS_CLIENT_API` 客户端，通过 `IOHIDEventService` 提供加速度计、陀螺仪、磁力计、环境光与距离感应（解锁自动旋转、自动亮度、贴耳熄屏、抬起唤醒与指南针） | 无 |
| **阶段一** | 麦克风录音 | 启用 SM8650 `WCD939x` / `VA-Macro` SoundWire 与 AudioReach TX 采集图，并在 `HoujiAudio.driver` 中增加输入音频流 | 无 |
| **阶段二** | 蓝牙（配对与音频） | 适配 WCN7850 BT UART 与固件加载，对接 `bluetoothd` HCI 及 A2DP 音频路由切换 | 无 |
| **阶段二** | VoLTE 蜂窝语音通话 | 打通 `CommCenter` IMS/VoLTE、`QMI_VOICE (0x09)` 呼叫状态机、ADSP 语音通路及听筒/免提切换 | 阶段一（麦克风、距离感应） |
| **阶段二** | 锁屏密码 | 适配 `AppleKeyStore` 持久化 Keybag 解锁流程，替代当前免密启动配置并确保与 FairPlay / USB 配对兼容 | 无 |
| **阶段三** | 前后置相机与 ISP | SM8650 CCI I2C 传感器控制、CSIPHY/IFE 原始帧采集、独立 SMMU Bank 分配、轻量化 ISP 管线及 `cameracaptured` 对接 | 无 |
| **阶段三** | 面容 ID | 基于前置摄像头图像流对接 `BiometricKit` 录入与解锁验证 | 阶段三（前置相机）、阶段二（锁屏密码） |

---

## 说明

- 各阶段均要求在保持现有 120 Hz 显示、NativeMetal 渲染、Wi-Fi/热点、5G/4G 蜂窝数据、立体声外放与低待机温度无回归的前提下迭代推进。
- 上述模块完成后，可将原厂 `boot_a` 切换回已验证留档的 SharkyBoot 独立双系统冷启方案。
