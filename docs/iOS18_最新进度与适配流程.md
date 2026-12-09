# Xiaomi 14 (`houji`, SM8650) iOS 18.6.2 (`22G100`, `arm64e`) + NativeMetal — 最新进度与适配流程

> **更新日期**：2026-12-09  
> **阶段里程碑**：**Milestone 1 达成 — `boot37`（CI `#37`, commit `8f9fc68` + `profile.toml` 完整 ADT）真机零 Panic 启动进入 iOS 18.6.2 交互式锁屏与桌面！**  
> **目标平台**：Xiaomi 14 (`houji`, Snapdragon 8 Gen 3 SM8650 / Adreno 750 `0x43051401`)  
> **供体镜像**：`iPhone15,2`（`D73AP`, iPhone 14 Pro, 原生灵动岛）**iOS 18.6.2 (`22G100`, `arm64e`)**，内核基于 **`xnu-11417.140.69` (`Darwin 24.6.0`)**  
> **图形栈**：**`UniXNU/NativeMetal`**（原生 Metal 3.2 / AIR 2.7 → Adreno 750，彻底告别 iOS 16 的 MoltenVK/Turnip 翻译层）  
> **当前唯一真机验证归档基线**：**`boot37-22G100-desktop-20261209`**
> - **真机实测结果（`boot37`, 连续交互运行 `325.1 s`，到期通过 PSCI `SYSTEM_RESET` + `misc` BCB 自动安全返回 TWRP）**：
>   - **零 Kernel Panic、零 `vnode-limit` Jetsam（`0` 次）、零 `SpringBoard`/`backboardd` 崩溃**
>   - 纯净白苹果过渡进入**原生灵动岛锁屏与 SpringBoard 桌面**，电源键息亮屏 / 锁屏唤醒正常，触控点击交互正常
>   - **Adreno 750 + `UniXNU/NativeMetal` 真机跑通**：累计 **`3,376` 次 GPU ring submit / `47,874` ring words / `14.5 s` GPU busy / 903 MHz TURBO boost（`atMax-ms=147`）/`fail=0 inv=0`**
>   - **零手工热补丁**：CI `#37` (`8f9fc68`) 85/85 个 XNU 补丁全部干净应用，prelink 产物 `unresolved=0, stubbed=0`
>   - **存储与根文件系统**：UFS 4.0 独立 `sda34` (`ios18`, `122,070 MiB`) 分区三卷完整落地（`SystemOS` `4.00 GiB` + `OS` `7.59 GiB` + 持久化可写 `SHNGDATA` `100 GiB` + 尾部 `32 MiB` 日志窗口），完全零触碰 Android `sda33` (`userdata`)
> - **当前已知待推进项（下一阶段开发中）**：
>   1. **GPU 呈现帧率偏低与闪屏修复**：当前 `boot37` 下 `backboardd` 帧呈现回退到 `9 ms` 单缓冲 CPU `convertHalfRows` 拷贝，尚未打通 `fb-gpu=1` GPU blit 接管或 SM8650 `dpu-scanout=2` 硬件翻页，且未引入 `CA_DISABLE_DETACHED`。
>   2. **合入已验证的 iOS 16 `houji` 功能**：边缘手势（`houji-edge-latch.S` / `kIOHIDDigitizerEventFromEdgeTip` `0x800`）、现代 nits 背光与亮度调节（`AppleARMBacklight` + `new-backlight-architecture` + MIPI DSI `DCS 0x51`）、34 路 `D22AP` 热传感 HID 发布（`HoujiThermalSensors.cpp`）。
>   3. **外设与后台清理**：WCN7850 5G/2.4G Wi-Fi 迁移、`cameracaptured` 50 MB 反复重启屏蔽、`mobileassetd` PAC 崩溃分析、桌面锁屏壁纸与 `staged-apps=1` 排查。
> - **Git 分支 / Commit / 本地 Tag**：`ios18-arm64e-bringup` / 基线内核 `8f9fc68`（含 `profile.toml` 更新提交） / 本地 Tag **`milestone/ios18-boot37-desktop-20261209`**
> - **iOS 16.7.16 封版参考文档**：[`最新基线及适配流程.md`](file:///D:/Houji%20IOS18/docs/最新基线及适配流程.md)（历史归档，仅作对照参考）

---

## 1. Milestone 1 归档基线与校验清单（`boot37-22G100-desktop-20261209`）

### 1.1 镜像、内核、ADT、GPU Addon 与哈希清单

| 项目 | 路径 / 值 |
| :--- | :--- |
| **真机验证归档目录（Milestone 1，勿删）** | `D:\Houji IOS18\work\archive\boot37-22G100-desktop-20261209\` |
| **归档清单与哈希校验** | `ARCHIVE_MANIFEST.json` / `SHA256SUMS.txt` |
| **真机验证启动镜像（`boot37`, 300 s 自动回 TWRP）** | `houji-ios18-22G100-boot37.img`（`186,447,872` B，SHA256 `28d704b4455874fa94dcc6ec29a8d6695f9fa9c809a44079e5e6564e99fa5183`） |
| **CI 原始内核（CI Run `#37`, commit `8f9fc68`）** | `mach.development.run37.arm64e`（`24,957,200` B，SHA256 `b7a9e7f7d298e518d879dc7da6d8028edb3d189efb59ea4b73572c897967befa`） |
| **Prelink 成品内核（含 4K AMFI 补丁，零手工热补丁）** | `kernel-22G100-boot33-amfi4k.macho`（`75,595,776` B，SHA256 `a6e97f6ac27bd5aa1f3f873d093b90be9b5b9ce46807fb00b631e49ed8899895`，`unresolved=0, stubbed=0`） |
| **CI 原始 ADT / `boot37` 验证 ADT** | 原始：`houji-ios18-run37.adt`（`14,768` B，SHA256 `26612a72fda93398551774f114d5a4bca2d652fde04eb0a0c6c06e6523829375`）<br>验证：`houji-ios18-boot37.adt`（`15,180` B，SHA256 `b4d8566feba4bbea546d892ced0099e32d0f1470080d64695622f6cbcbfc6144`，含 `/buttons`、`home-button-type=2`、正版 `D73AP` `/product/product-id`、`kern.maxvnodes=66560`、`sleep-disabled=1`） |
| **NativeMetal GPU Addon (`NGPUADD2`)** | `houji-ios18-nativemetal.gpuaddon`（`2,819,160` B，SHA256 `ec761662c2a57e41eb80d3deb4184190ff9984a009fcea3fe831149a1e6dfa42`）<br>`NativeAdrenoMetal`（`arm64e-apple-ios18.0`, Adreno 750 `0x43051401`）：`14,782,352` B / SHA256 `667cd1e0df9d1c7c4a1b5ef5433c7a3ab73342ee3ee3cb0f8148ca0a1b3d01cd` / CDHash `53b02e6ad1c60d26dd2e7d6d8e9fef8508067fd2` |
| **External TrustCache Bundle** | `trustcache-22G100-boot28.bundle`（`81,092` B，SHA256 `0ee92b138fbda2d0908907ebc3a555bcab2988149664600622d88daa05e9ec0b`，4 个外部模块，含官方静态/Cryptex TrustCache + `NativeAdrenoMetal` CDHash） |
| **可写 Data 卷种子 (`100 GiB` APFS `Data`)** | `data-22G100-100g.dbr`（`1,134,720` B，SHA256 `c0380169b4bce59605083ddaabc1862500eb0edddbad7ec6025377eaa4c26467`），UUID `E80F01DE-FB27-4FBF-B5BB-BD86AFB4E0CB` |
| **机上 `sda34` (`ios18`) 三卷布局** | `SHNGROOT` 头部 + `SystemOS`（`4.00 GiB`，UUID `BDC4F014-F4BA-4C71-A162-A287DA994C2A`）+ `OS`（`7.59 GiB`，UUID `310CE5D1-07CB-493B-9872-12749DCF1069`）+ 持久化可写 `SHNGDATA`（`100 GiB`）+ 尾部 `32 MiB` 日志窗口（`lba=64040704..64048895`） |
| **真机验证日志（`boot37`, 325.1 s）** | `boot37-console.log`（`121,431` B，SHA256 `ddf9b4d6f4b67d885e163da030b407a31204b0899d21020a2cf19643d9bfa5b1`）<br>`boot37-msgbuf.log`（`132,127` B，SHA256 `90af02feabb3dc13dd28c7dd2e21a330134029f4395598489aec0ebb9afdbadc`） |
| **UEFI 基础配置** | 3 项纯净菜单（`iOS 18.6.2 (22G100 arm64e)` / `Reboot` / `Shutdown`），`timeout = 5`，CRC 锁定 `EXPECTED_CRC`，`boot-args` 含 `houji-bcb=recovery houji-autoreboot=300` |

---

### 1.2 iOS 18.6.2 (`22G100`) 从零到进桌面的完整演进记录

| 阶段 / 轮次 | 核心问题 / 突破 | 关键改动与真机验证结果 |
| :--- | :--- | :--- |
| **Phase 0：EL1 PAC 硬件探针** | 确认 SM8650 QHEE 是否放开 `arm64e` 指针认证（PAC） | 编写独立只读 EL1 探针并在真机实测通过：`ID_AA64ISAR1/2`、`APIAKey..APGAKey` 与 `PACIA/AUTIA` 全开，**零硬件阻断**，确认小米 14 可直奔 `arm64e` iOS 18 |
| **Phase 1：仓库、供体、CI 与 `NativeMetal` 交叉编译** | 建立独立 `houji-ios18` 分支与 `xnu-11417` + `iPhone15,2 22G100` 工具链 | 搭建 `ios18-arm64e-bringup` 与 GitHub Actions；解密 `22G100` `OS`/`SystemOS` DMG 并部署至独立 `sda34` (`ios18`)；修复 `NativeMetal`（Rust PAC rewrite CFG 菱形尾调用 + iOS 18.5 SDK `objc_msgSend` 适配）产出 `arm64e` `NativeAdrenoMetal` |
| **Phase 2：`boot1` → `boot18` 内核冷启动与 `IOHID`/`Fileset` 适配** | 解决 `arm64e` `DEVELOPMENT` fileset 体积、weak-def 链式导入、`IOHIDDevice` 22G100 vtable 槽位、UEFI `initrd` 与无人值守重启 | 精简 `xnupost`/`dtrace`/`nfs`；对齐 `IOHIDDevice` `22G100` 虚表偏移；修复 `unixnu.toml` `initrd` 键名以加载 `PackedRAMDisk`；打通 `houji-bcb=recovery` + `houji-autoreboot` + `logwin` 全自动无人值守测试闭环 |
| **Phase 3：`boot20` → `boot28` 存储顺序、`NativeMetal` 加载与 `SystemOS` 联合挂载** | `NativeUfs` 时序竞态、`SystemOS` 与 `OS` 根卷身份分裂导致 `CoreServices`/`FSNode.isSecuredSystemContent` 崩溃 | 先启动 `NativeUfs` 再启动显示/GPU/触控；移植 `native-union-one-volume.patch` 与 `offline-owner-systemos-mount.patch`；在 `boot28` 实现 `NativeAdrenoMetal` 首次挂载并成功向 Adreno 750 提交命令缓冲 |
| **`boot29` → `boot30`** | `SHNGDATA` 清头未带 `data-reset=1` 导致 `disk2: device is not ready` | 明确 `NativeRamBlock` `isBig` 规则：清头后必须带 `data-reset=1` 首次格式化；`boot30` 顺利初始化 `SHNGDATA`（326 MiB, 900+ APFS tx），`lsd`/`installd` 零崩溃注册系统应用 |
| **`boot31` → `boot32`** | `2,308` 次 `vnode-limit` Jetsam 杀进程风暴 | ADT `/defaults` 补齐 `kern.maxvnodes = 66560` + `-no_vnode_jetsam`，`vnode` 杀进程从 **`2,308 → 0`**，PID 从 `2,663` 回落至 `317`，12+ 合成帧稳定输出 |
| **CI `#37` (`8f9fc68`) → `boot33`** | 消除所有手工热补丁；修复 GPU/half-float 帧未释放背光 `gBlBootHold` | 修复 `cache_mount->mnt_flag & MNT_UNION`；在 `native_legacy_copy_timing_observed` 与 `native_legacy_gpu_offer` 释放 `houji_panel_boot_ui_ready()`；**首次真机亮白苹果并进入原生灵动岛锁屏**，电源键息亮屏与灵动岛点击生效 |
| **`boot34` → `boot36` → `boot37`（Milestone 1 收官）** | 修复锁屏交互手势依赖的 ADT 属性与 `Idle Sleep` Panic | 定位并规避 `make-adt.py --data-ramdisk` 触发 `Compromised Data` 与 `udid-version=2` 早期卡死；补齐 `/buttons`（`home-button-type=2`）、正版 `D73AP` `/product/product-id` 与 `/defaults/sleep-disabled=1`（根除 `IOCPUSleepKernel` panic）；**`boot37` 实机交互运行 `325.1 s` 零 Panic、零 UI 崩溃、3,376 次 NativeMetal 提交，顺利进入桌面并自动回 TWRP！** |

---

### 1.3 当前各子系统状态矩阵（截至 `boot37`）

| 子系统 / 功能 | 当前状态 | `boot37` 实测结论与下一步计划 |
| :--- | :---: | :--- |
| **8 核 SMP + `arm64e` PAC + PSCI + 无人值守 BCB/日志窗** | ✅ **已验证** | `cpus=8` 全开，`houji-bcb=recovery` + `houji-autoreboot` + 32 MiB `logwin` 100% 可靠 |
| **UFS 4.0 三卷存储（`SystemOS` + `OS` + `100 GiB` 持久化 `Data`）** | ✅ **已验证** | UFS Auto-Hibern8 `AHIT=0x0c0f` 生效，`SHNGDATA` 跨重启持久化（次启约 ~55 s 进锁屏），零触碰 Android `sda33` |
| **Adreno 750 GMU/IFPC + 12 档 GPU DVFS + `UniXNU/NativeMetal`** | ⚠️ **已跑通，待优化呈现** | 3,376 次提交 `fail=0 inv=0`，903 MHz TURBO 与硬件 IFPC 生效；但当前合成输出回落 9 ms 单缓冲 CPU 拷贝，导致**帧率偏低且闪屏**，为下一轮第一优先级 |
| **显示栈与 OLED 电源管理（`HoujiPanelPower` / `DCS 0x28/0x29`）** | ⚠️ **基础可用，待合入背光** | 白苹果启动、息亮屏与电源键唤醒正常；尚未暴露 `AppleARMBacklight` + `new-backlight-architecture` 亮度调节接口 |
| **S3910 原生触控 + PMIC 按键** | ⚠️ **点击可用，缺边缘手势** | 灵动岛、应用点击与电源键正常；尚未移植 iOS 16 `houji-edge-latch.S`（`kIOHIDDigitizerEventFromEdgeTip` `0x800`）导致底部上滑 / 右上角控制中心手势未触发 |
| **SM8650 4 域 CPU DVFS + 34 路 TSENS/LMH 温控 + USB30 关电** | ⚠️ **内核生效，缺 HID 发布** | 4 域 EPSS 调频、TSENS 限频与 `USB30_PRIM` 关电已运行；待移植 `HoujiThermalSensors.cpp` 打通 `hid-pub=1` |
| **WCN7850 5G/2.4G Wi-Fi** | 🔜 **待移植** | 已在 iOS 16 `p3x-12` 彻底跑通并验证满功率与熄屏 PS，后续整体迁入 `houji-ios18` |
| **桌面壁纸 / `cameracaptured` / `mobileassetd` / `staged-apps`** | 🔜 **待治理** | `cameracaptured` 每 8 s 因 50 MB 水位重启（可禁用 job）；`mobileassetd` 周期被杀；待检查锁屏/桌面黑色背景根因 |

---

## 2. 环境、目录结构与磁盘布局

### 2.1 硬件、VM 与仓库信息

- **测试设备**：Xiaomi 14 (`houji`, SM8650 `PINEAPPLE-1-AB` / Adreno 750 `0x43051401`)，ADB/Fastboot 序列号 **`6db6a436`**
- **Windows 工作区**：`D:\Houji IOS18\`
  - `ADB` / `Fastboot`：`D:\Houji IOS18\bin\platform-tools\{adb,fastboot}.exe`
  - 无人值守引导脚本：`D:\Houji IOS18\scripts\run-unattended-ios18.py`
  - 日志拉取脚本：`D:\Houji IOS18\scripts\pull-ios18-logs.py`
- **Ubuntu 编译/打包 VM**：
  - SSH 目标：`yun@192.168.192.128`（私钥：`C:\Users\Administrator\.ssh\codex_ubuntu_ed25519`）
  - iOS 18 代码仓库：`/home/yun/houji-ios18-work/houji-ios18`（分支 **`ios18-arm64e-bringup`**，推送使用 `GIT_SSH=/home/yun/.ssh/github-ssh-port22`）
  - Prelink / 打包工作目录：`/home/yun/houji-ios18-work/prelink-work`
  - 只读上游与参考源码（**严禁修改**）：
    - `/home/yun/wifi-fix-work`（iOS 16.7.16 `p3x-12` 生产参考）
    - `/home/yun/houji-ios18-work/UniXNU`（上游 UniXNU）
    - `/home/yun/houji-ios18-work/xnu-11417`（原生 XNU 源码，用于 `git apply --check`）
    - `/home/yun/uefi-houji-repo`（UEFI 参考）
- **GitHub 仓库与凭据**：
  - 仓库：`https://github.com/Kizashi3/UniXNU-houji`（仅托管源码与 CI；**严禁上传任何二进制产物或 Release**）
  - 只读 API Token（**严禁打印或写入日志**）：`C:\Users\Administrator\.github_houji_token`

### 2.2 手机 UFS 分区与 `sda34` (`ios18`) 内部布局

| 分区 / 区域 | LBA / 容量 | 用途与保护规则 |
| :--- | :--- | :--- |
| `sda1..sda32`（含 `misc` `lba=1024..2047`） | 原厂分区 | **只读禁刷**；仅允许写入 `misc` 标准 Android BCB 字节 `0..63`（保留 `64..4095`） |
| `sda33` (`userdata`) | `119,291 MiB` | Android 分区，**严禁触碰** |
| **`sda34` (`ios18`)** | `lba=32798976..64048895`（`122,070 MiB`） | iOS 18 专属分区：<br>1. `SHNGROOT` 元数据头 + `SystemOS`（`4.00 GiB`）+ `OS`（`7.59 GiB`）<br>2. `SHNGDATA` 持久化可写 `Data` 卷（`100 GiB`，`26,214,400` 4K 块）<br>3. 尾部 `32 MiB` 内核控制台/msgbuf 环形日志窗（`lba=64040704`, `8,192` 4K 块） |

---

## 3. 端到端适配、CI 构建、打包与无人值守测试流程

### 3.1 修改代码并本地验补丁（VM）

所有 XNU 补丁位于 `/home/yun/houji-ios18-work/houji-ios18/patches/xnu-11417/`（按 `series` 顺序应用），`houji` 原生驱动位于 `drivers/`。**推送前必须在 pristine `xnu-11417` 上逐条验证补丁 100% 干净应用**：

```bash
cd /home/yun/houji-ios18-work/xnu-11417
git checkout -- . && git clean -fd
while IFS= read -r p; do
  [ -z "$p" ] || [[ "$p" == \#* ]] && continue
  git apply --check "/home/yun/houji-ios18-work/houji-ios18/patches/xnu-11417/$p" || { echo "FAIL: $p"; exit 1; }
  git apply "/home/yun/houji-ios18-work/houji-ios18/patches/xnu-11417/$p"
done < /home/yun/houji-ios18-work/houji-ios18/patches/xnu-11417/series
git checkout -- . && git clean -fd
```

### 3.2 推送 GitHub 触发 CI 并下载内核产物

```bash
# 1. VM 上提交并推送分支（使用 22 端口 SSH wrapper）
cd /home/yun/houji-ios18-work/houji-ios18
GIT_SSH=/home/yun/.ssh/github-ssh-port22 git push origin ios18-arm64e-bringup
```

等待 GitHub Actions `houji-ios18` workflow 运行至 `completed/success` 后，从 Windows 通过只读 API Token 下载 `kernel` 产物（注意重定向到 Azure Blob SAS URL 时需剥离 `Authorization` 请求头避免 HTTP 401），并将 `mach.development.arm64e` 与 `houji-ios18.adt` 传至 VM `/home/yun/houji-ios18-work/prelink-work/`。

### 3.3 Prelink（含 4K AMFI 补丁）与生成 `boot.img`（VM）

1. **执行 Prelink**：基于供体 `22G100` `kernelcache` 与 CI 产出的 `mach.development.run<N>.arm64e` 生成 `kernel-22G100-<ROUND>-amfi4k.macho`，确认 `unresolved=0, stubbed=0`。
2. **打包 `boot.img`**：通过 `/home/yun/houji-ios18-work/houji-ios18/scripts/make-houji-ios18-bootimg.py` 打包（自动注入 `PackedRAMDisk`、`GpuAddon`、`TrustCache`、`ADT`、`unixnu.toml` 并求解 `EXPECTED_CRC`）。
3. **关键打包红线**：
   - 保持 `timeout = 5` 与 3 项纯净 UEFI 菜单（`ios18` / `reset` / `shutdown`）。
   - **始终保留** `houji-bcb=recovery houji-autoreboot=<秒数>`（当前未刷入 Android，严禁关闭自动重启或清空 `misc` BCB）。
   - 仅当修改或重刷了 `SHNGDATA` 种子头部时，才在首启单次加上 `data-reset=1`，随后轮次务必去掉以保留持久化数据。

### 3.4 无人值守真机测试与日志拉取（Windows）

手机处于 TWRP Recovery 时，直接运行无人值守测试脚本（内部自动确认 `misc` BCB、`adb reboot bootloader`、`fastboot set_active a`、`fastboot boot <img_path>`、等待自动回 TWRP 并拉取双日志）：

```powershell
python "D:\Houji IOS18\scripts\run-unattended-ios18.py" boot<N> "D:\Houji IOS18\work\uefi\houji-ios18-22G100-boot<N>.img" 360
```

如需手动拉取日志（TWRP 状态下）：

```powershell
python "D:\Houji IOS18\scripts\pull-ios18-logs.py" boot<N>
```

如需手动纯内存引导（**严禁 `fastboot flash`**）：

```powershell
& "D:\Houji IOS18\bin\platform-tools\adb.exe" -s 6db6a436 reboot bootloader
& "D:\Houji IOS18\bin\platform-tools\fastboot.exe" -s 6db6a436 set_active a
& "D:\Houji IOS18\bin\platform-tools\fastboot.exe" -s 6db6a436 boot "D:\Houji IOS18\work\archive\boot37-22G100-desktop-20261209\houji-ios18-22G100-boot37.img"
```

---

## 4. 关键红线与踩坑经验汇总（iOS 18.6.2 必读）

1. **严禁 `fastboot flash` 任何分区**：永远先 `fastboot set_active a`，只执行 RAM-only `fastboot boot`。
2. **保留 `misc` BCB 与 `houji-autoreboot`**：Android 尚未刷入，所有测试镜像必须带 `houji-bcb=recovery houji-autoreboot=<sec>`，确保无论正常超时还是发生 Panic 都能自动回到 TWRP。
3. **ADT 制作三大红线**：
   - 使用 `make-houji-ios18-bootimg.py` 打包时，**严禁**对 `make-adt.py` 传递 `--data-ramdisk --gpu-addon`，否则 `/chosen/memory-map` 与 `PackedRAMDisk` 冲突触发 `DARWINBOOT: boot refused: Compromised Data`。
   - **严禁**向 `/product` 写入 `udid-version = 2`（会引发 `NativeUfs` 之前早期卡死）。
   - 修改本地 ADT 时务必保留 CI 注入的 `/device-tree/pram` 与 `/arm-io/intc`（`AAPL,phandle`、`#redistributor-regions`），并包含 `/defaults` 必选项：`vmm-present = 1`、`kern.maxvnodes = 66560`、`sleep-disabled = 1`。
4. **`NativeRamBlock` (`SHNGDATA`) 规则**：`isBig` 模式下清零 `SHNGDATA` 头部后必须带 `data-reset=1` 启动一次，否则处于只读 `Kept` 状态并报 `disk2: device is not ready (errno 16)`。
5. **只读保护与安全合规**：严禁修改 `D:\Houji-IOS16`、`/home/yun/wifi-fix-work`、`/home/yun/uefi-houji-repo`、`codex/houji-m2v-120hz` 与 Android `sda33`；严禁向 GitHub 上传任何二进制或打印 Token/SSH 私钥。
