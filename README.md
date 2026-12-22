# UniXNU-houji — iOS 18.6.2 Device Port for Xiaomi 14 (`houji`, SM8650)

English | [简体中文](README.zh.md)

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
| **License** | Per-component open-source licenses under the UniXNU ecosystem |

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

## Documentation

- **[Documentation Index](docs/README.md)** — Full guide and architecture overview
- **[Build & Packaging Guide](docs/build-guide.md)** — End-to-end instructions for building XNU, `NativeMetal` V2, shader seed packs, and boot images
- **[Compliance & Redistribution Policy](docs/compliance-and-redistribution.md)** — Strict boundaries for proprietary firmware, Apple assets, and personal credentials
- **[App Store & Account Setup Guide](docs/appstore-fairplay-guide.md)** — Initial Apple ID attestation relay, on-device decryption/re-signing, and private seed recovery
- **[Development Roadmap](docs/roadmap.md)** — Prioritized roadmap for remaining hardware subsystems

---

## Disclaimer

This project is intended strictly for technical research and educational experimentation. Unlocking the bootloader, repartitioning storage, or booting unofficial system software carries a risk of data loss. Always back up stock partitions and personal data before proceeding. This project is not affiliated with Apple Inc., Xiaomi Corporation, or Qualcomm Incorporated.
