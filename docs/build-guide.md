# 构建与打包指南（iOS 18.6.2 / `22G100`, `arm64e`）

本文档说明如何基于本仓库源码与补丁，在 macOS 主机上从零构建并打包 **Xiaomi 14（`houji`，SM8650）** 的 iOS 18.6.2 启动镜像。

> 开始前请务必阅读 [合规与分发规范](compliance-and-redistribution.md)，确认所有专有固件、Apple IPSW 资产与个人凭证仅存放于本地忽略目录，严禁提交至 Git 仓库或公开发布。

---

## 1. 上游基线与固定版本

| 组件 | 仓库 / 来源 | 固定基线 |
| :--- | :--- | :--- |
| **构建框架** | `UniXNU/UniXNU` | `0ae5817064e64896e2bdb1b73ec5bbce6d7d68ff` |
| **内核源码** | Apple OSS `xnu-11417.140.69`（Darwin 24.6.0） | 由 `./unixnu fetch` 按 `profiles/os/ios-18.6.2-22G100/profile.toml` 拉取 |
| **原生 Metal 渲染栈** | `UniXNU/NativeMetal` | `24d15979cf470f90b312c2c5db42f41a80638e0b` + `patches/drivers/NativeMetal/*.patch` |
| **供体系统** | Apple 官方 `iPhone15,2_18.6.2_22G100_Restore.ipsw` | 见 `proprietary-files.txt` |
| **原厂硬件固件** | Xiaomi 14 原厂 HyperOS 固件包 + `linux-firmware` | 见 `board.toml` 与 `proprietary-files.txt` |

---

## 2. 构建主机环境准备

推荐环境：**macOS 14/15 + Xcode 16.x（含 iPhoneOS 18 SDK）**，并安装以下工具：

- Python 3.12+（需安装 `pyfatfs`）
- LLVM 工具链（`llvm-objcopy`、`lld`）
- `dtc`、`unifdef`、`cmake`、`ninja`、`bison`、`glslang`、`go`（用于 `tools/sapd`）
- Rust 工具链（含 `arm64e-apple-ios` 目标，用于编译 `UniXNU/NativeMetal`）
- `ipsw` CLI（用于按需提取并解密 22G100 DMG/KernelCache/TrustCache）

---

## 3. 提取外部专有输入（仅保留于本地 `.cache/firmware/`）

按 [proprietary-files.txt](../proprietary-files.txt) 在本地准备以下输入文件（均被 `.gitignore` 忽略）：

1. **Adreno 750 GPU 固件**（`.cache/firmware/gpu/`）：`gmu_gen70900.bin`、`gen70900_sqe.fw`、`gen70900_aqe.fw`、`gen70900_zap.mbn`（可通过 `scripts/download-houji-firmware.py` 与 `scripts/extract-houji-firmware.py` 从官方固件流式提取）。
2. **WCN7850 Wi-Fi 与蓝牙固件**：从原厂 `/vendor/firmware_mnt/image/kiwi/` 提取 `amss20.bin`、`regdb.bin`、`bdwlan.e*`、`phy_ucode20.elf` 并本地封装为 `houji-wcn7850.gwfw`；从原厂 `bluetooth.img` 提取 `hmtbtfw20.tlv`、`hmtnv20.bin` 至 `.cache/firmware/bluetooth/`（可由 `scripts/extract-houji-firmware.py` 自动提取并校验）。
3. **Iris33 视频固件**：从原厂 `/vendor/firmware/vpu33_4v.mbn` 提取供 Stage 4b 只读段嵌入。
4. **iOS 18.6.2 (`22G100`) 供体资产**：从官方 `iPhone15,2_18.6.2_22G100_Restore.ipsw` 本地提取 `kernelcache.release.iphone15`（及解压后的 `arm64e` Mach-O）、`DeviceTree.d73ap.im4p`、三枚 TrustCache 与解密后的 OS / SystemOS DMG。

---

## 4. 编译 XNU 内核与板级驱动

### 4.1 配置并拉取 Apple 开源组件

```bash
# 假设当前工作目录包含 ./UniXNU 与 ./device（本仓库）
rm -rf UniXNU/profiles/os/ios-18.6.2-22G100
cp -a device/profiles/os/ios-18.6.2-22G100 UniXNU/profiles/os/ios-18.6.2-22G100
cp -f device/patches/xnuprelink/fileset-*-symbols.json UniXNU/kits/XnuPrelink/fixtures/
for p in device/patches/xnuprelink/*.patch; do
  git -C UniXNU/kits/XnuPrelink apply "$PWD/$p"
done

cd UniXNU
./unixnu defconfig -D ../device houji_ios18_defconfig
./unixnu fetch -D ../device xnu libplatform libdispatch AvailabilityVersions libpthread corecrypto-2023 IOStorageFamily IOHIDFamily
```

