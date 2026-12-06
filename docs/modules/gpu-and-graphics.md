# Adreno 750 GPU 与图形加速管线

本文档说明 Xiaomi 14（SM8650 / **Adreno 750**, Chip ID `0x43051401`）从内核态硬件管理到 iOS 16 用户态 Metal 渲染的完整端到端图形架构。

---

## 一、端到端图形栈

```text
iOS 16 应用 / SpringBoard / CoreAnimation (Metal API)
  └─► NativeAdrenoMetal.bundle (AdrenoMetal + UniXNU/metal2vulkan + 2 个 Phase 2 补丁)
        └─► libvulkan_freedreno.dylib (Mesa Turnip Darwin, arm64-apple-ios16.7)
              └─► IOKit UserClient (NativeAdreno / AGX Accelerator)
                    └─► libHoujiGpu.a (Adreno740@SM8650 + ArmSmmu4K + ShengGmu + HoujiDvfs)
                          └─► Adreno 750 硬件 (GMU OPP 231–903 MHz / 16.5 GB/s / 片上 GMEM)
```

---

## 二、内核态 GPU 子系统（`package-gpu/`、`vendor/gpu/`、`patches/drivers/Adreno740/`）

### 1. 构建与开源派生物（`scripts/build-houji-gpu.py`）

- 从 `vendor/gpu/linux-src/` 中固定版本的 11 个 Linux `v6.16` 开源寄存器 XML 与 `sm8650.dtsi` 派生寄存器偏移、RSC/PDC 初始化序列、GPU/GMU OPP 频率表与 BCM 带宽投票策略（生成 `ShengGmuSource.h`、`ShengGmuVotesSource.h`、`ShengGmuCommandDbSource.h`）。
- 从本地 Git 忽略目录 `.cache/firmware/gpu/`（或 `UNIXNU_GPU_FIRMWARE_DIR`）读取 4 个经 SHA-256 校验的 Xiaomi 14 Adreno 750 固件文件，并在构建临时目录 `build/houji-gpu/generated/` 生成编译期 `HoujiGpuFirmware.c`，**绝不将专有固件字节数组写入源码仓库**。
- 链接以下组件产出 `libHoujiGpu.a`：
  - `vendor/gpu/Sm8550Platform/`（`ShengGmu.c`、`ShengGmuCommandDb.c`）
  - `package-gpu/`（`ShengGmuVotes.c`、`GpuPower.cpp`、`GpuCommand.cpp`、`GpuPublish.cpp`、`HoujiDvfs.cpp`、`HoujiThermalProbe.cpp`、`GpuKernelStubs.cpp`）
  - 上游 `AdrenoFirmware`、`ArmSmmu4K`（启用 ASID 级全量 unmap TLBI）、`AdrenoPM4` 与打过 4 个板级补丁的 `Adreno740`。

### 2. 4 个 Adreno740 板级补丁（`patches/drivers/Adreno740/`）

| 补丁文件 | 作用 |
| --- | --- |
| `gen70900-sqe-size.patch` | 适配 Adreno 750（Gen 7.09 / `gen70900`）SQE 微码镜像尺寸 |
| `houji-io-coherent-rw.patch` | 启用 SM8650 硬件 IO 一致性读写映射（`WB+ISH` + `ownedCoherent`），与 ASID 级 TLBI 协同消除缓存撕裂与陈旧页表问题 |
| `ios16-no-gpu-role.patch` | 适配 iOS 16 内核中不存在的较新 GPU 调度角色符号 |
| `nx769j-submit-trace.patch` | 保留低开销提交诊断钩子与 Adreno 750 提交追踪兼容 |

### 3. GMU 电源管理、OPP 与热耦合调频

- 支持 SM8650 Adreno 750 多档 GMU OPP 动态调频（范围 `231 MHz` 至 `903 MHz` TURBO，最高 `16.5 GB/s` 内存带宽投票）。
- 频点上限与 `HoujiThermalProbe` 硬件温度闭环实时耦合：设备升温时按档平滑限制 GPU 最高频点，防止持续高负载导致过热失控或 GMU 看门狗复位。
- 深空闲场景下的低带宽释放（GMU `bw=0`）策略已纳入治理框架并持续调优。

---

## 三、用户态图形栈与 `NGPUADD2` 隔离打包

由 `.github/workflows/houji-m2v-userland.yml` 以 `arm64-apple-ios16.7` 目标从源码构建：

1. **Mesa Turnip Darwin（`libvulkan_freedreno.dylib`）**：启用片上 GMEM 瓦片渲染与面向 Adreno 750 / iOS 16 的兼容补丁。
2. **AdrenoMetal + `UniXNU/metal2vulkan`**：
   - 应用 `patches/m2v-phase2/0097-runtime-pr23-render-offsets-and-push-deltas.patch` 与 `0098-runtime-precise-waiter-and-submit-wakes.patch`，优化渲染偏移、推入增量与精准等待唤醒路径；
   - 支持 XR10 双向像素格式桥接与系统级实时高斯模糊渲染；
   - 每次构建在 macOS 宿主机运行 226 项 `metal2vulkan-runtime` 功能单元测试。
3. **`NGPUADD2` 隔离容器与 TrustCache 合并**：
   - 全部用户态产物与未封装的 `cryptex-app.apfs` 统一打包为 `houji-m2v2303.gpuaddon`（`NGPUADD2` 魔数），所有路径强制位于 `addons-m2v/` 下（防止污染旧路径，确保跨基线安全回滚）。
   - 启动时经由 `NativeRamBlock`（`GpuAddon` 载体）由内核解包，并要求其 Mach-O CDHash（`NativeAdrenoMetal`、`libvulkan_freedreno.dylib`）与官方 `Cryptex1,AppOS` TrustCache 在打包期（`scripts/package-houji-m2v-image.py`）合并写入 `kernel.macho.trustcache`。
