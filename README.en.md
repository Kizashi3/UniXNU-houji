# UniXNU-houji — iOS 18.6.2 Device Port for Xiaomi 14 (`houji`, SM8650)

[简体中文](README.md) | English

An independent community device support repository for running **iOS 18.6.2 (`22G100`, `arm64e`, 4 KiB pages)** on the **Xiaomi 14 (`houji`, Qualcomm Snapdragon 8 Gen 3 / SM8650)** under the [UniXNU](https://github.com/UniXNU/UniXNU) framework.

This repository contains **source code, kernel/driver patches, build scripts, and documentation only**. In accordance with UniXNU redistribution policy, **no Apple IPSW/disk images, Qualcomm or OEM proprietary firmware blobs, compiled binaries, boot images, or personal credentials are included**. See [Compliance and Redistribution Policy](docs/compliance-and-redistribution.md).

---

## Platform Overview

| Item | Specification |
| :--- | :--- |
| **Target Device** | Xiaomi 14 (`houji`, Qualcomm SM8650 / Adreno 750 / WCN7850 / UFS 4.0) |
| **Target OS** | iOS 18.6.2 (Build `22G100`, `arm64e`, 4 KiB virtual pages) |
| **Kernel** | `xnu-11417.140.69` (Darwin 24.6.0) with 34-root `XnuPrelink` |
| **Device Profile** | `iPhone15,2` (`D73AP`, Dynamic Island & 120 Hz edge-to-edge display geometry) |
| **Graphics Stack** | `Adreno740` kernel driver + `UniXNU/NativeMetal` (native Metal pipeline, no translation layer) |
| **License** | Multi-license open-source components; see [COPYING.md](COPYING.md) |

---

## Screenshots

<table>
  <tr>
    <th align="center" width="20%">Home Screen</th>
    <th align="center" width="20%">Control Center</th>
    <th align="center" width="20%">Settings</th>
    <th align="center" width="20%">About</th>
    <th align="center" width="20%">App Store</th>
  </tr>
  <tr>
    <td align="center" width="20%"><img src="docs/assets/01-homescreen.jpg" width="100%" alt="Home Screen" /></td>
    <td align="center" width="20%"><img src="docs/assets/02-control-center.jpg" width="100%" alt="Control Center" /></td>
    <td align="center" width="20%"><img src="docs/assets/03-settings.jpg" width="100%" alt="Settings" /></td>
    <td align="center" width="20%"><img src="docs/assets/04-about.jpg" width="100%" alt="About" /></td>
    <td align="center" width="20%"><img src="docs/assets/05-appstore.jpg" width="100%" alt="App Store" /></td>
  </tr>
</table>

---

## Verified Capabilities

Every item listed below has been verified end-to-end on physical Xiaomi 14 (`houji`) hardware.

| Subsystem | Verification Summary |
| :--- | :--- |
| **Boot & Dual-Boot** | Supports non-destructive RAM-only Fastboot booting without modifying stock partitions; also provides a standalone UEFI dual-boot menu (`SharkyBoot`) that preserves stock HyperOS and cold-boots iOS 18.6.2, HyperOS, Recovery, or Fastboot untethered via hardware keys. |
| **Storage & Persistence** | Native SM8650 UFS 4.0 controller driver (multi-slot concurrent queues with zero-copy DMA) mounting a read-only system volume and a persistent 100 GiB writable APFS Data volume on a dedicated partition (`sda34`); installed applications, media, and settings persist across reboots with working storage breakdown and device capacity reporting. |
| **Display Output** | Native SM8650 DPU 10.0 hardware scanout (UBWC 4.0 compressed framebuffers and hardware-interrupt VSync enabled by default) up to 120 Hz, presenting `iPhone15,2` (`D73AP`) Dynamic Island, rounded corners, and status bar layout. |
| **Backlight Control** | Integrated with native brightness control for smooth physical backlight adjustment from Control Center and Settings, along with screen-off sleep and wake. |
| **Touch & Gestures** | Native S3910 touch controller driver supporting multi-touch and full-screen edge gestures (swipe home, app switcher, edge back, Control Center, and Notification Center). |
| **Hardware Keys** | Side power button supports lock and low-latency single-press wake from sleep; volume buttons control system volume and navigate the UEFI boot menu. |
| **Linear Haptics** | Native PM8550B high-voltage linear actuator driver exposed as a built-in `Actuator` CoreAudio/CoreHaptics device, delivering responsive tactile feedback across home-screen long-press, typing, charging, toggles, and power-off prompts. |
| **Flashlight** | Native PM8550 flash LED driver bridged to `AVFlashlight`, supporting on/off switching and multi-level brightness adjustment from the Lock Screen, Control Center, and Dynamic Island with current clamping and shutdown safety reset. |
| **Graphics Pipeline** | Adreno 750 kernel driver paired with `UniXNU/NativeMetal` (GMEM tiled rendering, 2x/4x MSAA framebuffer fetch, hardware visibility streams, UBWC 4.0, IO-coherent buffers, and precompiled shader seed cache) driving system animations, live wallpapers, Apple Maps, and third-party Metal apps natively. |
| **Hardware Video Decode** | SM8650 Iris33 (VPU3.3) video engine bridged to `VideoToolbox`, supporting hardware-accelerated H.264 and HEVC decoding across mainstream video apps and web browsers. |
| **Wi-Fi & Hotspot** | Native WCN7850 wireless driver (2.4 GHz / 5 GHz, 802.11ac VHT80 2x2 MIMO) with automatic reconnection to saved networks on boot; supports 5 GHz Personal Hotspot sharing for multiple concurrent clients with automatic STA recovery upon disabling. |
| **Cellular Data & SMS** | SM8650 MPSS baseband and IPA v5.5 hardware aggregation pipeline supporting 5G NR / 4G LTE mobile data, RAT switching, Airplane Mode recovery, and SMS messaging via Messages. |
| **Stereo Speakers** | ADSP AudioReach playback pipeline paired with dual CS35L41 amplifiers driving the top and bottom stereo speakers, exposed as a native built-in speaker with hardware button, Control Center slider, and mute support. |
| **Keyboard Layout** | System-wide keyboard width calibration and centering matched to panel geometry with zero-lag input. |
| **USB & Diagnostics** | Native SM8650 DWC3 controller implementing standard Apple USB device protocols (`usbmuxd` / `lockdownd`), supporting host trust pairing, live syslog capture, and low-overhead USB screen preview and diagnostic input. |
| **Thermal & Power** | SM8650 TSENS thermal monitoring, 4-domain CPU/GPU dynamic frequency scaling, and PMIC battery/charging telemetry integrated with native `thermalmonitord`. |
| **App Ecosystem & Accounts** | Supports Apple ID / iCloud sign-in (one-time initial device attestation via macOS relay, persisted locally thereafter), App Store downloads, and on-device automatic decryption/re-signing for native app launch, with optional strictly private local FairPlay seed self-recovery. |

---

## Planned Subsystems

The following hardware and OS features are not yet implemented and are tracked in the [Roadmap](docs/roadmap.md):

| Phase | Pending Capabilities |
| :---: | :--- |
| **Phase 1** | GPS Location Services (`QMI_LOC`), Sensor Hub Suite (Accelerometer / Gyroscope / Magnetometer / ALS / Proximity via ADSP SSC), Microphone Recording (AudioReach TX) |
| **Phase 2** | Bluetooth (WCN7850 HCI & A2DP Audio), VoLTE Cellular Voice Calls, Lock Screen Passcode (Persistent Keybag) |
| **Phase 3** | Front & Rear Camera System + ISP Pipeline, Face ID |

---

## Repository Layout

```text
.
├── board.toml                  # Board definition and official firmware metadata
├── configs/                    # XNU kernel defconfig (houji_ios18_defconfig)
├── dts/                        # Xiaomi 14 (SM8650) device tree sources
├── profiles/os/                # iOS 18.6.2 (22G100) OS profile and D73AP ADT template
├── drivers/                    # Board kernel drivers (Display/DPU10/HID, Iris33, USB, UFS/ADSP/Baseband/Audio/Torch/Haptics)
├── package-gpu/                # Adreno 750 power/GMU, CPU/GPU DVFS, and TSENS thermal package
├── patches/
│   ├── xnu-11417/              # xnu-11417.140.69 patch series
│   ├── drivers/                # NativeMetal V2, Adreno740, GopFramebuffer, and RamBlock patches
│   ├── mesa/                   # Adreno IR3 shader compiler optimization patches
│   ├── uefi/ & xnuprelink/     # DarwinBoot UEFI and XnuPrelink patches
│   └── unixnu/                 # UniXNU build framework iOS 18 support patches
├── uefi/sharkyboot/            # Standalone dual-boot UEFI menu source and packaging scripts
├── tools/                      # CoreAudio audio/haptics HAL plugin (tools/audio) and account/decryption tools (tools/sapd)
├── userland/                   # Keyboard geometry, flashlight, and haptics clock bridge library
├── scripts/                    # Driver build, NativeMetal V2 build, shader seed pack, and 5-stage boot packer scripts
├── proprietary-files.txt       # External proprietary inputs manifest (paths & verification only; zero blobs)
├── .github/workflows/          # Read-only GitHub Actions source build workflows
└── docs/                       # Build guide, subsystem documentation, compliance policy, and roadmap
```

---

## Documentation & Build Scripts

### Documentation (`docs/`)

| Document | Summary |
| :--- | :--- |
| [docs/README.md](docs/README.md) | Master index for all technical guides and subsystem documents |
| [docs/build-guide.md](docs/build-guide.md) | End-to-end instructions for fetching upstream sources, building XNU and `NativeMetal` V2, generating offline shader seeds, and packing boot images |
| [docs/compliance-and-redistribution.md](docs/compliance-and-redistribution.md) | Strict boundaries and non-redistribution rules for proprietary firmware, Apple assets, and personal credentials |
| [docs/appstore-fairplay-guide.md](docs/appstore-fairplay-guide.md) | Initial Apple ID / iCloud attestation relay, App Store installation, on-device automatic decryption/re-signing, and optional private seed recovery |
| [docs/roadmap.md](docs/roadmap.md) | Prioritized roadmap for remaining subsystems (GPS, sensors, microphone, Bluetooth, VoLTE, passcode, camera, Face ID) |
| [docs/modules/boot-and-uefi.md](docs/modules/boot-and-uefi.md) | DarwinBoot UEFI, SM8650 low-address MPSS reservation, RAM-only Fastboot booting, and SharkyBoot standalone dual-boot menu |
| [docs/modules/kernel-and-prelink.md](docs/modules/kernel-and-prelink.md) | `xnu-11417.140.69` patch series, 34-root `XnuPrelink`, 4 KiB AMFI, and edge-gesture latch patches |
| [docs/modules/display-and-graphics.md](docs/modules/display-and-graphics.md) | SM8650 DPU 10.0 UBWC 4.0 scanout, Adreno 750 kernel stack, `NativeMetal` V2, and Iris33 hardware video decode |
| [docs/modules/storage-usb-input.md](docs/modules/storage-usb-input.md) | UFS 4.0 32-slot zero-copy DMA, persistent APFS storage, DWC3 USB stack, S3910 touch, hardware keys, and keyboard layout |
| [docs/modules/connectivity-and-cellular.md](docs/modules/connectivity-and-cellular.md) | WCN7850 VHT80 Wi-Fi, 5 GHz SoftAP hotspot, MPSS 5G/4G baseband, and IPA v5.5 hardware data path |
| [docs/modules/audio-haptics-power.md](docs/modules/audio-haptics-power.md) | ADSP AudioReach + dual CS35L41 stereo speakers, PM8550 flashlight, PM8550B linear haptics, and TSENS/DVFS power management |

### Build & Packaging Scripts (`scripts/`, `tools/`, `uefi/`)

| Stage | Scripts | Description |
| :--- | :--- | :--- |
| **One-Click Packaging** | [`scripts/package.sh`](scripts/package.sh) / [`board.toml`](board.toml) / [`unixnu.local.toml.example`](unixnu.local.toml.example) | Standard UniXNU one-command release entrypoint (`unixnu release`) driven by `board.toml`, orchestrating deps, patches, kernel/UEFI (`Kizashi3/uefi-houji`), `NativeMetal` V2 runtime ([`build-houji-runtime.py`](scripts/build-houji-runtime.py)), post-prelink ([`prelink-and-postprocess-houji.py`](scripts/prelink-and-postprocess-houji.py)), and `boot.img` verification; paired with [`.github/workflows/package.yml`](.github/workflows/package.yml) |
| **Firmware Extraction** | [`scripts/download-houji-firmware.py`](scripts/download-houji-firmware.py) / [`scripts/extract-houji-firmware.py`](scripts/extract-houji-firmware.py) | Streams and verifies stock Xiaomi 14 GPU firmware into git-ignored `.cache/firmware/` per `board.toml` |
| **Kernel Driver Archives** | [`scripts/build-houji-source-storage.py`](scripts/build-houji-source-storage.py) / [`scripts/build-houji-display-hid.py`](scripts/build-houji-display-hid.py) / [`scripts/build-houji-gpu.py`](scripts/build-houji-gpu.py) / [`scripts/build-houji-usb.py`](scripts/build-houji-usb.py) / [`scripts/build-houji-iris.py`](scripts/build-houji-iris.py) | Builds static libraries for UFS/ADSP/Baseband/Audio/Torch/Haptics, DPU10/Display/Touch, Adreno 750 GPU, DWC3 USB, and Iris33 (idempotently applying submodule patches) |
| **NativeMetal V2 & Shader Seed** | [`scripts/build-houji-nativemetal.py`](scripts/build-houji-nativemetal.py) / [`scripts/build-houji-air-seed.py`](scripts/build-houji-air-seed.py) | Applies `NativeMetal` V2 & Mesa IR3 patches to build 4 KiB-signed `NativeAdrenoMetal.bundle`, and optionally precompiles `air-cache.nmpack` from a local donor rootfs |
| **Userland Components** | [`tools/audio/build-houji-audio-hal.py`](tools/audio/build-houji-audio-hal.py) / [`tools/sapd/build-macos-ios.sh`](tools/sapd/build-macos-ios.sh) | Builds the CoreAudio Speaker/Actuator HAL plugin (`HoujiAudio.driver`) and account/decryption services |
| **Addon & TrustCache Packing** | [`scripts/pack-nativemetal-addon.py`](scripts/pack-nativemetal-addon.py) | Packages `NativeAdrenoMetal.bundle` + `air-cache.nmpack` into an `NGPUADD2` addon and updates external TrustCache SHA-256 CDHashes |
| **5-Stage Boot Image Packer** | [`scripts/pack-ios18-boot.py`](scripts/pack-ios18-boot.py) | Runs and asserts 34-root `XnuPrelink` → [`patch-22G100-4k-amfi.py`](scripts/patch-22G100-4k-amfi.py) → [`patch-22g100-edge-latch.py`](scripts/patch-22g100-edge-latch.py) → [`embed-wifi-firmware.py`](scripts/embed-wifi-firmware.py) / [`embed-iris-firmware.py`](scripts/embed-iris-firmware.py) / opt-in [`embed-fp-seed.py`](scripts/embed-fp-seed.py) → [`make-houji-ios18-bootimg.py`](scripts/make-houji-ios18-bootimg.py) (with [`fix-houji-payload-crc.py`](scripts/fix-houji-payload-crc.py)) |
| **Dual-Boot UEFI Assembly** | [`uefi/sharkyboot/patch_silent_uefi.py`](uefi/sharkyboot/patch_silent_uefi.py) / [`uefi/sharkyboot/patch_dualboot_img.py`](uefi/sharkyboot/patch_dualboot_img.py) | Silences UEFI bring-up logs/fills and assembles a standalone dual-boot `boot_a` image with `SharkyBootDxe.c` |

---

## Acknowledgments & Licensing

This port builds upon the frameworks, drivers, compiler infrastructure, and technical research of the following open-source projects and community efforts:

- **Core Framework & Graphics Infrastructure**: [UniXNU](https://github.com/UniXNU/UniXNU), [UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal), [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium), [Apple Open Source](https://github.com/apple-oss-distributions), [Linux Kernel](https://github.com/torvalds/linux), and [Mesa / Freedreno](https://gitlab.freedesktop.org/mesa/mesa).
- **Snapdragon Bring-up & Subsystem References**: [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) (Xiaomi Pad 6S Pro / SM8550 reference board), along with community research from RedMagic (`NX769J` / `NX789J`), `coachz` baseband bridging, and broader Snapdragon iOS porting projects.
- **App Ecosystem & Tooling**: [unfairplay](https://github.com/DrWhax/unfairplay), [fairplay-decrypt](https://github.com/EthanArbuckle/fairplay-decrypt), [ipatool](https://github.com/majd/ipatool), [apple-auth](https://github.com/apple-auth/apple-auth), [Unicorn Engine](https://github.com/unicorn-engine/unicorn), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [Procursus ldid](https://github.com/ProcursusTeam/ldid), and [blacktop/ipsw](https://github.com/blacktop/ipsw).

This repository incorporates code and patches under multiple open-source licenses; all upstream copyright notices and license terms are preserved per directory and file. See [COPYING.md](COPYING.md) for details.

---

## Disclaimer

This project is intended strictly for technical research and educational experimentation. Unlocking the bootloader, repartitioning storage, or booting unofficial system software carries a risk of data loss. Always back up stock partitions and personal data before proceeding. This project is not affiliated with Apple Inc., Xiaomi Corporation, or Qualcomm Incorporated.
