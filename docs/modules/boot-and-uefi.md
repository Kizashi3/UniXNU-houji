# 引导链与 UEFI 交接

本文档说明 Xiaomi 14（`houji` / SM8650）从 Android Bootloader（ABL）进入 Mu-Silicium UEFI、DarwinBoot 再交接至 XNU 内核的全链路架构与关键约束。

---

## 一、分层启动路径

```text
Qualcomm ABL (fastboot boot 纯内存加载)
  └─► ARM64 BootShim (352 B 重定位前缀, +0x38 魔数 "ARM\x64")
        └─► Mu-Silicium UEFI (houjiPkg: ShmBridgeDxeLA, UFSDxe, HoujiInitrdDxe)
              └─► UniXNU DarwinBoot (解析 /EFI/UniXNU/unixnu.toml)
                    ├─► 加载 kernel.macho (含 __WIFI_FW 只读段)
                    ├─► 加载 kernel.macho.adt (Apple Device Tree)
                    ├─► 加载 kernel.macho.trustcache (Static + SystemOS + AppOS + GPU Addon)
                    ├─► 加载 kernel.macho.gpuaddon (经 NativeRamBlock 暴露给内核)
                    └─► ExitBootServices → XNU _LowResetVectorBase → iOS 16 用户态
```

---

## 二、Android Boot Image 与 FAT Payload 结构

- **镜像形态**：标准 Android 启动镜像（`ANDROID!` 头部），外层 `kernel` 字段为 `BootShim + SILICIUM_UEFI.fd` 的 gzip 压缩包，外层 `ramdisk` 字段为未压缩的 FAT Payload 卷（卷标 `HOUJIESP`）。
- **整卷 CRC32 校验（`HoujiInitrdDxe`）**：UEFI 中的 `HoujiInitrdDxe` 仅在整张 FAT Payload 卷的 CRC32 精确命中编译期固定值（默认 `0x0525501f`）时才发布该卷。若直接修改卷内 `unixnu.toml` 而不重算 CRC32，启动器会退回内置菜单并报告找不到 XNU 条目。
- **GF(2) 无损修正**：[scripts/fix-payload-crc.py](../../scripts/fix-payload-crc.py) 利用 CRC32 在 GF(2) 上的线性性，求解 32×32 线性方程并仅修改 FAT 引导扇区偏移 `+67` 处的 4 字节卷序列号，从而在不改动任何文件内容与簇链的前提下精确命中目标 CRC32。

---

## 三、Apple Device Tree（ADT）与启动参数预算

### ADT 生成（`scripts/make-houji-adt.py`）

- 声明 Xiaomi 14 硬件身份（`Xiaomi-14-houji`）与兼容用户态标识（`iPhone10,3` / `d22ap` / Chip ID `0x8015` / Board ID `6`）。
- 配置 SM8650 8 核 ARM64 CPU 拓扑（MPIDR `Aff1` 编码）与 `PSCI SMC` 二级核启动接口。
- 公布原厂 `ramoops` 持久化保留内存区（物理基址 `0xA7000000`，大小 `0x400000`），供 XNU 早期日志与崩溃现场写入。
- 平台唯一种子（`unique_chip_id`）须由构建者在本机或私有环境提供，**严禁入库**。

### 启动参数 `< 1024 B` 硬上限

- DarwinBoot 向 XNU 传递的 `boot-args` 命令行缓冲区存在 **`1024` 字节硬上限**。超过该长度会导致参数截断、关键开关丢失或无法挂载根卷。
- [scripts/package-houji-m2v-image.py](../../scripts/package-houji-m2v-image.py) 与 [scripts/verify-boot-image.py](../../scripts/verify-boot-image.py) 在打包和门禁阶段均强制校验 `len(args) < 1024`。
- 核心必需启动参数类别：
  - 存储与根卷：`rd=md0`、`ufs-md=1`、`houji-bcb=recovery`
  - 显示与图形：`houji-sweet-display=1`、`houji-legacy-display=1`、`houji-extensions-bind=2`、`gpu-prime=0`
  - 签名与兼容：`amfi_get_out_of_my_way=1`
  - 诊断标识与保护：`houji-round=<tag>`、`houji-autoreboot=<0|seconds>`

---

## 四、持久化日志、UEFI 落盘与 `SHNGROOT` 介质布局

### UEFI FAT 日志与二维码标记（可选）

- 补丁位于 [patches/uefi/unixnu-efi-log-qr.patch](../../patches/uefi/unixnu-efi-log-qr.patch)，配套应用脚本为 [scripts/apply-uefi-log-qr.sh](../../scripts/apply-uefi-log-qr.sh)。
- 启用后，UEFI 启动菜单显示固定二维码标识，并将 UEFI 阶段日志实时写入可写 FAT 卷的 `\EFI\UniXNU\logs\boot.log`；若当前卷只读或写入失败，自动降级并继续正常引导。

### XNU 持久化日志与 TWRP 导出

- XNU 内核结合 `patches/xnu/dt-panic-region.patch`、`patches/xnu/native-persistent-early-log.patch`、`patches/xnu/con-ring.patch` 与 `patches/xnu/msgbuf-16m.patch`，将 `32 MiB` 保留日志窗写入持久化内存，重启进入 TWRP 后由 [scripts/twrp-export-xnu-logs.sh](../../scripts/twrp-export-xnu-logs.sh) 无损导出。

### `SHNGROOT` 双窗口存储布局

- 在 UFS `userdata` 分区的保留偏移区域采用双窗口机制：
  - `win[0]`：合并后的只读 APFS 系统根卷（`OS + Cryptex1,SystemOS + Cryptex1,AppOS`）。
  - `win[1]`：`225 GiB` 可写持久 APFS Data 卷（用户数据、配置与无线凭证持久化）。
- 日常仅通过纯内存 `fastboot boot` 切换启动镜像，不修改物理 `boot` 分区与 UFS 持久化窗口，保障随时一键回滚。

---

## 五、从零组装与 UEFI WCN7850 交接

- **WCN7850 UEFI -> XNU 交接**：完整 168 字节 v5 报告头与 10 路供电硬件表位于 [uefi/houji-wifi-handoff/](../../uefi/houji-wifi-handoff/README.md)，通过 `scripts/stage-houji-darwinboot.py` 注入 `DarwinBoot.c`。
- **完整生产级 ADT**：`scripts/make-houji-adt.py --mode full` 直接从用户自备的 20H392 `DeviceTree.d22ap.im4p` 导入 `/product` 节点并构建完整 8 核 + WCN7850 + `GpuAddon` + `ramoops` 拓扑。
- **启动参数模板与零基打包**：已验证的 `p3w-4` 完整参数固化在 [configs/unixnu.toml.template](../../configs/unixnu.toml.template)（`914 B < 1024 B`），配合 `scripts/build-houji-trustcache.py` 与 `scripts/build-houji-bootimg.py` 可不依赖任何预建基础镜像完成组装。
