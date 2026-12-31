# 显示输出、Adreno 750 图形管线与硬件视频解码

本文档说明 **Xiaomi 14（`houji`，SM8650）** 的 **DPU 10.0 120 Hz UBWC 4.0 显示直扫**、**Adreno 750 内核栈**、**`UniXNU/NativeMetal` V2 原生 Metal 渲染管线** 与 **Iris33（VPU3.3）硬件视频解码** 的固件准备、编译启用、性能验收指标与常见排错。

---

## 一、架构与核心源码映射

| 子系统 | 关键源码 / 补丁 | 核心职责 |
| :--- | :--- | :--- |
| **DPU 10.0 显示直扫** | `drivers/HoujiDisplayHid/`（`HoujiDpu10Backend.cpp`、`HoujiPanelPower.cpp`）+ `patches/drivers/GopFramebuffer/`（4 项补丁，含 `houji-z2-ubwc-stale-slot.patch`） | 120 Hz 双硬件中断 VSync（`RD_PTR` + `PP0_DONE`）、UBWC 4.0 默认直扫（`dpu-ubwc=2`）与横屏旋转/壁纸模糊 companion 原子失效、`iPhone15,2`（`D73AP`，3×）灵动岛与圆角几何、原生背光调节（实时 `bl` 同步至 ALS 屏下漏光补偿）及休眠唤醒重配 |
| **Adreno 750 内核栈** | `package-gpu/` + `patches/drivers/Adreno740/`（7 项补丁，含 `houji-ubwc-anchor-invalidate.patch`） | SM8650 GCC/GPUCC/CX GDSC 电源治理、GMU 冷启与 HFI OPP 调频、SQE/ZAP 微码加载、全一致性内存（`houji-gpu-coh=7`）、CP SMMU Aperture（`gpu-ttbr=2`）+ 3.5 MiB LLCC、`DPU_UBWC_MODE_SHIFT=10` 同步围栏与旋转 UBWC 锚点失效 |
| **`NativeMetal` V2 渲染插件** | `patches/drivers/NativeMetal/0001..0009` + `patches/mesa/`（3 项 IR3 优化）+ `scripts/build-houji-nativemetal.py` | 编译 4 KiB 页签名 `arm64e` `NativeAdrenoMetal.bundle`（Fat LTO），直接完成 AIR → NIR → Adreno IR3 编译与 PM4 命令发射：含完整 `YCbCr`（NV12/P010 与 `0009` 多线程 NEON `s420` 相机纹理快路径）、`2×/4× MSAA` `TILE6_2` GMEM + HW-VSC、紧凑 FB-GMEM 32 瓦片、高 bpp LUT UBWC 4.0、Ring 0 黏性背压、重着色器 `*PosterExtension` 30 Hz 协作让出、`0006` 横屏旋转/全屏游戏/壁纸模糊 UBWC 修复及 `0007` `b3a8` XR10 双平面 RenderTarget 影子缓冲修复 |
| **离线着色器种子** | `scripts/build-houji-air-seed.py` | 离线预编译系统 UI、地图与壁纸着色器为 `air-cache.nmpack`，大幅消除冷启卡顿 |
| **Iris33 视频编解码** | `drivers/HoujiIris/` + `scripts/embed-iris-firmware.py` | `QcomIris` / VideoCC / SCM / `VideoToolbox` 半虚拟化通道，经内核 `__IRIS_FW` 只读段加载 `vpu33_4v.mbn`，提供 H.264 / HEVC 硬件解码及相机 H.264 硬件录像编码（`1 MiB` 队列与背压重试；默认保持 `vt-hevc-enc=0`） |

---

## 二、前置固件与关键启动参数

### 1. 本地专有固件（放于 `.cache/firmware/`，严禁入库）

| 路径 | 来源与用途 | 是否必需 |
| :--- | :--- | :--- |
| `.cache/firmware/gpu/gmu_gen70900.bin`、`gen70900_aqe.fw`、`gen70900_zap.mbn` | 小米 14 原厂 `/vendor/firmware/` & `/odm/firmware/`（由 `extract-houji-firmware.py` 自动提取并校验 SHA-256） | **必需** |
| `.cache/firmware/gpu/gen70900_sqe.fw` | `linux-firmware`（`85,364 B`，SHA-256 由 `board.toml` 锁定，`download-houji-firmware.py` 自动拉取） | **必需** |
| `.cache/firmware/video/vpu33_4v.mbn` | 小米 14 原厂 `/vendor/firmware/vpu33_4v.mbn`（`2,339,528 B`，嵌入 `__IRIS_FW`） | 推荐（提供即启用 Iris33 视频硬解） |

### 2. 关键内核启动参数（`board.toml` 已默认开启）

| 参数 | 说明 |
| :--- | :--- |
| `offline-mobile-graphics-load=1`、`offline-legacy-register=1`、`offline-legacy-phase=4`、`offline-legacy-unit-scale=3`、`offline-legacy-gop=1`、`offline-legacy-pm=1`、`offline-legacy-validate=1`、`offline-legacy-transfer=1`、`offline-legacy-cpu-present=1` | 注册 `NativeLegacyDisplay` 帧缓冲与 3× 缩放比例，衔接 `IOMobileGraphicsFamily` |
| `vsync=120`、`fb-gpu=1`、`dpu-scanout=2`、`houji-dpu-scanout=1`、`houji-panel-power=1` | 启用 120 Hz 硬件 VSync、SM8650 DPU 10.0 UBWC 4.0 直出与背光电源管理 |
| `nx769j-gpu=11`、`nx769j-gpu-zap=1`、`gpu-addon=1`、`gpu-preempt=1`、`houji-gpu-coh=7` | 启用 Adreno 750 + ZAP 信任区加载、`NGPUADD2` 插件挂载、GPU 抢占调度与全一致性缓冲 |

