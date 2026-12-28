# 内核补丁序列、34-Root XnuPrelink 与后置处理

本文档说明 **Xiaomi 14（`houji`）** 基于 Apple OSS **`xnu-11417.140.69`（Darwin 24.6.0，`arm64e`，4 KiB 页）** 的 111 项补丁管理、RELEASE LTO 参考内核自动构建、34-Root `XnuPrelink`、4K AMFI 与全面屏边缘手势后置补丁的实操与排错方法。

---

## 一、内核补丁与预链接工具链映射

| 路径 | 作用说明 |
| :--- | :--- |
| `patches/xnu-11417/series`（共 111 项） | 有序管理全部 XNU 11417 平台、调度、内存、Wi-Fi、蓝牙、基带、音频、显示与安全补丁 |
| `profiles/os/ios-18.6.2-22G100/profile.toml` | 锁定 `ios_version="18.6"`、`darwin="24.6.0"`、`xnu_version="11417.140.69"` 及 34 个供体 kext 根列表 |
| `patches/unixnu/0003-unixnu-ios18-fileset-ref-stubs.patch` | 修复上游 `build-fileset-release-reference.py`：自动探测 Darwin 兼容版 `MIG`/`MIGCOM`/`IIG`、强制开启 `XNU_KERNEL_CHAINED_FIXUPS=1`、自动 stub `houji_*`/`qcom_*` 符号并裁剪 XNU 11417 `libTightbeam.exports` |
| `patches/xnuprelink/fileset-22G100-symbols.json` | 22G100 审查符号锚点（182 个函数 + 17 个数据 KPI，跨 Xcode 16.2 / 16.4+ 确定性匹配，零 Apple 二进制） |
| `scripts/prelink-and-postprocess-houji.py` | 一键打包自动调用的后置流水线（串联 Stage 0–4c 并回写 `kernel.json` 校验摘要） |
| `scripts/patch-22G100-4k-amfi.py` | 适配 4 KiB 虚拟页 AMFI 栈保护与 CoreTrust 8 字节补丁，放行本地 ad-hoc 重签应用 |
| `scripts/patch-22g100-edge-latch.py` | 启用 22G100 全面屏边缘手势锁存路径（打包期硬断言必须打印 `PASS:`） |
| `scripts/embed-wifi-firmware.py` / `embed-iris-firmware.py` / `embed-fp-seed.py` | 将本地专有固件（及可选严格私有 FairPlay 种子）作为只读 Mach-O 段追加至最终内核 |

### 核心 `patches/xnu-11417/` 补丁分组速查

- **底层启动与 4 KiB `arm64e` PAC**：`arm64e-threaded-starts.patch`（`XNU_KERNEL_CHAINED_FIXUPS=1` 开关）、`native-4k-block-split.patch`、`native-pac-qarma-fpac.patch`、`houji-arm64e-sm8650-boot.patch`、`houji-39bit-va-t0sz25.patch`。
- **调度、内存与流畅度优化**：`houji-p3x-power-sched-storage.patch`、`zzyf-houji-amp-edge.patch`、`zzyi-houji-compositor-jetsam.patch`（壁纸/Poster/Widget `256 MB` Jetsam 下限）、`zzyj-houji-pmap-batch-wimg-civac.patch`、`zzyk-houji-boot80-perf-wallpaper-cache.patch`。
- **系统服务、存储容量与桌面**：`houji-vmm-filter-backlight-ca-env.patch`、`houji-ios18-daemon-polish.patch`、`houji-ios18-apps-and-posterboard.patch`、`zzyz6-houji-about-storage-spaceattr.patch`。
- **无线、蓝牙、基带、音频与账号**：`houji-wifi-*.patch`、`zzyz2/5/9-houji-wifi-*.patch`、`zzzb-houji-bluetooth.patch`、`zzyz4-houji-baseband-stageb.patch`、`zzzc-houji-voice-on-ap.patch`、`zzzd-houji-skywalk-nonnative-null.patch`、`zzza-houji-location-eureka.patch`、`zzyz3-houji-audio-hal-mount.patch`、`zzyz7-houji-rt-quantum-coreaudio.patch`、`zzyz-houji-sapd-optin.patch`、`zzyz8-houji-fp-seed.patch`。

---

## 二、关键内核参数说明（`board.toml`）

| 启动参数 | 作用 |
| :--- | :--- |
| `-v debug=0x14e serial=3 sheng-log=1 msgbuf=4194304 houji_log_ms=5000` | 开启详细内核日志、4 MiB `msgbuf` 与 5 秒周期持久化落盘至 `sda34` 尾部日志环 |
| `cpus=8 smp=1 smp-gic=1 armcpu-self-ipi=1 armcpu-edge=1 wdt=-1` | 启用 SM8650 全 8 核 GICv3 SMP、核间自发 IPI、边沿触发中断并禁用硬件看门狗误触发 |
| `amfi_get_out_of_my_way=1 cs_integrity_skip=1 cs_blob_lax=1 no-lc=1 houji-rootauth-skip=1` | 适配 4 KiB 虚拟页环境下的代码签名检查与本地重签组件放行 |
| `pgz=0 -no_vnode_jetsam houji-bootui=1` | 关闭 pgzero 后台开销、避免 vnode 误杀并启用原生启动界面 |
| `houji-sapd=1`（**洁净室默认注释关闭**） | 仅当 `HOUJI_EXTRA_ADDON_DIR` 提供 `sapd-ios` 与 `xpc/launchd.plist.sig` 时按需开启 |

