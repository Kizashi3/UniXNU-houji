# Xiaomi 14 (`houji`, SM8650) — iOS 18.6.2 (`22G100`, `arm64e`) Board Repository

UniXNU schema v2 device repository for Xiaomi 14 (`houji`, Qualcomm SM8650) running **iOS 18.6.2 (`22G100`)** with **`iPhone15,2` (`D73AP`, native Dynamic Island)** donor profile and **`xnu-11417.140.69` (`arm64e`)**.

## Key Properties
- **Arch / Kernel**: `arm64e` (native SM8650 QARMA3 `APA3=5` + `FEAT_FPAC` hardware PAC), 4 KiB pages, classic PPL (`xnu-11417.140.69` + 77 zero-fuzz patches in `patches/xnu-11417/`).
- **OS Profile**: `profiles/os/ios-18.6.2-22G100/` (`iPhone15,2` `D73AP`, 120 Hz Dynamic Island `island-notch-location = 144`, `ApChipID = 0x8120`, `ApBoardID = 0x0C`).
- **UEFI**: `patches/uefi/darwinboot-houji-arm64e.patch` (silicon-verified on `6db6a436`: `arm64e` `MH_FILESET` + `8 GiB` high-DDR `0x8C0000000` + `CpuDxe WB` + RO-safe `dc cvac` PoC flush + `RootPolicies` `.vroot` + 5 s timeout).
- **Safety**: RAM-only `fastboot boot` after `fastboot set_active a`; zero binary artifacts committed to Git.
