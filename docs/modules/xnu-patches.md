# XNU 补丁系列与 20H392 预链接架构

本仓库在固定上游 XNU 源码（`xnu-10063.141.1`，提交 `d8b80295118ef25ac3a784134bcf95cd8e88109f`，见 `unixnu.lock`）之上维护 **57 个有序 XNU 内核补丁**、**4 个 Adreno740 驱动补丁**、**2 个 `metal2vulkan` Phase 2 运行时补丁**，以及面向 **iOS 16.7.16（Build 20H392）** 的预链接与构建期兼容补丁。

---

## 一、57 个 XNU 内核补丁分类索引（`patches/xnu/`）

### 1. 引导、内存管理与 4 KiB 页表基础（8 个）

| 补丁文件 | 目标内核源码 | 核心作用 |
| --- | --- | --- |
| `availability-fakeroot.patch` | `bsd/sys/make_symbol_aliasing.sh` | 修正 fakeroot 环境下的符号可用性脚本路径 |
| `defer-entropy-sha512-until-kiec.patch` | `osfmk/prng/entropy.c` | 延后早期 SHA-512 熵初始化至平台就绪阶段 |
| `disabled-deferred-reclaim.patch` | `osfmk/vm/vm_user.c` | 兼容 iOS 16 用户态的延迟内存回收路径 |
| `memdev-64bit-size.patch` | `bsd/dev/memdev.c` | 扩展内存块设备（`md*`）支持 64 位容量寻址 |
| `native-4k-bootstrap-capacity.patch` | `osfmk/arm/pmap/pmap.h`, `start.s`, `genassym.c` | 扩大 4 KiB 原生页表早期引导容量 |
| `pmap-reserved-field.patch` | `osfmk/arm/pmap/pmap.h` | 补齐 4K pmap 结构保留字段对齐 |
| `ramdisk-outside-physmem.patch` | `IOKitBSDInit.cpp`, `arm_vm_init.c` | 允许设备树声明的 RAMDisk 位于主物理内存窗口之外 |
| `source-pthread-bootstrap.patch` | `bsd/kern/source_pthread_bootstrap.c` | 源码构建 `libpthread` 内核引用的引导兼容 |

### 2. 显示管线、WCN7850 原生 Wi-Fi 与平台集成（6 个）

| 补丁文件 | 目标内核源码 | 核心作用 |
| --- | --- | --- |
| `sweet-display.patch` | `iokit/Kernel/arm/SweetSurface.cpp`, `SweetFramebuffer.cpp` 等 | 120 Hz Phase 3D 4 缓冲异步无撕裂 `AppleCLCD` / `SweetSurface` 显示与现代背光核心实现 |
| `houji-wifi-native.patch` | `iokit/Kernel/arm/HoujiWiFi.cpp`, `HoujiPlatform*`, `libkern/crypto/*` | WCN7850 PCIe/MHI/QMI/WMI 原生双频 Wi-Fi 驱动与 BearSSL WPA3-SAE 密码原语 |
| `houji-chip-id.patch` | `iokit/Kernel/IOPlatformExpert.cpp` | 对齐平台芯片标识与设备属性上报 |
| `nvdedup.patch` | `iokit/Kernel/IONVRAMCHRPHandler.cpp` | 去重冗余 NVRAM 写入，避免启动阶段高频刷写 |
| `zzzzzz-houji-bringup-merged.patch` | `unix_startup.c`, `IOPlatformExpert.cpp`, `IOUserClient.cpp`, `processor.c` 等 | 合并 `houji` 板级启动挂钩、`HoujiHIDEventService` 的 `IOHIDEventService` 类型暴露、热传感器与系统服务协同 |
| `zzz-houji-no-ext-resolver.patch` | `config/MASTER` | 关闭不兼容的外部解析器编译选项 |

### 3. VFS、根卷/Cryptex、代码签名与系统服务兼容（15 个）