---

## 三、实操构建与单独校验步骤

### 1. 仅校验 111 项 XNU 补丁能否无冲突应用（秒级）

```bash
cd ~/houji-workspace/UniXNU-houji
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU
bash scripts/package.sh --no-deps --check
```

### 2. 单独编译内核并运行 34-Root 预链接与后置处理

在完成一次 `prepare-unixnu-workspace.py` 后，若仅迭代内核补丁，可单独重编内核与预链接（无需重编 `NativeMetal` V2）：

```bash
cd ~/houji-workspace/UniXNU
./unixnu build kernel -D ../UniXNU-houji
```

`prelink-and-postprocess-houji.py` 会依次自动执行并校验：
1. **Stage 0（首次一次性构建）**：若 `tree/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf` 不存在，自动从 `profile.toml` 读取 `iOS 18.6 / Darwin 24.6.0 / XNU 11417.140.69` + `XNU_KERNEL_CHAINED_FIXUPS=1` 并调用 `build-fileset-release-reference.py --tree <tree> --lto` 生成参考内核（后续构建直接命中缓存复用，耗时 0 秒）。
2. **Stage 1（`XnuPrelink`）**：要求输出 `unresolved closure references: 0; stubbed functions: 0`。
3. **Stage 2（`patch-22G100-4k-amfi.py`）**：修补 4K AMFI 与 CoreTrust。
4. **Stage 3（`patch-22g100-edge-latch.py`）**：基于未剥离符号内核定位修补并**硬断言 `PASS:`**。
5. **Stage 4a / 4b / 4c**：自动嵌入 `.cache/firmware/wifi/houji-wcn7850.gwfw`（`__WIFI_FW`）与 `.cache/firmware/video/vpu33_4v.mbn`（`__IRIS_FW`）；仅当手动导出 `HOUJI_FP_SEED_DIR` 时才嵌入私有 `__FP_SEED`。

### 3. 核验预链接产物完整性

```bash
# 查看最终 kernel.macho 摘要与缺失/桩统计（应全为 0）
cat ../UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/kernel/kernel.json | head -n 30

# 确认参考内核已携带 LC_DYLD_CHAINED_FIXUPS 且 minos=18.6
otool -l ../UniXNU/out/houji/ios-18.6.2-22G100/houji_ios18/tree/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf \
  | grep -E "LC_DYLD_CHAINED_FIXUPS|minos |sdk "
```

---

## 四、常见故障与排错

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| `clang: error: unknown argument: '-mach_msg2'` 或 `DriverKit/OSObject.iig.cpp: use of undeclared identifier 'IORPCMessageFromMach'` | 主机 Xcode 自带 `mig`/`iig` 与 `xnu-11417` 不匹配 | 将兼容 `xnu-11417` 的 `mig`/`iig` 放在 `PATH` 最前方（`migcom` 置于 `../libexec/migcom`）；确保已应用 `0003-unixnu-ios18-fileset-ref-stubs.patch` |
| `XnuPrelink` 报 `Incomplete pairing: N unresolved references` | 参考内核未带 `LC_DYLD_CHAINED_FIXUPS`（漏传 `XNU_KERNEL_CHAINED_FIXUPS=1`），或按默认 iOS 26.0 编译，或未同步最新 `fileset-22G100-symbols.json` | 删除旧 `tree/build/xnu/fileset-reference/` 目录，重跑 `prepare-unixnu-workspace.py` 与 `package.sh --no-deps` 重新生成参考内核 |
| `ABORT: patch-22g100-edge-latch.py did not report PASS!` | 传入的 `--sym-kernel` 已被剥离符号，或改动了 IOHID/边缘手势相关补丁导致特征偏移 | 检查 `prelink.log` 报错行，确认 `mach.development.bcm2837.unstripped.noctf` 完整未剥离 |
| 开机亮白苹果后立刻重启，日志报 `launchd_cache_loader` 失败 | 在未通过 `HOUJI_EXTRA_ADDON_DIR` 提供 `xpc/launchd.plist.sig` 的情况下开启了 `houji-sapd=1` | 确认 `board.toml` 与 `unixnu.local.toml` 未在无扩展时启用 `houji-sapd=1` |
| 修改了某个 `patches/xnu-11417/*.patch` 后不生效 | `tree/.cache/xnu-work` 仍保留旧源码状态 | 重新执行 `prepare-unixnu-workspace.py` 并运行 `scripts/package.sh --no-deps`（`unixnu` 会基于 `xnu-patches.list` 哈希自动检测变更） |
