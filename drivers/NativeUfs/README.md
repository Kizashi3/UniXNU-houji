# NativeUfs & SM8650 Platform Services (Xiaomi 14 / SM8650)

Kernel storage and Qualcomm SM8650 subsystem integration package for **Xiaomi 14 (`houji`)** on **iOS 18.6.2 (`22G100`, `arm64e`)**, built into `libHoujiSourceStorage.a` by [`scripts/build-houji-source-storage.py`](../../scripts/build-houji-source-storage.py).

## Subsystems

- **Native UFS 4.0 Storage (`NativeUfs.cpp`, `HoujiSourceStorage.cpp`, `SmmuTakeover.h`, `CompletionWait.h`)**:
  - 32-slot concurrent SCSI queue over SM8650 UFS 4.0 HS-G5 2-Lane with GIC SPI 265 interrupts, SMMU Stage-1 write-back inner-shareable coherency, and zero-copy PRDT direct DMA.
  - Publishes the `SHNGROOT` system volume (`SystemOS` + `OS`) and persistent `100 GiB` APFS `SHNGDATA` partition on `sda34` (`ios18`), paired with `UniXNU/RamBlock` (`patches/drivers/RamBlock/houji-ramblock-perf.patch`) and `HoujiKeyStore.cpp`.
- **ADSP / MPSS Platform Transport (`battery/`)**:
  - Qualcomm GLINK, QMP, SMEM, SMP2P, QRTR, RPMh, MDT/PAS loader, TFTP/RMTFS snapshot service, and PMIC GLINK battery telemetry (`HoujiBattery.cpp`, `HoujiBattmgr.c`).
  - **Cellular Baseband & IPA v5.5 (`battery/baseband/`, `battery/HoujiIpaV55.cpp`)**: MPSS PIL, QMAPv5 hardware aggregation over IPA v5.5 / GSI v5.0, `Mav22` QMI/QMUX bridge (`nasmux`), 5G NR / 4G LTE mode switching, SMS, and QWES Smart Transmit license responder.
  - **Audio, Flashlight & Haptics (`battery/audio/`)**: ADSP AudioReach speaker playback (`AR_SG_SPEAKER` / `AR_SG_PLAY`), dual `CS35L41` stereo amplifiers over `QUP2_SE0` I2C, `PM8550` adjustable Flash LED (`HoujiTorch.cpp`), and `PM8550B HAP525` linear actuator (`HoujiHaptics.cpp`).

See [`docs/modules/storage-usb-input.md`](../../docs/modules/storage-usb-input.md), [`docs/modules/connectivity-and-cellular.md`](../../docs/modules/connectivity-and-cellular.md), and [`docs/modules/audio-haptics-power.md`](../../docs/modules/audio-haptics-power.md).