| 补丁文件 | 目标内核源码 | 核心作用 |
| --- | --- | --- |
| `cryptex-namei-fallback.patch` | `bsd/vfs/vfs_lookup.c` | 合并根卷下的 Cryptex 路径解析回退支持 |
| `zzzz-rd2-systemos-mount.patch` | `bsd/kern/kern_exec.c` | 根卷、SystemOS、AppOS 挂载与 `addons-m2v/` GPU Addon 解包、环境隔离（含 `CA_DISABLE_DETACHED` 及无效 HAL 隔离） |
| `zzz-houji-ios16-storage-reporting.patch` | `bsd/vfs/vfs_attrlist.c` | 统一 VFS `getvolattrlist` 容量上报（标称 `256 GB` 与真实 `win[1]` 可写剩余空间） |
| `cs-overlay-platform.patch` | `bsd/kern/ubc_subr.c` | 叠加二进制的平台代码签名校验兼容 |
| `skip-shared-cache-macf-check.patch` | `bsd/kern/ubc_subr.c` | 放行预链接 dyld 共享缓存的 MACF 拦截 |
| `srcache-dynamic.patch` | `osfmk/vm/vm_shared_region.c` | 支持共享区域动态页映射 |
| `srcache-noreject.patch` | `osfmk/vm/vm_fault.c` | 避免共享缓存页错误被 CS 监控器误拒 |
| `houji-owner-override.patch` | `bsd/vfs/vfs_vnops.c` | 协调跨卷文件属主检查 |
| `houji-persona.patch` | `bsd/kern/kern_persona.c` | 引导阶段创建 `uid 501` 的 `PERSONA_SYSTEM_PROXY`，消除 `launchd` 缺失 Persona 报错 |
| `houji-priv-work-interval.patch` | `bsd/kern/kern_priv.c` | 兼容用户态实时线程工作区间权限检查 |
| `houji-sandbox-syscall.patch` | `security/mac_base.c` | iOS 16 沙盒系统调用钩子兼容层 |
| `houji-null-tee.patch` | `bsd/dev/mem.c` | `/dev/null` 与低层字符设备调试输出分流兼容 |
| `published-freezer-condition.patch` | `bsd/kern/kern_memorystatus_freeze.c` | 补齐内存冻结状态发布条件声明 |
| `legacy-mig-defs.patch` | `osfmk/mach/task.defs` | 保持 iOS 16 Mach Task MIG 定义兼容 |
| `public-entitlements-header.patch` | `CoreEntitlements.h`, `bsd/net/necp_client.c` | 适配公开 CoreEntitlements 头文件与网络权限声明 |

### 4. iOS 16 ABI、网络协议栈与异常状态（4 个）

| 补丁文件 | 目标内核源码 | 核心作用 |
| --- | --- | --- |
| `inpcblist-heap.patch` | `bsd/netinet/in_pcblist.c` | 改用堆分配替代过大的内核栈数组，防止网络查询栈溢出 |
| `zzz-houji-ios16-necp-interface.patch` | `bsd/net/necp_client.c` | 适配 iOS 16 用户态 NECP 接口匹配 ABI，保障双频 Wi-Fi 路由与浏览器联网 |
| `zzz-houji-ios16-exc-state.patch` | `osfmk/kern/ipc_tt.c` | 修复 iOS 16 线程异常状态读取兼容问题 |
| `svcmatch-null-sleep.patch` | `iokit/Kernel/IOService.cpp` | 防止空服务匹配路径引发空指针异常 |

### 5. 持久化日志、控制台与诊断采样探针（24 个）

