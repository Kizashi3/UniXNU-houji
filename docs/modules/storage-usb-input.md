# 存储、USB 设备栈、触控、传感器集群与输入子系统

本文档说明 **Xiaomi 14（`houji`，SM8650）** 的 **UFS 4.0 + 持久化 APFS 存储**、**DWC3 USB 设备栈与远程诊断通道**、**S3910 SPI 多点触控**、**ADSP SSC 传感器集群（自动旋转 / 指南针 / 原生自动亮度 / 抬起唤醒 / 距离感应）**、**PMIC 实体按键** 以及 **逻辑屏幕键盘几何适配** 的配置、安全规范、实操验证与故障排查。

---

## 一、架构与核心源码映射

| 子系统 | 关键源码 / 补丁 | 核心职责 |
| :--- | :--- | :--- |
| **UFS 4.0 & APFS 存储** | `drivers/NativeUfs/`（`NativeUfs.cpp`、`SmmuTakeover.h`、`CompletionWait.h`、`HoujiKeyStore.cpp`）+ `patches/drivers/RamBlock/houji-ramblock-perf.patch` + `patches/xnu-11417/zzyz6-houji-about-storage-spaceattr.patch` | SM8650 UFS 4.0 HS-G5 2-Lane、32 槽位并发队列 + GIC SPI 265 中断、SMMU Stage-1 一致性映射（WB-IS）零拷贝 PRDT DMA、独立 `sda34` APFS 持久化读写及「关于本机」容量统计闭环 |
| **DWC3 USB 设备栈** | `drivers/HoujiUsb/`（`HoujiUsbDwc3.cpp`、`HoujiUsbProbe.cpp`、`QcomEusb2Phy.h`、`QcomQmpUsb3.h`、`HoujiUsbRemote.c`） | 初始化 DWC3、APPS SMMU 上下文、RPMh 电源轨、PM8550B eUSB2 中继器与 QMP USB 3.2 Combo PHY；子类化 22G100 `AppleUSBXDCI` 对接 `AppleUSBDeviceMux`（`usbmuxd`/`lockdownd`），并通过内核回环端口暴露低开销远程诊断 |
| **S3910 多点触控** | `drivers/HoujiDisplayHid/`（`HoujiTouchSpi.cpp`、`HoujiNativeTouch.cpp`）+ `scripts/patch-22g100-edge-latch.py` | 驱动 S3910 SPI 触控控制器，配合打包期 22G100 边缘锁存补丁支持全面屏侧滑返回、底部上滑回桌面与多任务手势 |
| **ADSP SSC 传感器集群** | `drivers/NativeUfs/battery/`（`HoujiPersistExt4.c/.h`、`HoujiFastrpc.cpp/.h`、`HoujiQrtr.c`）+ `drivers/HoujiDisplayHid/HoujiNativeSensors.cpp/.h` + `scripts/data/hid-als-22G100.json` | 只读解析 LUN 5 `persist` ext4 原厂校准库并通过 SM8650 `sensorspd` FastRPC 反向文件服务供 ADSP 加载；经 SSC `SNS_CLIENT_API (0x190)` 订阅 8 路传感器通道（含小米 14 原生 `akm_rotv` 25 Hz 9 轴 OIS 磁干扰补偿融合），以 22G100 `IOHIDDevice` 与 `HoujiNativeAls`（`AppleEmbeddedHIDEventService`）驱动自动旋转、指南针、原生 `CoreBrightness` 自动亮度（配实时 `bl` 屏下漏光补偿）、抬起唤醒与距离感应 |
| **实体按键与快速唤醒** | `drivers/HoujiDisplayHid/HoujiPmicButtons.cpp` + `HoujiNativeSensors.cpp` + `HoujiNativeTouch.cpp` | 通过全局共享 `houji_spmi_lock()` 串行互斥访问 PMIC SPMI 总线（避免与手电筒/线性马达并发冲突），并加入抬起唤醒低通姿态滤波与**抬起唤醒 ↔ 物理电源键双向互锁**及 `gTouchSubmitLock`，彻底避免放下手机误唤醒及首次按电源键亮屏被并发 `LockButton` 脉冲吞噬的问题 |
| **键盘几何与用户态桥接** | `userland/HoujiKeyboardGeometry.mm` | 针对 Xiaomi 14 逻辑宽度统一校准系统与第三方应用键盘视图居中与边距，并承接手电筒及触觉时钟用户态桥接 |

