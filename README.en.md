<div align="center">

# UniXNU-houji

**iOS 18.6.2 (`22G100`, `arm64e`) Community Device Port for Xiaomi 14 (`houji`, SM8650)**

<p>
  <img src="https://img.shields.io/badge/Device-Xiaomi%2014%20(SM8650)-1f2937?style=flat-square" alt="Device" />
  <img src="https://img.shields.io/badge/OS-iOS%2018.6.2%20(22G100)-0f4c81?style=flat-square" alt="OS" />
  <img src="https://img.shields.io/badge/Kernel-xnu--11417.140.69-374151?style=flat-square" alt="Kernel" />
  <img src="https://img.shields.io/badge/Graphics-NativeMetal%20V2-1d4ed8?style=flat-square" alt="Graphics" />
  <img src="https://img.shields.io/badge/Display-120%20Hz%20UBWC%204.0-047857?style=flat-square" alt="Display" />
</p>

<p>
  <a href="README.md">简体中文</a> &nbsp;|&nbsp; <strong>English</strong>
</p>

<p>
  <a href="#platform-overview">Overview</a> &nbsp;·&nbsp;
  <a href="#screenshots">Screenshots</a> &nbsp;·&nbsp;
  <a href="#hardware-status">Hardware Status</a> &nbsp;·&nbsp;
  <a href="#repository-layout">Layout</a> &nbsp;·&nbsp;
  <a href="#quick-build">Build &amp; Docs</a> &nbsp;·&nbsp;
  <a href="#acknowledgments">Acknowledgments</a>
</p>

</div>

---