### 4.2 构建驱动归档与内核

`board.toml` 自动调度所有板级静态库（`ArmDTPlatform`、`ArmCpu`、`libpthread`、`NativeUfs`/`RamBlock`/`ADSP`/`Baseband`/`Audio`/`Torch`/`Haptics`/`HoujiBluetooth`、`HoujiDisplayHid`/`GopFramebuffer`/`HoujiDpu10Backend`、`HoujiGpu`/`Adreno740`、`HoujiUsb`、`HoujiIris`）并按 `patches/xnu-11417/series` 补丁序列编译 `xnu-11417.140.69`：

```bash
./unixnu build kernel -D ../device
```

各子模块补丁（`patches/drivers/Adreno740/*.patch`、`patches/drivers/GopFramebuffer/*.patch`、`patches/drivers/RamBlock/*.patch`）会在驱动构建阶段自动幂等应用。

若首次执行 `XnuPrelink`，需生成一次 `xnu-11417.140.69` RELEASE LTO 参考内核镜像（`mach.release.bcm2837.unstripped.noctf`），之后长期复用即可。

---

## 5. 编译 `NativeMetal` V2 用户态渲染插件与离线着色器种子

### 5.1 编译 `NativeAdrenoMetal.bundle`（4 KiB 页 `arm64e`）

```bash
python3 device/scripts/build-houji-nativemetal.py \
  --unixnu "$PWD/UniXNU" \
  --source "$PWD/NativeMetal" \
  --pagesize 4096 \
  --out "$PWD/work/out-nm/NativeAdrenoMetal.bundle"
```

该脚本自动完成：
1. 安装 `patches/mesa/*.patch`（Adreno IR3 编译器优化）与 `patches/unixnu/` iOS 18 构建支持；
2. 对 `UniXNU/NativeMetal` 应用 `patches/drivers/NativeMetal/0001..0007` 补丁序列；
3. 编译 4 KiB 页签名的 `arm64e` `NativeAdrenoMetal.bundle`（启用 Fat LTO）。

### 5.2 生成本地离线着色器种子包（可选，强烈推荐）

在挂载本地解密后的 `22G100` 供体根文件系统后，可离线预编译系统 UI、Apple 地图与动态壁纸的 `.metallib` 为 Adreno 750 `air-cache.nmpack`（可大幅消除冷启动着色器编译卡顿）：

```bash
UNIXNU_DIR="$PWD/UniXNU" \
NATIVE_METAL_DIR="$PWD/UniXNU/build/houji-nativemetal-src" \
IOS18_DONOR_ROOT="/path/to/mounted/donor-22G100" \
AIR_SEED_OUT="$PWD/work/air-seed" \
python3 device/scripts/build-houji-air-seed.py
```

随后通过 `--seed-pack "$PWD/work/air-seed/air-cache.nmpack"` 传入 `build-houji-nativemetal.py` 自动嵌入并执行 4 KiB 重签。

---

## 6. 编译配套用户态组件

- **键盘几何 / 手电筒 / 触觉时钟、GPS 与蓝牙适配库**：由 `scripts/build-houji-runtime.py` 自动编译并 4 KiB ad-hoc 签名 `userland/HoujiKeyboardGeometry.mm`、`userland/HoujiLocationEureka.c`、`userland/HoujiBlueTool.c`、`userland/HoujiBtType0.c` 及 `scripts/patch-22G100-bluetoothd.py` 生成的 Type0 `bluetoothd`。
- **CoreAudio 音频与线性马达 HAL 插件**：运行 `python3 tools/audio/build-houji-audio-hal.py` 生成 `HoujiAudio.driver`。
- **账号与端侧解密工具**（可选）：运行 `bash tools/sapd/build-macos-ios.sh` 编译 `sapd-ios`、`redwood_anisetted` 与 `libhouji-mescal.dylib`。
- **100 GiB APFS Data 种子**：通过 `UniXNU/scripts/make-data-seed.py` 本地生成 `data-22G100-100g.dbr`。

将上述用户态组件打包为 `NGPUADD2` 插件包（`houji-ios18-p1-nativemetal-v2.gpuaddon`）并把对应 SHA-256 CDHash 注册到外部 TrustCache Bundle（`trustcache-22G100-p1-nativemetal-v2.bundle`）。

---

## 7. 规范 5 阶段镜像打包

使用 `scripts/pack-ios18-boot.py` 串联并硬校验全部打包步骤：

```bash
python3 device/scripts/pack-ios18-boot.py \
  --tag release-22G100 \
  --mach "$PWD/UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/kernel/kernel.macho" \
  --work "$PWD/work/prelink-assets" \
  --donor "$PWD/work/donor-22G100" \
  --darwinboot "$PWD/work/uefi-darwinboot"
```

