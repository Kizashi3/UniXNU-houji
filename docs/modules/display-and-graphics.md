# 显示输出、Adreno 750 图形管线与硬件视频解码

## 一、SM8650 DPU 10.0 显示直扫（`drivers/HoujiDisplayHid/` + `patches/drivers/GopFramebuffer/`）

- **硬件直扫后端（`HoujiDpu10Backend.cpp` + `NativeDpuBackend.h`）**：面向 SM8650 DPU 10.0 实现多图层直扫、UBWC 4.0 压缩帧缓冲默认直出（`dpu-ubwc=2`）、双硬件中断垂直同步（`RD_PTR` + `PP0_DONE`）以及休眠唤醒后的硬件状态完整重配。
- **帧缓冲与形态定义**：以 `iPhone15,2`（`D73AP`，3× 缩放）规格呈现 120 Hz 刷新率、灵动岛安全区与圆角几何；`HoujiPanelPower.cpp` 负责面板物理背光平滑调节与息屏电源管理。
- **远程帧捕获支持**：`houji-z-remote-capture.patch` 提供线程安全的帧缓冲只读快照通道供 USB 调试预览使用。

## 二、Adreno 750 内核栈（`package-gpu/` + `patches/drivers/Adreno740/`）

- **电源与 GMU 治理（`package-gpu/`）**：控制 SM8650 GCC/GPUCC/CX GDSC 电源域、GMU 冷启动与 HFI 频点投票、SQE/ZAP 微码加载与动态 OPP 调频。
- **内存与调度（`patches/drivers/Adreno740/`）**：
  - `0001-upstream-scanout-sync-and-coherent-retire.patch`：同步扫描输出围栏、一致性回收调度与 `DPU_UBWC_MODE_SHIFT=10` 布局约定；
  - `houji-io-coherent-rw.patch` + `houji-gpu-coh=7`：全一致性 GPU 缓冲区与硬件 CP SMMU Aperture（`gpu-ttbr=2`）+ 3.5 MiB LLCC；
  - `gen70900-sqe-size.patch`、`houji-ios18-no-gpu-role.patch`、`houji-scanout-pages-heap.patch`、`nx769j-submit-trace.patch`：A750 微码尺寸与 iOS 18 IOKit ABI 适配。

## 三、`UniXNU/NativeMetal` V2 原生渲染管线（`patches/drivers/NativeMetal/` + `patches/mesa/`）

完全取代传统 Vulkan 转译层，由 `NativeAdrenoMetal.bundle`（4 KiB 页 `arm64e`，Fat LTO）直接完成 AIR → NIR → Adreno IR3 编译与 PM4 命令发射：

- **上游同步（`0001`–`0004`）**：合入 `UniXNU/NativeMetal` PR #95、#96、#92、#98 及 3 项 Mesa IR3 编译器优化（`patches/mesa/`）。
- **iOS 18 与 Adreno 750 深度调优（`0005-houji-ios18-nativemetal-v2.patch`）**：
  - 完整 `YCbCr`（NV12 / P010）视频纹理采样与 iOS 18 `IOGPU` 兼容；
  - `2×/4× MSAA` `TILE6_2` GMEM 帧缓冲读取与硬件可见性流（HW-VSC），消除 Apple 地图等场景退化至 SYSMEM 的带宽瓶颈；
  - 放宽紧凑 FB-GMEM 瓦片上限至 32、高每像素字节宽表 LUT 升级 UBWC 4.0、禁止非合成器多渲染 Pass 巨型合并、引入自适应黏性 Ring 0 在途背压与重着色器 `*PosterExtension` 30 Hz 协作让出窗口，显著降低动态壁纸画廊对合成器的队头阻塞；
  - 配套 `scripts/build-houji-air-seed.py` 可离线预编译系统 UI、地图与壁纸着色器种子包（`air-cache.nmpack`），消除冷编译卡顿。

## 四、Iris33（VPU3.3）硬件视频解码（`drivers/HoujiIris/`）

- 集成 `QcomIris`、`PadIrisClock`（VideoCC）、`PadQualcommScm`、`IrisMedia` 与 `VideoToolbox` 半虚拟化通道，通过内核 `__IRIS_FW` 只读段加载设备签名 `vpu33_4v.mbn`。
- 支持 H.264 / HEVC 硬件解码，默认关闭未实装的 HEVC 硬件编码上报（`vt-hevc-enc=0`）以避免系统相册与壁纸库异常回退。
