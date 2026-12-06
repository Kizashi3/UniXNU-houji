# 120 Hz 显示管线与现代背光架构

本文档说明 Xiaomi 14（`houji`）原生 **`1200 × 2670 @ 120 Hz`** OLED 显示链路、单层 GPU 合成策略以及对接 iOS 16 `CoreBrightness` 的现代背光架构。

---

## 一、核心源码位置

| 文件 | 职责 |
| --- | --- |
| `patches/xnu/sweet-display.patch` | 权威显示驱动源码（`SweetSurface.cpp`、`SweetFramebuffer.cpp`、`SweetDisplayStubs.cpp`、`HoujiFrameQueue.h`、`HoujiSurfaceAcquire.h`、`SurfaceUseCount.h`） |
| `vendor/drivers/HoujiFramebuffer/HoujiFramebuffer.cpp` | `AppleCLCD` / `Sweet` 服务桥接启动、`1200 × 2670 @ 120 Hz` 面板模式与定时参数发布 |
| `vendor/drivers/HoujiHID/HoujiPanelPower.cpp` | OLED 面板上电/熄屏状态机、MIPI DSI DCS `0x51` 调光与唤醒首帧同步 |
| `vendor/drivers/HoujiHID/HoujiBacklightProtocol.h` | 面板背光与现代 `brightness-nits` 物理亮度换算协议头 |
| `vendor/wire-sweet-worktree.py` | 将 Sweet 显示翻译单元与 `IOCoreSurfaceRoot` personality 注入 XNU 构建工作树 |

---

## 二、Phase 3D 4 缓冲全异步 120 Hz 展示链路

- **面板几何与刷新率**：原厂 OLED 面板运行于 **`1200 × 2670`**（MIPI DSI 命令模式），驱动发布 `TimingElements` 与 `IOMFBDisplayRefresh = 120 Hz`，满足 QuartzCore / `backboardd` 的高刷帧调度模型。
- **4 缓冲异步队列与无撕裂提交**：
  - `SweetFramebuffer` 维护 4 缓冲异步展示队列与 per-surface GPU fence 捕获（`_native_adreno_present_capture_fence` / `_native_adreno_present_begin_frame`），消除旧同步扫描等待造成的卡顿与帧撕裂。
  - 每次 `swap` 仅在对应 GPU 渲染完成且面板处于有效唤醒状态后提交至扫描缓冲，避免渲染未完成即刷新引发花屏。
- **单层 GPU 合成（`CA_DISABLE_DETACHED`）**：
  - iOS 16 QuartzCore 在默认模式下会对部分独立图层触发 detached compositing 路径，导致非原生 DPU 硬件叠加层缺失场景下出现局部异常或额外开销。
  - 在 `backboardd` 启动环境中显式注入 `CA_DISABLE_DETACHED=1`，统一走单层 Adreno 750 GPU 合成路径，保障系统实时高斯模糊、动态墙纸（`AegirPoster`）与锁屏/通知中心转场一致稳定。

---

## 三、现代背光架构（`new-backlight-architecture`）与防崩溃设计

在 iOS 16 上，`backboardd` 内的 `CoreBrightness` 框架会根据 `AppleCLCD` IORegistry 属性选择经典比例背光路径或现代 nits 物理亮度架构：

1. **完整物理校准属性与感知查找表（LUT）**：
   - `AppleCLCD` 发布 `new-backlight-architecture = true` 以及完整的亮度校准参数（最低/最高物理 nits 边界、11 点感知亮度查找表及属性键）。
   - 解决了旧式属性缺失导致调节亮度滑块后 `CoreBrightness` 触发异常进而引起 `backboardd` 重启/黑屏回锁屏的问题。
2. **平滑 `brightness-nits` → MIPI DSI DCS `0x51` 映射**：
   - 拦截来自 `backboardd` / `CoreBrightness` 的 `"brightness-nits"` 属性写入，经单调 11 点感知 LUT 映射为面板硬件 PWM/DCS 亮度阶跃，通过 MIPI DSI DCS `0x51` 命令直接写入面板驱动 IC。
   - 支持控制中心与「设置 → 显示与亮度」内连续平滑拖动调节，无跳变与卡死。
3. **锁屏/熄屏与唤醒首帧同步**：
   - 短按电源键触发 `backboardd` 面板下电请求后，由 `HoujiPanelPower` 协调关闭面板与背光；
   - 再次按电源键唤醒时，通过 `_houji_panel_frame_presented` 挂钩同步首帧呈现与背光恢复，避免未出图先亮背光造成的残影闪烁，实现秒开屏平滑过渡。
