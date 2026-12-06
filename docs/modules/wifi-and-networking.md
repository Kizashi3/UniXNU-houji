# WCN7850 原生 Wi-Fi 与网络协议栈

本文档说明 Xiaomi 14（SM8650 + **Qualcomm WCN7850**）在 iOS 16.7.16 下运行的原生 PCIe/MHI/QMI/WMI 双频 Wi-Fi 驱动、安全认证与 iOS 16 网络协议栈适配。

---

## 一、核心源码位置

| 文件 | 职责 |
| --- | --- |
| `patches/xnu/houji-wifi-native.patch` | `HoujiWiFi` 内核驱动（PCIe/MHI 引导、QMI 握手、WMI 控制面、HTT/CE/TCL/REO 数据面与 BearSSL WPA3-SAE）、`HoujiPlatformResources` 与 `HoujiPlatformQmp` |
| `scripts/houji-wifi-config.json` & `scripts/register-houji-wifi.py` | 将 `HoujiWiFi` 翻译单元与 BearSSL 密码文件注册至 XNU 构建配置及 `KernelConfigTables` |
| `patches/xnu/zzz-houji-ios16-necp-interface.patch` | 适配 iOS 16 `necp_client` 接口匹配 ABI |
| `patches/xnu/inpcblist-heap.patch` | 修复网络 PCB 列表查询内核栈过大问题 |
| `scripts/make-houji-wifi-runtime-pack.py` | 本地将 4 个原厂 WCN7850 固件打包为 `GWFWPK1` 容器并生成 SHA-256 校验头 |
| `scripts/embed-wifi-firmware.py` & `scripts/embed-wifi-firmware-ci.py` | 打包期校验摘要后将本地固件容器追加为只读 `__WIFI_FW` Mach-O 段 |

---

## 二、硬件接口与内存一致性设计

- **总线与控制链路**：通过 SM8650 PCIe 控制器对接 WCN7850 芯片，顺序完成电源轨与时钟协商、MHI 固件加载（`amss20.bin`、`regdb.bin`、`bd_n3.elf`、`phy_ucode20.elf`）、QMI 目标能力与内存段分配、以及 WMI 无线电/虚拟接口（VDEV）初始化。
- **DMA 内存域与环表布局**：
  - Wi-Fi DMA 共享区采用 Normal Non-Cacheable（Write-Combine）映射，兼容硬件与软件对非对齐信标/数据帧的解析访问；
  - 采用**32 位原子 DMA 影子指针**与**严格非重叠的环描述符布局**，消除多核 SMP 并发访问时的环错位与竞争损坏。
- **双频与安全认证**：
  - 发布标准 `en0` / `IONetworkInterface` / `IONetworkStack` 及 `IO80211` 兼容接口，支持 **`5 GHz` 与 `2.4 GHz` 双频扫描、连接与无缝切换**；
  - 内联精简 BearSSL 密码原语（以 `-mgeneral-regs-only` 编译于内核态），支持 WPA2-PSK 与 WPA3-SAE 认证，并支持重启后 Wi-Fi 凭证在 `225 GiB` 可写 Data 卷上的持久化。
- **节能与连接稳定**：启用 STA Powersave 节能与空闲扫描节流，兼顾网页浏览/后台连接稳定性与待机功耗。

---

## 三、合规的外部固件段机制（`__WIFI_FW`）

为严格遵守 UniXNU「专有固件绝不入库」规则，WCN7850 驱动在编译期与运行期采用「**源码仅存摘要，打包期本地注入只读段**」的解耦设计：

1. Git 仓库与 CI 编译产出的 `kernel.macho` 中**不含任何 1 字节高通 Wi-Fi 固件**，仅包含由 4 个原厂固件计算出的 32 字节 SHA-256 锚点摘要；
2. 构建者本地从自持 Xiaomi 14 提取 4 个固件文件（见 [proprietary-files.txt](../../proprietary-files.txt)），使用 `scripts/make-houji-wifi-runtime-pack.py` 生成本地 `houji-wcn7850.gwfw`；
3. 在最终宿主机镜像组装阶段，`scripts/embed-wifi-firmware-ci.py` 验证固件包 SHA-256 与内核内置摘要完全一致后，才利用 Mach-O 头部预留空间追加只读 `__WIFI_FW` 段；
4. 启动时内核将该段映射为只读物理内存并再次校验完整 SHA-256 后加载至 WCN7850。
