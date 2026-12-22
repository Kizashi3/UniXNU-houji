# 存储、USB 设备栈、触控与输入子系统

## 一、UFS 4.0 与持久化 APFS 存储（`drivers/NativeUfs/` + `patches/drivers/RamBlock/`）

- **高性能 UFS 4.0 驱动（`NativeUfs.cpp`, `SmmuTakeover.h`, `CompletionWait.h`）**：
  - SM8650 UFS 4.0 HS-G5 2-Lane，32 槽位并发 SCSI 队列 + GIC SPI 265 中断唤醒；
  - SMMU Stage-1 一致性映射（WB-IS）与零拷贝 PRDT 直接 DMA；
  - 配套 `patches/drivers/RamBlock/houji-ramblock-perf.patch` 扩展 `RamBlock` 并发暂存池与块合并读写上限。
- **分区布局（独立 `sda34` `ios18` 分区）**：
  - 原厂 HyperOS `userdata`（`sda33`）与出厂底层分区完全隔离只读；
  - `sda34` 承载 `SHNGROOT`（只读 `SystemOS` + `OS`）、持久化可写 `100 GiB` APFS `SHNGDATA` 用户卷以及尾部 `32 MiB` 内核日志环形窗口。
  - `HoujiKeyStore.cpp` 衔接 `AppleKeyStore`（当前配合免密启动标志 `aks-sls=3`）。

## 二、SM8650 原生 USB 设备栈与远程诊断（`drivers/HoujiUsb/`）

- **DWC3 控制器与物理层（`HoujiUsbDwc3.cpp`, `HoujiUsbProbe.cpp`, `QcomEusb2Phy.h`, `QcomQmpUsb3.h`）**：
  - 完整初始化 SM8650 DWC3 控制器、APPS SMMU 独立上下文、RPMh 电源轨、PM8550B eUSB2 中继器及 QMP USB 3.2 Combo PHY；
  - 精确子类化 22G100 `AppleUSBXDCI` 并联结 `AppleUSBDeviceMux`，标准枚举为 Apple USB 复合设备（`usbmuxd` / `lockdownd` 配对与 syslog 拉取）。
- **低开销远程诊断服务（`HoujiUsbRemote.c`）**：
  - 在内核通过 BSD `kpi_socket` 暴露本地回环调试端口，经 USB `usbmuxd` 转发至宿主机，支持无损截屏、低开销实时画面预览与触控事件注入（与物理触控互斥共存）。

## 三、S3910 触控、实体按键与键盘布局（`drivers/HoujiDisplayHid/` + `userland/`）

- **原生多点触控（`HoujiTouchSpi.cpp`, `HoujiNativeTouch.cpp`）**：驱动 S3910 SPI 触控控制器，配合 22G100 边缘锁存补丁支持全屏返回、底部回桌面与多任务手势。
- **实体按键与快速唤醒（`HoujiPmicButtons.cpp`）**：基于共享 `houji_spmi_lock()` 串行互斥访问 PMIC SPMI 总线，避免与手电筒/线性马达并发冲突；缩短息屏轮询周期并联动大核早唤醒提示，实现单次点按电源键快速亮屏。
- **键盘几何适配（`userland/HoujiKeyboardGeometry.mm`）**：针对 Xiaomi 14 逻辑宽度完成系统与第三方应用键盘视图的统一居中与宽度校准，同时承接手电筒与触觉时钟的用户态桥接。