---

## 二、存储分区布局与数据安全红线

| 分区 / 区域 | 用途与访问策略 | 安全注意事项 |
| :--- | :--- | :--- |
| **`sda33`（原厂 HyperOS `userdata`）与原厂底层分区** | **完全隔离只读**，XNU 绝不写入 | 保留原厂澎湃系统与数据完好 |
| **`sda34`（独立 `ios18` 分区）** | 承载只读 `SHNGROOT`（`SystemOS` + `OS`）、持久化可写 `100 GiB` APFS `SHNGDATA` 卷，以及尾部 `32 MiB` 持久内核日志环 | 需提前为 iOS 18.6.2 规划好独立 `sda34` 分区 |
| **`data-22G100-100g.dbr` + `unique_chip_id`** | 首次安装生成的 APFS Data 种子与 8 位十六进制平台种子 | **已有安装严禁再次运行 `--init-data` 或更换 `unique_chip_id`**，否则 Data Volume UUID 变更会导致现有数据无法挂载 |

### 只读确认 `ios18` 根卷前提（仅安卓分区布局时的行为说明）

> [!WARNING]
> **请按 GPT 分区名 `ios18` 识别，切勿硬按 `sda34` 分区编号写入！** 部分地区/底包或第三方 Android ROM（例如部分 PixelOS / 国行分区表）中原厂 `sda34` 本身就是 `super_ext` 等已有分区。`NativeUfs` 的 `houji-root-partition=ios18` 严格按 **GPT 分区名 `ios18`** 匹配而非按编号硬编码；划分或写入前务必先用 `sgdisk --print /dev/block/sda` 核实真实分区名与扇区边界，严禁直接覆盖原厂分区。

- **仅原厂安卓分区布局时的预期表现**：`board.toml` 默认启用 `native-ufs-root=1 houji-root-partition=ios18`。`drivers/NativeUfs/RootLayout.h` 在检测到显式 `houji-root-partition` 参数时，**严格只匹配同名 GPT 分区，绝不会回退到 `userdata`（`sda33`）**。因此若设备尚未划分 `ios18` 分区，仅执行 `fastboot boot` 最多运行到 `NativeUfs` 扫描 GPT 并报 `no matching root partition`，随后在挂载根卷前停止（不触碰任何安卓分区）；若已划出空 `ios18` 分区但尚未写入合法的 `SHNGROOT` v1 清单头，则会在校验块 0 魔数阶段停止（`manifestStatus=1`）。
- **只读核验命令**（在 TWRP 或具备只读块设备访问权限的 Shell 中执行，不产生任何写入）：
  ```sh
  # 1. 只读查看 UFS LUN 0 GPT 分区表，确认存在独立 ios18 分区及 LBA 范围（对比 board.toml [userdata]）
  sgdisk --print /dev/block/sda
  ls -l /dev/block/by-name/ios18

  # 2. 只读检查 ios18 分区块 0 魔数（已写入合法根卷时应输出 SHNGROOT）
  dd if=/dev/block/by-name/ios18 bs=4096 count=1 2>/dev/null | head -c 8
  ```

---

## 三、关键启动参数与配置项（`board.toml`）

| 参数 | 默认值 | 作用 |
| :--- | :--- | :--- |
| `native-ufs-root=1`、`houji-root-partition=ios18` | 开启 | 从 UFS 独立分区 `ios18`（`sda34`）挂载只读根卷 |
| `sheng-data-persist=2`、`owner-dataprotect=1`、`aks=1`、`aks-sls=3` | 开启 | 启用持久化 APFS Data 卷、数据保护与当前免密启动模式（`AppleKeyStore`） |
| `usb=1`、`houji-usb3-off=0` | 开启 | 启用 SM8650 DWC3 + QMP USB 3.2 设备栈 |
| `houji-native-touch=1`、`houji-touchprobe=1` | 开启 | 启用 S3910 SPI 原生多点触控 |
| `houji-pmic-buttons=1` | 开启 | 启用 PMIC 电源键与音量键驱动 |

