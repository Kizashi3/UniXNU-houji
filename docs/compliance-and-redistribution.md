# UniXNU 仓库合规与分发规范

本项目严格遵循上游 [UniXNU/UniXNU `CONTRIBUTING.md`](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md)、[设备仓库规范](https://github.com/UniXNU/UniXNU/blob/main/docs/zh/porting/device-repository.md) 以及 [设备打包规范](https://github.com/UniXNU/UniXNU/blob/main/docs/zh/porting/packaging.md) 的内容边界与知识产权约束。

---

## 一、核心原则：严禁分发专有二进制与启动镜像

依据 UniXNU 官方规则（`CONTRIBUTING.md § Private blobs` 与 `docs/zh/porting/packaging.md`）：

> **不得提交或公开分发** Apple IPSW 文件、kernelcache、磁盘镜像、TrustCache、Data 种子、厂商固件二进制、预编译 Mach-O/动态库、启动镜像（`boot.img` / `payload.img`）或设备唯一平台种子（`UNIXNU_UNIQUE_CHIP_ID`）。设备仓库仅在 `proprietary-files.txt` 中声明外部输入的相对路径、来源、SHA-256 与消费者；实际提取的固件仅保留在本机被 Git 忽略的 `.cache/firmware/` 目录中。

### 为什么不能分发 `boot.img` 与各类二进制镜像？

1. **Apple 版权与专有内容约束**：预链接后的 `kernel.macho` 包含来自 Apple 官方 `kernelcache` 的二进制段，`merged-root` 与 `Data` 种子包含 Apple iOS 16 系统文件与目录骨架，`TrustCache` 源自 Apple 签名包，均不得二次分发。
2. **Qualcomm / OEM 专有固件授权约束**：Adreno 750 固件（`gmu_gen70900.bin`、`gen70900_sqe.fw`、`gen70900_aqe.fw`、`gen70900_zap.mbn`）及 WCN7850 固件（`amss20.bin`、`regdb_xiaomi.bin`、`bd_n3.elf`、`phy_ucode20.elf`）均为高通与小米签名/专有二进制——**即使转换为 C 语言字节数组（例如生成的 `*GpuFirmware.c`）同样属于专有固件分发，严禁提交到 Git**。
3. **设备唯一身份与数据卷绑定**：完整 `boot.img` 会编入单机唯一的 `UNIXNU_UNIQUE_CHIP_ID` 及特定 `Data` 种子卷身份，且与具体存储布局严格耦合，按 UniXNU 打包规范只允许构建者在本地或个人私有运行中生成，用后不得公开留存或分发。

---

## 二、允许入库 vs 严禁入库清单

| 类别 | 允许提交到本仓库（源码/元数据） | 严禁提交到 Git 或公开 GitHub Release |
| --- | --- | --- |
| **XNU 与驱动代码** | `patches/xnu/*.patch`、`patches/drivers/Adreno740/*.patch`、`patches/m2v-phase2/*.patch`、`vendor/drivers/**`、`package-gpu/**` | 编译产出的 `kernel.macho`、`*.o`、`*.a`、`*.dylib`、`*.gpuaddon` |
| **Apple 系统输入** | `board.toml` / `targets/iphone16.json` 中的官方 Apple CDN URL 与 SHA-256 锚点、`scripts/fetch-ipsw-members.py` | `.ipsw`、`.dmg`、`BuildManifest.plist`、`Restore.plist`、`SystemVersion.plist`、`kernelcache*`、`*.trustcache` |
| **存储与系统卷** | `scripts/make-data-seed-225g.py`、`scripts/merged-root-*.py` | `merged-root.raw`、`part-*`、`owner-data-*.hjsprs.gz`、`*.cdr`、`*.sparseimage` |
| **Qualcomm 固件** | `proprietary-files.txt`、`scripts/data/houji-adreno-inputs.json`（仅文件名、字节数与 SHA-256）、`scripts/make-houji-wifi-runtime-pack.py`、`scripts/embed-wifi-firmware.py` | `*.bin`、`*.fw`、`*.mbn`、`*.elf`、`*.gwfw`、由专有固件生成的 `*GpuFirmware.c` 字节数组 |
| **UEFI 与启动镜像** | `scripts/make-houji-adt.py`、`patches/uefi/unixnu-efi-log-qr.patch`、`scripts/package-houji-m2v-image.py`、`scripts/fix-payload-crc.py` | `boot.img`、`payload.img`、`SILICIUM_UEFI.fd`、`houji.dtb`、`*.adt` |
| **设备与本机秘密** | `local.toml.example`、`configs/houji_defconfig` | `local.toml`、`UNIXNU_UNIQUE_CHIP_ID`、个人凭据或 API Token |
| **板级范围隔离** | Xiaomi 14 (`houji` / SM8650) 专属配置与具明来源的共享上游组件 | 其他机型板级包（非 `houji` 设备的 UEFI overlay、`defconfig` 等）或无关设备产物 |

---

## 三、GitHub Actions 产物与权限规范

本仓库的全部 4 个工作流均强制遵循以下安全与合规约束：

1. **最小只读权限**：全部工作流均声明 `permissions: contents: read`，禁止向仓库分支强推二进制产物或自动创建公开 GitHub Release。
2. **直接溯源 Apple 官方 CDN**：`merged-root.yml` 与 `data-seed-225g.yml` 通过 `scripts/fetch-ipsw-members.py` 在临时 Runner 上直接向 Apple 官方 CDN 发起 HTTP Range 流式拉取，构建结束后立即清理临时 `.dmg`，绝不依赖任何公开 Release 缓存包。
3. **固件隔离注入**：`houji-kernel.yml` 不从 Git 读取 GPU 固件，而是由构建者在个人 Fork 中通过私密 Secret `HOUJI_GPU_FIRMWARE_TAR_B64` 注入 `.cache/firmware/gpu/`，经 SHA-256 校验后仅在临时构建目录 `build/houji-gpu/generated/` 生成编译中间文件。
4. **短生命周期工作流产物**：所有构建产物仅通过 `actions/upload-artifact@v4` 上传为短生命周期（`3–7` 天）非公开 Release 产物，供触发者本人下载验证。

---

## 四、自动化合规门禁

仓库提供 `scripts/verify-houji-compliance.py`，在每次推送前自动审计全部受 Git 跟踪的文件：

```bash
python3 scripts/verify-houji-compliance.py
```

检查项包括：
- 零含 `NUL` 字节的二进制文件；
- 零禁止后缀（`.img`、`.dtb`、`.ipsw`、`.dmg`、`.bin`、`.fw`、`.mbn`、`.elf`、`.macho`、`.dylib`、`.gpuaddon`、`.gwfw`、`.trustcache`、`.adt`、`.hjsprs` 等）；
- 零非 `houji` 机型板级残留路径与无关设备目标；
- 零生成的固件 C 字节数组文件；
- 全部 `.github/workflows/*.yml` 不含 `contents: write`、`gh release create`、`gh release upload` 与外部 Release 缓存引用；
- 必需的 UniXNU 标准文件齐全（`LICENSE`、`AGENTS.md`、`README.md`、`board.toml`、`proprietary-files.txt`、`local.toml.example`、`unixnu.lock`、`configs/houji_defconfig` 及 `docs/` 核心文档）。

---

## 五、开源许可证与第三方来源声明

- **本仓库原创及适配代码**：遵循根目录 [LICENSE](../LICENSE) 中的 **`BSD-2-Clause-Patent`** 许可证（与上游 `UniXNU/UniXNU` 保持一致）。
- **`vendor/gpu/linux-src/`**：包含 11 个固定版本（`v6.16`）的 Linux 内核开源寄存器 XML、DTSI 与头文件，受 `vendor/gpu/COPYING-linux`（**GPL-2.0**）许可，仅在构建期供 `scripts/build-houji-gpu.py` 解析寄存器偏移与 OPP 常量表。
- **`vendor/gpu/Sm8550Platform/`**：引自 `UniXNU/UniXNU-sm8550-common` 的固定版本 SM8550/SM8650 平台源码（`BSD-2-Clause-Patent`）。
- **BearSSL 密码原语（`patches/xnu/houji-wifi-native.patch` 内联部分）**：用于 WCN7850 原生 WPA3-SAE 椭圆曲线运算，遵循 MIT 许可证。
- **GitHub 仓库主题**：按 UniXNU 设备仓库规范，公开设备仓库可添加 `unixnu` GitHub Topic 便于社区检索。本项目保持独立社区维护，不向 `UniXNU/UniXNU` 官方仓库提交任何未授权产物。