| 补丁分组 | 补丁列表 | 核心作用 |
| --- | --- | --- |
| 持久化日志与控制台 | `dt-panic-region.patch`, `native-persistent-early-log.patch`, `con-ring.patch`, `msgbuf-16m.patch`, `video-console.patch`, `houji-console-mute.patch`, `corpse-limit.patch` | 绑定 `0xA7000000` 保留区、扩充 `16 MiB` 消息缓冲与环形控制台、支持纯净启动静音与 corpse 上限保护 |
| 采样器与故障诊断探针 | `zzz-houji-sampler.patch`, `houji-da-probe.patch`, `houji-hid-match-trace.patch`, `houji-sys-trace.patch`, `dict-probe.patch`, `kfree-caller.patch`, `kobj-probe.patch`, `ool-probe.patch`, `setport-probe.patch`, `srcache-probe.patch`, `svcmatch-probe.patch`, `svctrace-initproc.patch`, `ucprobe.patch`, `ufault-probe.patch`, `user-fault-log.patch`, `zzzzzz-houji-exit-klog.patch`, `zzzzzzz-houji-bp-probe.patch` | 按需启用的低开销内核采样（`HOUJI-TOP`）、异常/页错误/退出日志与 IOKit 匹配诊断工具（默认静默，零常驻刷屏开销） |

---

## 二、预链接与构建期兼容补丁（`patches/*.patch` & `ci-hooks/`）

1. **`patches/prelink-ios16-libm-literal.patch`（20H392 预链接验证）**：
   - 针对 iOS 16.7.16（Build `20H392`）解码后 ARM64 `kernelcache`（SHA-256 `2ec297bac95bcba01046fd0148e97e7e5885c05a6c18827f39f534ba375c1221`），将 `com.apple.kec.Libm` 中 `[0xfffffff005b8c054, 0xfffffff005b8c520)` 的 1,228 字节浮点常量池（SHA-256 `73df5b757c53532583e3686b7d93df11ec1f5dd8c201d05502654a7812cc385f`）加入哈希白名单，避免其中的数据字 `0xf09d5f48` 被误解码为越界 `ADRP` 指令。
   - 在 `board.toml` 中将 `AppleMobileFileIntegrity` 早期安全策略初始化入口精确锚定为 `0xfffffff005703c54`（对应 1,056 字节例程 SHA-256 `3a7c782c190e6615797d7b2bc2471e4e5d8599e6d5cc7e539d21305943760551`）。
2. **`patches/xnu-iorpc-message-from-mach.patch`**：解决构建工具链下 `os/log.c` 引用私有 libdispatch 头文件及 IORPC 符号兼容问题。
3. **`patches/native-aes-2212.patch` 与 `ci-hooks/sitecustomize.py`**：修补 `NativeAES` 编译适配，并在绑定代码生成期自动将 `IOAESAccelerator` 构造/析构基类入口尾跳转至内核原生 `IOService` 实现，防止调用未发布的预链接零页地址。
4. **`patches/unixnu-kernel-firehose-stage.patch` 与 `scripts/patch-unixnu-kernel-firehose.py`**：在构建树装配完成后自动将 `vendor/wire-sweet-worktree.py` 与 firehose 私有头暂存接入内核构建流程。

---

## 三、CI 后符号化二进制阶段（`scripts/package-houji-m2v-image.py`）

CI 生成 `kernel.macho` 后，宿主机打包脚本按严格校验执行三项确定性修补（均经字节特征与 Capstone 反汇编双重校验，不匹配即中止）：

1. **2 处 APFS 预链接兼容补丁**（`apfs-fsidx` 与 `apfs-eligibility`）：适配非 Apple 硬件双卷挂载路径。
2. **符号化 8 核 ARM64 SMP 复位绕过桩**：定位 `common_start` 并在 `_LowResetVectorBase + 0x80 / +0x150` 的 NOP 空洞注入二级核唤醒代码，使 8 核（1×X4 + 5×A720 + 2×A520）稳定上线。
3. **符号化原生边沿手势钩子**：将 `0xFFFFFFF0047479E4` 跳转至 `vendor/drivers/HoujiHID/houji-edge-latch.S` 导出的 `_houji_native_edge_hook`，并在 `_houji_native_edge_resume` 返回原指令流。
