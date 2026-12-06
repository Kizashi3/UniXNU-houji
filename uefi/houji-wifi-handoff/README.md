# Xiaomi 14 (`houji`) UEFI WCN7850 PCIe Handoff Integration

This directory defines the clean, board-specific UEFI -> XNU handoff contract required for native **WCN7850 PCIe0 Wi-Fi** on Xiaomi 14 (`houji`, SM8650).

## Components

- `HoujiWifiReport.h`: 168-byte (`version = 5`, `rails = 0x3ff`) handoff report ABI matching `gwl_report_handoff()` in `patches/xnu/houji-wifi-native.patch`, plus a standalone flattened-ADT slot finder.
- `HoujiWifiAdtHandoff.h`: `HoujiWifiBindAdt()` hook invoked by `UniXNU` `DarwinBoot.c` after final ADT placement and immediately prior to `ExitBootServices()`.
- `houji-wcn7850-board.json`: Verified Xiaomi 14 SM8650 hardware inventory — 10 RPMh regulators (including `ldok6` `vdd-wlan-ant-share`), GPIOs (`16/17/18/19/94/95/96`), PCIe0 register apertures, stream IDs (`0x1400`/`0x1401`), and PHY sequence digest.

## Wiring into `UniXNU` `DarwinBoot`

Run from the root of `UniXNU-houji` against your local `UniXNU` checkout before compiling `DarwinBoot.efi`:

```bash
python3 scripts/stage-houji-darwinboot.py ../UniXNU/drivers/DarwinBoot
```

## Integrating into `Mu-Silicium` (`Platforms/Xiaomi/houjiPkg`)

1. Ensure `ShmBridgeDxeLA` and `UFSDxe` are present in `FVMAIN` (verified offline by `scripts/verify-houji-port.py`).
2. Publish UEFI Protocol GUID `F5B737F6-3B39-438D-84C0-17CB11070003` (`Version = 5`) from your `houjiPkg` DXE driver:
   - Enable the 10 RPMh regulators in `houji-wcn7850-board.json` order (raising `ldok6` last before `WLAN_EN`), enable PCIe0 clocks, and bring up (or preserve via post-resource fastpath) the WCN7850 PCIe0 link (`17cb:1107`).
   - Populate the 168-byte `struct houji_wifi_report` with `words[0] = 5` and stage `16` (link up) or stage `18` (`XNUL` post-resource fastpath).
3. Include `HoujiInitrdDxe` (or UniXNU payload loader) and build `SILICIUM_UEFI.fd` (`0x300000` bytes).
4. Optionally apply `patches/uefi/unixnu-efi-log-qr.patch` via `scripts/apply-uefi-log-qr.sh ../UniXNU` for FAT boot logging.
5. Assemble a from-scratch boot image with `scripts/build-houji-bootimg.py` (or replace the UEFI kernel inside an existing image with `scripts/repack-uefi-kernel.py`).