---

## 三、实操构建、着色器预热与启用步骤

### 1. 默认随一键出包自动构建

执行 `scripts/package.sh --no-deps` 时，`build-houji-runtime.py` 会自动完成：
- 基于干净 `UniXNU/drivers/NativeMetal@24d15979` 应用 `0001..0009` 补丁并编译 4 KiB 页签名 `NativeAdrenoMetal.bundle`；
- 写入 `addons/NativeAdrenoMetal.clients = *\n`（允许全进程加载原生 Metal 插件）；
- 封装 `NGPUADD2` 并将所有二进制签入合并版 TrustCache。

### 2. 单独快速重编 `NativeAdrenoMetal.bundle`（图形调优迭代用）

```bash
export CARGO_NET_OFFLINE=true   # 离线复用 ~/.cargo 缓存时可加
python3 scripts/build-houji-nativemetal.py \
  --unixnu ../UniXNU \
  --source ../UniXNU/drivers/NativeMetal \
  --pagesize 4096 \
  --out /tmp/out-nm/NativeAdrenoMetal.bundle
```

### 3. 可选：生成并注入离线着色器种子包（`air-cache.nmpack`）

为显著减少冷启后首次进入壁纸画廊、Apple 地图或第三方应用时的着色器首编译掉帧，可在本地生成离线着色器种子包并在打包时注入：

```bash
# 1. 本地生成离线预编译着色器种子包（IOS18_DONOR_ROOT 指向本地挂载或解开的 22G100 RootFS）
UNIXNU_DIR=../UniXNU IOS18_DONOR_ROOT=/path/to/22G100-rootfs AIR_SEED_OUT=/tmp/air-seed-out \
  python3 scripts/build-houji-air-seed.py

# 2. 在一键打包时注入生成的 air-cache.nmpack
HOUJI_AIR_SEED_PACK=/tmp/air-seed-out/air-cache.nmpack bash scripts/package.sh --no-deps
```

---

## 四、实机验收指标与健康日志

通过 USB 采集 `syslog` 核对以下四组核心遥测：

| 子系统 | 预期健康日志特征 | 合格标准 |
| :--- | :--- | :--- |
| **DPU 10.0 直扫** | `HOUJI-DPU-STATS: direct=720 copy=0 win_ms=7981 max_latch_us=8294 late=0 fence_wait=534 max_fence_us=2568 hw_vb=720 ubwc=715 uerr=0 lb=0 faults=0` | `copy=0`、`faults=0`、`uerr=0`、`late` 极低且 `ubwc` 接近 `direct` |
| **`NativeMetal` V2** | `backboardd(NativeAdrenoMetal)[58]: nmv2-pass-emit submits=... gmem=... sysmem=... a740_demote=0 msaa_gmem=... fb_gmem=...` | `a740_demote=0`（无异常降级）、无 `backboardd` 崩溃 |
| **Adreno 750 DVFS** | `HOUJI GPU DVFS: lvl=... MHz=... cap=11 therm=11 ... ifpc-cnt=... irq=1/...` | OPP 正常按负载升降频、IFPC 空闲掉电生效 |
| **Iris33 视频硬解** | `HOUJI-IRIS33: __IRIS_FW mapped read-only` | 播放 H.264 / HEVC 视频流畅、无绿屏或红偏 |

---

## 五、常见故障与排错

| 现象 / 报错 | 常见原因 | 解决方案 |
| :--- | :--- | :--- |
| **USB 远程截屏 `houji-ios-remote.py screenshot` 看到斜切白苹果** | **UBWC 4.0 正常抓图伪影，并非卡死白苹果**：UBWC 4.0 直出将压缩瓦片写入 `ubwc.pixelOffset`，而远程抓图读取的是线性平面偏移 `0` 的早期白苹果残留 | 通过 `houji-ios-remote.py info` 检查 `frame_seq` 持续增长、`panel_blank: False`，并用 `HOUJI-DPU-STATS` 确认实体屏幕正常渲染 |
| 应用白屏、闪退或 `backboardd` 未加载 `NativeAdrenoMetal` | `NGPUADD2` 中 `addons/NativeAdrenoMetal.clients` 未设为 `*\n`，或插件未签入合并版 TrustCache | 确认使用最新版 `scripts/build-houji-runtime.py`（已修复写入 `*\n`）重新打包 |
| 构建 `NativeMetal` 时报 `rust-src` 缺失或网络拉取 crates 超时 | Rust 工具链未安装 `rust-src` 或离线环境未设置 `CARGO_NET_OFFLINE=true` | 运行 `rustup component add rust-src`，已有缓存时导出 `CARGO_NET_OFFLINE=true` |
| Mesa 编译配置报错 | `UniXNU/.cache/mesa-venv` 缺少 `meson`/`mako`/`pyyaml`/`ply` 或 `.cache/mesa-work` 有未记录的脏修改 | 清空 `.cache/mesa-work` 让 `build-native-metal-plugin.py` 按固定提交重新打齐 `patches/mesa/*.patch` |
| 相册或壁纸库视频异常回退 | 手动开启了未实装的硬件编码参数 `vt-hevc-enc=1` | 保持默认关闭 `vt-hevc-enc=0` |