打包流程依次执行并校验：
1. **34-root `XnuPrelink`**：零未解析符号、零桩函数；
2. **4K AMFI 栈保护与 CoreTrust 补丁**（`scripts/patch-22G100-4k-amfi.py`）；
3. **22G100 全面屏边缘手势锁存补丁**（`scripts/patch-22g100-edge-latch.py`）；
4. **固件段嵌入**：`__WIFI_FW`（WCN7850）、`__IRIS_FW`（Iris33 VPU3.3）以及可选本机私有 `--fp-seed`（`__FP_SEED`，严禁外传）；
5. **UEFI 启动镜像封装**（`scripts/make-houji-ios18-bootimg.py` + Payload CRC 校验）。

---

## 8. 设备启动方式

### 方式 A：纯内存临时启动（推荐用于开发与测试）

不写入任何原厂启动分区，重启即可恢复原厂系统：

```bash
fastboot boot houji-ios18-22G100-<tag>.img
```

### 方式 B：SharkyBoot 独立双系统冷启

通过独立 ESP 分区（`sda35` / `unixnu_esp`）与 `uefi/sharkyboot/` 提供的 `SharkyBootDxe` 双系统菜单，可在保留原厂 HyperOS 的前提下脱离电脑独立启动 iOS 18.6.2、HyperOS、Recovery 或 Fastboot。详参见 [modules/boot-and-uefi.md](modules/boot-and-uefi.md)。

---

## 9. 标准一键出包（`scripts/package.sh` + `board.toml`）

> 完整的环境依赖清单、目录布局、分步执行流程、可选扩展及常见报错排查请直接参阅专门文档：[一键出包脚本使用指南](one-click-packaging.md)。

本仓库完整适配 UniXNU 标准一键出包配置（所有改动均仅位于本仓库，`UniXNU` 与 `Kizashi3/uefi-houji` 仅作只读检出）：

复制 `unixnu.local.toml.example` 为 `unixnu.local.toml`（已加入 `.gitignore`）并填写本机路径与 `UNIXNU_UNIQUE_CHIP_ID` 后执行：

```bash
# 第一步：一键向干净的 ../UniXNU 检出注入 iOS 18.6.2 配置、覆盖脚本与补丁（幂等可重复运行）
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU

# 第二步：检查配置与 111 项 XNU 补丁序列（不触发编译）
scripts/package.sh --no-deps --check

# 完整一键构建并打包 boot.img + payload.img + kernel.macho + package.manifest.json
# （若本机已有预编好的 SILICIUM_UEFI-arm64e.fd，可加 --fd 或在 unixnu.local.toml 中配置 fd 跳过 EDK II 重编）
UNIXNU_UNIQUE_CHIP_ID=<8位十六进制> scripts/package.sh --os ios-18.6.2-22G100 --uefi ../uefi-houji
```

> **干净环境构建要点**（已通过全隔离洁净室端到端验证）：
> - 将小米 14 原厂 `houji.dtb` 置于 `.cache/firmware/uefi/houji.dtb`（或通过 `--dtb` / `unixnu.local.toml` 指定）；
> - 将 `proprietary-files.txt` 列出的 GPU / Wi-Fi / Iris33 固件按目录放齐，其中 `gen70900_sqe.fw` 须与 `linux-firmware` 锁定 SHA-256 一致；
> - 若在 Xcode 16.2 等较旧 macOS 工具链上构建 `xnu-11417`，只需将支持 `-mach_msg2` 的 `mig`/`migcom` 与 `DriverKit-440` 版 `iig` 放在 `PATH` 前部，构建脚本会自动识别并透传给 XNU Make；
> - 产物 `payload.img` 会自动锁定为 `176 MiB` + 卷标 `HOUJIXNU` + 整卷 `CRC32 = 0x0525501f`，`boot.img` 自动按实机 v0 加载地址（`kernel @ 0x10008000`、`ramdisk @ 0xa8000000`、`tags @ 0x10000100`、`pagesize = 2048`）封包并回读校验。
> - 默认洁净室镜像以无专有扩展模式启动（未启用 `houji-sapd=1`，且 `coachz-baseband = 0`），可直接引导进入 iOS 18.6.2 桌面与 USB/Wi-Fi/GPU/音频/触控；如需启用可选的 Apple ID 中继（`sapd`）或 Stage B 蜂窝基带（`Mav22` + `compat/CommCenter`），请在本地通过 `HOUJI_EXTRA_ADDON_DIR` 提供对应资产后再按需开启 `houji-sapd=1` 或 `coachz-baseband = 1`；如需冷启着色器预热包，可设置 `HOUJI_AIR_SEED_PACK`。