---

## 四、实操启用与实机验收

### 1. 构建集成

上述全部驱动与用户态库均已纳入标准一键出包流程（`scripts/package.sh --no-deps`）：
- `build-houji-source-storage.py`、`build-houji-display-hid.py`、`build-houji-usb.py` 自动编入内核；
- `build-houji-runtime.py` 自动将 `userland/HoujiKeyboardGeometry.mm` 编译并打入 `NGPUADD2` 与 TrustCache；
- `prelink-and-postprocess-houji.py` 强制运行 `patch-22g100-edge-latch.py` 并硬校验 `PASS:`。

### 2. USB 连接与日常诊断实操

1. 启动进入 iOS 18.6.2 后使用支持数据传输的 USB 线连接电脑（Windows 需已安装 Apple Mobile Device Support / `usbmuxd`，macOS 原生自带）。
2. 首次连接请在手机端解锁并在弹窗点击**「信任此电脑」**，完成后宿主机即可持久复用配对记录（Windows 位于 `C:\ProgramData\Apple\Lockdown\`）。
3. 常用验收观察项：
   - **USB 枚举与远程心跳**：`usbmuxd` 枚举到 `iPhone15,2 / D73AP / 18.6.2 (22G100)`，内核状态 `usb_stage: 12`、`usb_irqs` 递增；
   - **触控与手势**：单指滑动、双指缩放、边缘右滑返回、底部上滑回桌面与上滑停顿多任务均流畅响应；`syslog` 可见 `HOUJI-NATIVEHID: reports=...`；
   - **传感器与自动亮度**：设备旋转自动切换横竖屏无闪烁、指南针 8 字校准后指向稳定无惯性、暗/亮环境变化自动调节亮度且控制中心滑块同步联动、抬起唤醒与距离感应正常（`syslog` 可见 `suid=11111111` 与 `Houji DeviceMotion`）；
   - **实体按键**：息屏下单按电源键立刻亮屏，音量 +/- 键实时联动系统音量条；
   - **存储统计**：「设置 → 通用 → 关于本机」与「iPhone 储存空间」容量正常显示且重启后应用与设置持久保留。

---

## 五、常见故障与排错

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| 开机后电脑完全识别不到 Apple USB 设备 | 若停在白苹果，通常是 `lockdownd` / `SpringBoard` 被阻塞（例如无扩展时开了 `coachz-baseband = 1`），导致 `USBDeviceConfiguration.bundle` 未触发 `XDCI_POWER_ON`；若已进桌面仍无 USB，检查线材或换 USB 2.0/3.0 接口 | 排查 `board.toml` 洁净室默认项（`coachz-baseband = 0`、无 `houji-sapd=1`），确认 `usb=1` 与 `houji-usb3-off=0` 未被覆盖 |
| 全面屏边缘右滑返回或底部上滑手势无响应 | 打包时未执行 `patch-22g100-edge-latch.py` 或未使用最新一键打包流水线 | 核对 `prelink.log` 中出现 `[houji-prelink 3/4] 22G100 Edge-Latch patch` 且输出 `PASS:` |
| 物理按键失效或与手电筒/马达互相干扰 | 旧版本驱动并发访问 PMIC SPMI 总线未加锁 | 确认使用包含共享 `houji_spmi_lock()` 的最新 `HoujiPmicButtons.cpp` 与 `HoujiTorch.cpp` |
| 重启后数据丢失或无法挂载用户分区 | 更换了 `unique_chip_id` 或误用 `--init-data` 覆盖了原有 `data-22G100-100g.dbr` | 恢复原备份的 `data-22G100-100g.dbr` 与最初的 `unique_chip_id` 重新打包 |
| 内核早期崩溃需提取 UFS 持久化日志 | `houji_log_ms=5000` 每 5 秒将内核日志落盘至 `sda34` 尾部 32 MiB | 进入 TWRP 后通过 `adb` 读取 `sda34` 尾部 32 MiB 原始区段即可查看完整内核启动/崩溃记录 |
