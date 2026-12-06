# CI 工作流、宿主机单测与诊断校验

本文档汇总本仓库的全部自动化构建工作流、离线宿主机验证命令、上机前镜像门禁与真机 TWRP 日志抓取流程。

---

## 一、GitHub Actions 工作流矩阵（`.github/workflows/`）

所有工作流均采用最小只读权限（`permissions: contents: read`），**不创建公开 GitHub Release、不向仓库分支推送二进制文件**，所有输出仅保留为短生命周期（`3–7` 天）的工作流 Artifact：

| 工作流文件 | 触发方式 | Runner | 核心职责与输出 Artifact |
| --- | --- | --- | --- |
| `houji-kernel.yml` | 手动 `workflow_dispatch` 或代码推送至 `codex/houji-m2v-120hz`（已配置 `paths-ignore` 忽略文档与宿主机打包脚本） | `macos-26` (Xcode `26.6`) | 校验由 Secret 注入 `.cache/firmware/gpu/` 的 4 个 Adreno 750 固件、应用 57 个 XNU 补丁、构建全部板级驱动并预链接 `20H392`，输出 `houji-xnu-kernel-<run>` |
| `houji-m2v-userland.yml` | 手动或用户态/Phase 2 补丁变更触发 | `macos-26` (Xcode `26.6` + Rust `1.98.0`) | 编译 Mesa Turnip Darwin、AdrenoMetal 与 `metal2vulkan`（运行 226 项功能单测），提取未封装 `Cryptex1,AppOS` 及官方 TrustCache，输出 `houji-m2v-userland-<run>` |
| `merged-root.yml` | 仅手动 `workflow_dispatch` | `macos-15` | 直接通过 Apple 官方 CDN 流式提取 20H392 `OS` + `SystemOS` + `AppOS`，合并构建只读 APFS 系统根卷与报告，输出 `houji-merged-root-<run>` |
| `data-seed-225g.yml` | 仅手动 `workflow_dispatch` | `macos-15` | 直接通过 Apple 官方 CDN 流式提取 20H392 `OS` 模板，构建并经 `fsck_apfs` 校验 `225 GiB` 稀疏可写 Data 种子，输出 `houji-data-seed-225g-<run>` |

---

## 二、宿主机离线测试与静态门禁

在无需连接手机的情况下，可在任意 Linux / macOS 主机执行以下 4 项验证：

### 1. UniXNU 仓库合规自检

```bash
python3 scripts/verify-houji-compliance.py
```

确认零二进制/零专有固件/零 Apple IPSW 残留/零他板产物，且全部工作流符合只读与无公开 Release 规则。

### 2. SM8650 温控策略与 DVFS 宿主机单元测试

```bash
cc -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_thermal_host.c -o /tmp/houji_thermal_host && /tmp/houji_thermal_host
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_dvfs_host.cpp -o /tmp/houji_dvfs_host && /tmp/houji_dvfs_host
```

覆盖 TSENS 传感器解析、温控分级滞回防抖边界、以及 4 域 CPU EPSS 与 Adreno 750 GPU 频点限制策略。

### 3. XNU 57 补丁全量 `git apply` 洁净检查

在指向固定提交 `d8b80295118ef25ac3a784134bcf95cd8e88109f` 的干净 XNU 源码克隆目录验证全部 `patches/xnu/*.patch` 按字典序无冲突应用（参见 `houji-kernel.yml` 补丁序列）。

### 4. 上机前启动镜像门禁（`scripts/verify-boot-image.py`）

```bash
python3 scripts/verify-boot-image.py \
  --image out/boot-houji-custom.img \
  --tag custom-r1 \
  --sidecar out/boot-houji-custom.verify.json \
  --allow-no-autoreboot
```

强制核验：
- 镜像体积处于 ABL `fastboot boot` 容许区间；
- 外层 gzipped 内核具备完整 ARM64 `BootShim` 魔数（`ARM\x64` @ `+0x38`）；
- FAT Payload 整卷 CRC32 与固件锚点一致；
- `/EFI/UniXNU/unixnu.toml` 解析有效、`boot.default` 命中有效 XNU 条目、`boot-args < 1024 B` 且包含全部必需开关及 `houji-round=<tag>`；
- 卷内 `/EFI/UniXNU/Payloads/kernel.macho` 字节长度与 SHA-256 与 sidecar 记录完全一致。

---

## 三、真机诊断与 TWRP 日志提取

- 当真机重启或由守护机制回到 **TWRP Recovery** 后，连接 USB 并执行：

```bash
./scripts/twrp-export-xnu-logs.sh out/logs/<run-tag>
```

- 该脚本无损拉取保留的 `32 MiB` 持久内核/控制台日志窗口与 `ramoops` 头部，便于核对运行标识 `houji-round=<tag>`、诊断异常 PC（配合 `scripts/dyld-cache-image.py` 进行符号化）并评估每次改动的稳定性。
