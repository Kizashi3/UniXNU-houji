# 合规与分发规范

本项目严格遵循 [UniXNU/UniXNU `CONTRIBUTING.md`](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) 与设备仓库规范的内容边界与知识产权约束。

---

## 一、核心原则：严禁提交或分发专有二进制、启动镜像与个人凭证

仓库中**仅允许存放开源代码、补丁文件、构建脚本、文本配置与技术文档**。严禁以任何形式提交至 Git 历史或发布为公开 GitHub Release：

1. **Apple 版权与系统二进制资产**：iOS 18.6.2（`22G100`）`.ipsw`、`.dmg`、`kernelcache*`、`*.trustcache`、`DeviceTree.*.im4p`、`BuildManifest.plist`、预链接成品 `kernel.macho`、系统卷镜像、Data 种子文件及离线预编译的 `air-cache.nmpack`。
2. **高通与厂商专有固件**：Adreno 750 固件（`gmu_gen70900.bin`、`gen70900_sqe.fw`、`gen70900_aqe.fw`、`gen70900_zap.mbn`）、WCN7850 固件（`amss20.bin`、`regdb*.bin`、`bd*.elf`、`phy_ucode20.elf`、`*.gwfw`）、Iris33 固件（`vpu33_4v.mbn`）及调制解调器/IPA 固件——**包括任何转换为 C 字节数组生成的中间源码（如 `*GpuFirmware.c`）均禁止入库**。
3. **启动镜像与编译产物**：`*.img`、`SILICIUM_UEFI*.fd`、`houji.dtb`、`*.adt`、`*.gpuaddon`、`*.dylib`、`*.o`、`*.a`。
4. **设备与个人账号私密凭证**：`UNIXNU_UNIQUE_CHIP_ID`、个人 FairPlay 凭证（`credential.bin`、`SC Info.sidb`、含 `__FP_SEED` 段的任何本地内核或启动镜像）、设备配对证书、API Token 或 SSH 私钥。

---

## 二、允许入库 vs 严禁入库对照表

| 类别 | 允许提交（源码 / 元数据） | 严禁提交或公开发布 |
| :--- | :--- | :--- |
| **内核与驱动** | `patches/xnu-11417/*.patch`、`patches/drivers/**`、`patches/mesa/**`、`drivers/**`、`package-gpu/**` | `kernel.macho`、`*.o`、`*.a`、`*.dylib`、`*.gpuaddon` |
| **Apple 系统输入** | `profiles/os/ios-18.6.2-22G100/profile.toml` 与 `proprietary-files.txt` 中的官方 URL/校验声明 | `.ipsw`、`.dmg`、`kernelcache*`、`*.trustcache`、`air-cache.nmpack` |
| **厂商专有固件** | `proprietary-files.txt`、`scripts/data/houji-adreno-inputs.json`、提取与嵌入脚本 | `*.bin`、`*.fw`、`*.mbn`、`*.elf`、`*.gwfw`、`*GpuFirmware.c` |
| **UEFI 与镜像** | `patches/uefi/**`、`uefi/sharkyboot/*.{c,py}`、`scripts/pack-ios18-boot.py`、`scripts/make-houji-ios18-bootimg.py` | `*.img`、`*.fd`、`*.dtb`、`*.adt`、`*.dbr` |
| **FairPlay / 账号** | `tools/sapd/` 源码、`scripts/embed-fp-seed.py`、`patches/xnu-11417/zzyz8-houji-fp-seed.patch` | 个人 `credential.bin`、`sidb.bin`、含 `__FP_SEED` 的本地镜像 |

---

## 三、本地私有构建与纯净镜像隔离

- 若本地使用 `scripts/pack-ios18-boot.py --fp-seed` 内嵌了个人 FairPlay 种子，生成的镜像属于**严格私有文件**，仅限本人在自有设备使用，绝不可对外传输或分享。
- 对外交流或归档共享构建方法时，必须确保未启用 `--fp-seed`（可通过 `otool -l kernel-final.macho | grep __FP_SEED` 确认零匹配），且遵循“仅分享源码与补丁、由构建者在本地提取官方输入自行打包”的原则。

---

## 四、GitHub Actions 权限与数据流约束

1. 所有工作流均强制声明最小只读权限 `permissions: contents: read`，禁止自动推送分支或发布公开 Release。
2. 外部固件与官方 IPSW 成员仅在临时 Runner 空间内流式拉取与即时编译，构建产物保留期受限且仅作源码构建验证使用。