Community [UniXNU](https://github.com/UniXNU/UniXNU) board port enabling **iOS 18.6.2 (`22G100`, `arm64e`, 4 KiB pages)** on **Xiaomi 14 (`houji`, Snapdragon 8 Gen 3 / SM8650)**.

> [!IMPORTANT]
> This repository hosts only open-source kernel patches, board drivers, userland adapters, packaging scripts, and documentation. No Apple IPSW/system images, proprietary firmware, prebuilt binaries, boot images, or personal credentials are included. See [Compliance &amp; Redistribution](docs/compliance-and-redistribution.md).

<br />

<h2 id="platform-overview" align="center">Platform Overview</h2>

| Specification | Details |
| :--- | :--- |
| **Target Device** | Xiaomi 14 (`houji`, SM8650 / Adreno 750 / WCN7850 / UFS 4.0) |
| **Target OS** | iOS 18.6.2 (`22G100`, `arm64e`, 4 KiB pages) |
| **Kernel** | `xnu-11417.140.69` (Darwin 24.6.0) + 34-root `XnuPrelink` |
| **Device Identity** | `iPhone15,2` (`D73AP`, Dynamic Island &amp; 120 Hz geometry) |
| **Graphics Stack** | `Adreno740` kernel driver + `UniXNU/NativeMetal` V2 |
| **License** | Multi-license open-source collection; see [COPYING.md](COPYING.md) |

<br />

<h2 id="screenshots" align="center">Screenshots</h2>

<p align="center"><sub>Captured directly on Xiaomi 14 (<code>houji</code>) running iOS 18.6.2 (<code>22G100</code>); personal account details redacted.</sub></p>

<table>
  <tr>
    <th align="center" width="33%">Home Screen</th>
    <th align="center" width="33%">Control Center</th>
    <th align="center" width="33%">Settings</th>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="docs/assets/01-homescreen.jpg" width="100%" alt="Home Screen" /></td>
    <td align="center" width="33%"><img src="docs/assets/02-control-center.jpg" width="100%" alt="Control Center" /></td>
    <td align="center" width="33%"><img src="docs/assets/03-settings.jpg" width="100%" alt="Settings" /></td>
  </tr>
  <tr>
    <th align="center" width="33%">Bluetooth</th>
    <th align="center" width="33%">About</th>
    <th align="center" width="33%">App Store</th>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="docs/assets/06-bluetooth.jpg" width="100%" alt="Bluetooth" /></td>
    <td align="center" width="33%"><img src="docs/assets/04-about.jpg" width="100%" alt="About" /></td>
    <td align="center" width="33%"><img src="docs/assets/05-appstore.jpg" width="100%" alt="App Store" /></td>
  </tr>
</table>

<br />

<h2 id="hardware-status" align="center">Hardware &amp; Feature Status (iOS 18.6.2)</h2>

<p align="center"><sub>Ordered by subsystem priority; see <a href="docs/roadmap.md">Development Roadmap</a> for planned work.</sub></p>

| Item | Status | Key Features |
| :--- | :---: | :--- |
| CPU | ✅ Working | SM8650 8-core (`1×X4 + 5×A720 + 2×A520`), `arm64e` PAC, Edge sched, 4-domain DVFS, TSENS thermal |
| GPU | ✅ Working | Adreno 750 (`NativeMetal` V2), GMEM / MSAA / UBWC 4.0, coherent memory, precompiled shader seed |
| Cellular, SMS &amp; Voice | ✅ Working | SM8650 MPSS baseband + IPA v5.5 aggregation, **Dual-SIM (DSDS) 5G NR / 4G LTE switchable data** &amp; SMS, **5G SA VoNR / 4G VoLTE two-way calls** (`VoiceOnAP`, instant earpiece/speaker switch, in-call ear blanking, Airplane Mode recovery) |
| Wi-Fi &amp; Hotspot | ✅ Working | WCN7850 2.4/5 GHz (VHT80 2×2 MIMO), auto-join, 5 GHz multi-client Personal Hotspot |
| Display | ✅ Working | 120 Hz, DPU 10.0 UBWC 4.0 direct scanout, hardware VSync, landscape rotation &amp; wallpaper blur fix, D73AP Dynamic Island &amp; corners |
| Storage | ✅ Working | Native UFS 4.0 (32-slot zero-copy DMA), dedicated `sda34` root, 100 GiB persistent APFS Data |
| Boot &amp; Dual-Boot | ✅ Working | RAM-only Fastboot boot; SharkyBoot standalone UEFI dual-boot menu (HyperOS untouched) |
| Touch | ✅ Working | S3910 SPI multi-touch, full-screen home swipe, multitasking hover, edge-back gestures |
| Apple Services | ✅ Working | Apple ID / iCloud, App Store downloads with on-device decrypt &amp; re-sign, opt-in local seed recovery |
| Video Codec | ✅ Working | `Iris33` (VPU3.3) + `VideoToolbox` hardware decode (H.264 / HEVC) &amp; camera H.264 hardware video recording encode |
| Speaker &amp; Earpiece Audio | ✅ Working | ADSP AudioReach + dual CS35L41 stereo speakers &amp; `GPIO 70` native earpiece switch, `HoujiAudio` HAL (`Speaker`/`Receiver`) with volume &amp; mute sync |
| Backlight &amp; Power | ✅ Working | Native `CoreBrightness` auto-brightness (OLED leakage compensation) &amp; slider sync, auto-sleep/wake, PMIC telemetry |
| Physical Buttons | ✅ Working | Power lock &amp; reliable single-press wake (with bidirectional RTW interlock), volume control &amp; UEFI menu navigation |
| Haptics | ✅ Working | PM8550B linear actuator, native `Actuator` feedback (long-press / typing / charging / toggles) |
| Flashlight | ✅ Working | PM8550 flash + `AVFlashlight`, multi-step brightness via Lock Screen, Control Center &amp; Island |
| USB | ✅ Working | DWC3 Device, Apple `usbmuxd` / `lockdownd`, host trust pairing &amp; low-latency debugging |
| Keyboard Layout | ✅ Working | Full-screen width calibration &amp; centering across system and third-party apps |
| Location &amp; Sensors | ✅ Working | MPSS `QMI_LOC` GPS; ADSP `sensorspd` + SSC hub (auto-rotation, Xiaomi 14 `akm_rotv` 25 Hz compass, native auto-brightness, low-pass filtered raise-to-wake, in-call proximity ear-blanking) |
| Microphone | ✅ Working | `WCD939x` SoundWire + AudioReach `CODEC_DMA` 48 kHz capture, dedicated built-in `Codec` HAL input (Voice Memos record &amp; playback) |
| Bluetooth | ✅ Working | Native WCN7850 BT 5.x (QUP2_SE6 3 Mbaud UART DMA + IBS wake), Classic/BLE discovery &amp; pairing, A2DP speaker/headphone playback &amp; OFF/ON power cycle |
| Passcode | ⏳ Planned | Persistent Keybag &amp; lock-screen authentication |
| Camera (Quad-Cam) | 🔧 Needs Tuning | **Basic photo capture &amp; video recording working**; SM8650 Dual `IFE-Lite` + Adreno 750 Metal ISP + Iris33 H.264 recording, rear `0.6x / 1x / 2x / 3.2x` (`OVX9000` / `S5KJN1`) &amp; front `OV32B40` (multi-lens zoom transition, AF &amp; image quality under ongoing optimization) |
| Face ID | ⏳ Planned | Front camera stream integration with `BiometricKit` enrollment &amp; unlock |

<br />

<h2 id="repository-layout" align="center">Repository Layout</h2>

```text
.
├── board.toml                  # Board declaration, UniXNU packaging config & firmware checksums
├── unixnu.local.toml.example   # Local builder overrides template (unixnu.local.toml is git-ignored)
├── configs/                    # XNU kernel defconfig (houji_ios18_defconfig)
├── dts/ & soc/sm8650/          # Xiaomi 14 (SM8650) device tree sources
├── profiles/os/                # iOS 18.6.2 (22G100) OS profile & D73AP ADT template
├── drivers/ & package-gpu/     # Board kernel drivers (Camera Dual IFE-Lite, Display/DPU10/HID, Bluetooth, Iris33, USB, UFS/ADSP/Baseband/Audio/Torch/Haptics, Adreno 750)
├── patches/                    # xnu-11417 (112 patches), NativeMetal V2 (9 patches), Adreno740, GopFramebuffer, RamBlock, Mesa IR3, UEFI, XnuPrelink, UniXNU
├── uefi/sharkyboot/            # Standalone dual-boot UEFI menu source & assembly scripts
├── tools/ & userland/          # Quad-Camera HAL (HoujiCameraHal / Metal ISP), CoreAudio HAL (HoujiAudio), VoiceOnAP cellular voice shim, account/decrypt services (sapd), Bluetooth Type0/BlueTool, GPS Eureka & keyboard/haptics userland shims
├── scripts/                    # One-click packager, workspace prep, driver/NativeMetal builders & 5-stage packer
├── proprietary-files.txt       # External proprietary inputs manifest (metadata only; no binaries)
├── COPYING.md                  # Per-directory open-source licenses & notices
└── docs/                       # Build guide, compliance policy, module docs, roadmap & screenshots
```

<br />

<h2 id="quick-build" align="center">Quick Build &amp; Documentation</h2>

With pinned `UniXNU` and `Kizashi3/uefi-houji` checkouts beside this repository on macOS, initialize and verify/package in two commands (full host requirements &amp; step-by-step guide in [One-Click Packaging Guide](docs/one-click-packaging.md) and [Build &amp; Packaging Guide](docs/build-guide.md)):

```bash
# 1. Idempotently inject iOS 18.6.2 profile & patches into local ../UniXNU (upstream untouched)
python3 scripts/prepare-unixnu-workspace.py --unixnu ../UniXNU

# 2. Verify patch series & config (remove --no-deps --check and configure unixnu.local.toml to build)
scripts/package.sh --no-deps --check
```

<h3 align="center">Documentation (<code>docs/</code>)</h3>

| Document | Summary |
| :--- | :--- |
| [docs/README.md](docs/README.md) | Master documentation and module index |
| [docs/one-click-packaging.md](docs/one-click-packaging.md) | `scripts/package.sh` one-click packaging guide: macOS host setup, firmware &amp; `unixnu.local.toml`, RAM-boot &amp; troubleshooting |
| [docs/build-guide.md](docs/build-guide.md) | End-to-end build guide: upstream sync, kernel, `NativeMetal` V2, shader seed &amp; boot image |
| [docs/compliance-and-redistribution.md](docs/compliance-and-redistribution.md) | Policy boundary for proprietary firmware, Apple assets &amp; private credentials |
| [docs/appstore-fairplay-guide.md](docs/appstore-fairplay-guide.md) | Apple ID / iCloud auth relay, App Store auto-decryption &amp; local seed recovery |
| [docs/roadmap.md](docs/roadmap.md) | Roadmap for remaining hardware subsystems |
| [docs/modules/boot-and-uefi.md](docs/modules/boot-and-uefi.md) | DarwinBoot UEFI, MPSS memory reservation &amp; SharkyBoot dual-boot |
| [docs/modules/kernel-and-prelink.md](docs/modules/kernel-and-prelink.md) | `xnu-11417` patches, 34-root `XnuPrelink`, 4K AMFI &amp; edge-gesture patches |
| [docs/modules/display-and-graphics.md](docs/modules/display-and-graphics.md) | DPU 10.0 UBWC 4.0, Adreno 750, `NativeMetal` V2 &amp; Iris33 video decode |
| [docs/modules/storage-usb-input.md](docs/modules/storage-usb-input.md) | UFS 4.0, persistent APFS, DWC3 USB, S3910 touch, SSC sensor hub, buttons &amp; keyboard layout |
| [docs/modules/connectivity-and-cellular.md](docs/modules/connectivity-and-cellular.md) | WCN7850 Wi-Fi / 5 GHz hotspot, native WCN7850 Bluetooth &amp; A2DP, MPSS 5G/4G baseband, VoLTE/VoNR voice calls, IPA v5.5 &amp; GPS |
| [docs/modules/audio-haptics-power.md](docs/modules/audio-haptics-power.md) | AudioReach stereo speakers &amp; WCD939x mic, PM8550 flashlight, PM8550B haptics &amp; thermal/power |

<h3 align="center">Build &amp; Packaging Scripts</h3>

| Stage | Scripts | Purpose |
| :--- | :--- | :--- |
| **One-Click Release** | [`prepare-unixnu-workspace.py`](scripts/prepare-unixnu-workspace.py) / [`package.sh`](scripts/package.sh) / [`board.toml`](board.toml) / [`unixnu.local.toml.example`](unixnu.local.toml.example) | Standard UniXNU `release` flow orchestrating deps, patches, kernel, runtime ([`build-houji-runtime.py`](scripts/build-houji-runtime.py)), post-prelink ([`prelink-and-postprocess-houji.py`](scripts/prelink-and-postprocess-houji.py)) &amp; `boot.img` verify |
| **Firmware Extraction** | [`download-houji-firmware.py`](scripts/download-houji-firmware.py) / [`extract-houji-firmware.py`](scripts/extract-houji-firmware.py) | Streams &amp; verifies local GPU firmware into `.cache/firmware/` per `board.toml` |
| **Kernel Driver Archives** | [`build-houji-source-storage.py`](scripts/build-houji-source-storage.py) / [`build-houji-display-hid.py`](scripts/build-houji-display-hid.py) / [`build-houji-gpu.py`](scripts/build-houji-gpu.py) / [`build-houji-usb.py`](scripts/build-houji-usb.py) / [`build-houji-iris.py`](scripts/build-houji-iris.py) | Builds static libraries for UFS/ADSP/Baseband/Audio/Torch/Haptics, Display/Touch, GPU, USB &amp; Iris33 |
| **Graphics &amp; Shaders** | [`build-houji-nativemetal.py`](scripts/build-houji-nativemetal.py) / [`build-houji-air-seed.py`](scripts/build-houji-air-seed.py) | Builds 4 KiB-signed `NativeAdrenoMetal.bundle` &amp; optional offline `air-cache.nmpack` seed |
| **Userland Components** | [`build-houji-camera-hal.py`](scripts/build-houji-camera-hal.py) / [`build-houji-audio-hal.py`](scripts/build-houji-audio-hal.py) / [`tools/audio/build-houji-audio-hal.py`](tools/audio/build-houji-audio-hal.py) / [`tools/sapd/build-macos-ios.sh`](tools/sapd/build-macos-ios.sh) | Builds `HoujiCameraHal.dylib` (Metal ISP), CoreAudio `HoujiAudio.driver` HAL &amp; account/decryption services |
| **Addon &amp; Boot Packing** | [`pack-nativemetal-addon.py`](scripts/pack-nativemetal-addon.py) / [`pack-ios18-boot.py`](scripts/pack-ios18-boot.py) / [`make-houji-ios18-bootimg.py`](scripts/make-houji-ios18-bootimg.py) | Packs `NGPUADD2` + TrustCache, runs 5-stage prelink post-processing &amp; `CRC32`-locked `boot.img` |
| **Dual-Boot UEFI** | [`patch_silent_uefi.py`](uefi/sharkyboot/patch_silent_uefi.py) / [`patch_dualboot_img.py`](uefi/sharkyboot/patch_dualboot_img.py) | Silences UEFI bring-up and assembles standalone dual-boot `boot_a` with `SharkyBootDxe.c` |

<br />

<h2 id="acknowledgments" align="center">Acknowledgments &amp; Licensing</h2>

This port builds upon the frameworks, drivers, toolchains, and research of:

- **Core Framework &amp; Graphics**: [UniXNU](https://github.com/UniXNU/UniXNU), [UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal), [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium), [Apple Open Source](https://github.com/apple-oss-distributions), [Linux Kernel](https://github.com/torvalds/linux), [Mesa / Freedreno](https://gitlab.freedesktop.org/mesa/mesa).
- **Snapdragon Bring-up References**: [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), RedMagic (`NX769J` / `NX789J`), `coachz` baseband bridging research, and community Snapdragon iOS porting projects.
- **Ecosystem &amp; Tooling**: [unfairplay](https://github.com/DrWhax/unfairplay), [fairplay-decrypt](https://github.com/EthanArbuckle/fairplay-decrypt), [ipatool](https://github.com/majd/ipatool), [apple-auth](https://github.com/apple-auth/apple-auth), [Unicorn Engine](https://github.com/unicorn-engine/unicorn), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [Procursus ldid](https://github.com/ProcursusTeam/ldid), [blacktop/ipsw](https://github.com/blacktop/ipsw).

All upstream copyright notices and license terms are preserved per directory and file; see [COPYING.md](COPYING.md).

<br />

<h2 id="disclaimer" align="center">Disclaimer</h2>

> [!WARNING]
> This project is strictly for technical research and educational experimentation. Unlocking the bootloader, repartitioning storage, or booting unofficial system software carries a risk of data loss. Always back up stock partitions and personal data before proceeding. Not affiliated with Apple Inc., Xiaomi Corporation, or Qualcomm Incorporated.
