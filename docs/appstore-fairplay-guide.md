# App Store 登录、端侧自动解密与本地凭证恢复说明

本文档说明 Xiaomi 14（`houji`）在 iOS 18.6.2（`22G100`）上启用 Apple ID / iCloud 登录、App Store 应用安装以及端侧自动解密重签的工作原理与标准操作流程。

> **隐私与合规警告**：本流程涉及个人 Apple ID 与本机 FairPlay 凭证。所有个人导出的凭证文件及启用 `--fp-seed` 打包的镜像均仅限本人在个人设备上使用，**严禁提交至任何 Git 仓库或分享给他人**。

---

## 一、工作原理概览

整个流程由四个协同模块构成：

1. **账号认证与首次登录（`redwood_anisetted` + `sapd-ios`）**：
   - 机内守护进程提供本地 Anisette / Store AMD 服务；
   - 新数据卷首次登录 Apple ID 时，通过 USB（`usbmuxd`）临时连接一次 macOS 宿主机运行 `AAAbsintheSigner` 认证中继；登录成功后凭据持久化保存在本机 APFS Data 卷，后续重启不再需要连接电脑。
2. **App Store 购买与明文包适配（`libhouji-mescal.dylib`）**：
   - 修复设备 GUID 与硬件平台标识（`t8120`）；
   - 在商店购买请求阶段移除与非原厂安全芯片冲突的 `kbsync` 字段；
   - 适配 iOS 18 `AppInstallDownloadTask` / `AppInstallInstallTask`，确保下载的安装包与 `.sinf` 正常落盘。
3. **端侧自动解密与重签（`redwood_anisetted --fpdec` + `ldid`）**：
   - 通过 `kqueue` 持续监听 `/private/var/containers/Bundle/Application/`；
   - 当 `/private/var/hakios/fairplay/` 中存在本人对应的 16 字节凭证文件后，新安装应用会在数秒内自动完成 4 KiB 页解密，并调用 4 KiB 签名的 `ldid`（保留原始 Entitlements 并生成 iOS 18 DER Entitlements）完成本地 ad-hoc 重签。
4. **内核 AMFI 验证适配（`scripts/patch-22G100-4k-amfi.py`）**：
   - 打包阶段在 `AppleMobileFileIntegrity` 中打入 8 字节精准补丁，放行经本地重签的 App Store 应用主程序与动态库通过 `LibraryConstraints` 校验。

---

## 二、标准配置流程

### 步骤 1：首次登录 Apple ID（每个新 Data 卷仅需一次）

1. 启动系统并连接 Wi-Fi，通过 USB 将手机连接至已安装 Apple Mobile Device Service（`usbmuxd`）的电脑。
2. 在 macOS 宿主机或虚拟机启动认证中继，并通过 USB 端口转发将设备中继端口映射至 macOS。
3. 在手机 **设置 → 登录 iPhone**（或 **App Store**）完成 Apple ID 与双重认证登录，完成后即可关闭中继。
4. 在 App Store 下载任意一个免费或已购应用并确认图标落盘至桌面。

### 步骤 2：为当前 Apple ID 提取个人解密凭证（每个账号仅需一次）

1. 通过 USB 连接至设备本地服务接口 `GET /v1/fairplay/sinf`，导出任一已安装应用的 `.sinf` 文件。
2. 在本人使用的 Apple Silicon Mac 上，打开 **音乐（Music.app）**，通过菜单栏 **帐户 → 授权 → 授权这台电脑** 使用同一 Apple ID 完成授权，随后导出 `/private/var/db/fpsd/SC Info/SC Info.sidb` 与本机网卡 MAC 地址。
3. 使用开源工具离线解码生成 16 字节个人凭证文件（命名格式 `<8hex_user>_<8hex_key>.bin`）。
4. 若使用临时 Mac 实例，确认生成并通过校验后应立即取消电脑授权、退出账号并彻底清除导出目录与 `SC Info`。

### 步骤 3：导入凭证并启用自动解密

通过 USB 向设备本地服务发送：

- `POST /v1/fairplay/credential`
- JSON 请求体：`{"name": "<8hex_user>_<8hex_key>.bin", "data_b64": "<Base64编码的16字节凭证>"}`

服务会以 `0600` 权限将其持久化写入 `/private/var/hakios/fairplay/` 并立即扫描解密已安装应用。通过 `GET /v1/fairplay/status` 确认 `cred_count >= 1`、`watcher_active: true`、`errors: 0` 后，点击桌面应用图标即可原生启动。

---

## 三、可选：本地私有 `__FP_SEED` 格盘自恢复机制

为避免重建 APFS Data 卷后重复手工导入凭证，本仓库提供可选的纯本地自恢复机制（`patches/xnu-11417/zzyz8-houji-fp-seed.patch` + `scripts/embed-fp-seed.py`）：

- 在本地运行 `scripts/pack-ios18-boot.py` 时显式传入 `--fp-seed <本地私有目录>`，可将个人凭证安全嵌入内核只读段 `__FP_SEED`；
- 系统挂载 Data 卷后、`launchd` 启动前会自动补齐缺失的 `/private/var/hakios/fairplay/` 文件（`0600` 权限）；
- **默认不启用**，不传 `--fp-seed` 打包出的内核与镜像完全不含 `__FP_SEED` 段。

---

## 四、常见问题排查

| 现象 | 排查方向 |
| :--- | :--- |
| App Store 点击获取后转圈回退 | 检查 `libhouji-mescal.dylib` 是否已正常注入 `appstored` 及 TrustCache CDHash 是否同步更新 |
| 刚下载完毕立即点开闪退，数秒后恢复正常 | 后台 `kqueue` 解密重签正在执行（大型应用约需 2–5 秒），属正常现象 |
| 状态接口返回 `resign_failed` | 确认 `ldid` 已采用 4 KiB 页签、含 `storage.AppBundles` 权限且使用 SHA-256 CDHash 加入 TrustCache |
| 解密成功但启动时崩溃 | 确认 `pack-ios18-boot.py` Stage 2（`patch-22G100-4k-amfi.py`）已正常执行 |
