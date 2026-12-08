# NativeUfs (Xiaomi 14 / SM8650)

Native UFS storage driver for **Xiaomi 14 (`houji`, Qualcomm SM8650)**, owning host controller initialization, ARM SMMU-500 stream takeover, SCSI command queues, and the `SHNGROOT` dual-window APFS root/Data media publication path (`win[0]` merged system root + `win[1]` `225 GiB` writable Data volume).

Also includes the read-only ADSP PMIC GLINK battery telemetry stack under `battery/`.

Built and linked into XNU by `vendor/enable-nativeufs.py` during `houji-kernel.yml`. See [`docs/modules/storage-and-input.md`](../../../docs/modules/storage-and-input.md) and [`docs/modules/thermal-and-power.md`](../../../docs/modules/thermal-and-power.md).
