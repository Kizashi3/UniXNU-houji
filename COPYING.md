# Licensing & Copyright Notice (`COPYING.md`)

This repository aggregates original Xiaomi 14 (`houji`, SM8650) board bring-up code together with patches and adaptations targeting multiple open-source upstream projects. Each component retains the copyright notices and license terms declared in its respective directory or source file headers.

## Per-Component License Summary

| Path / Scope | License | Notes |
| :--- | :--- | :--- |
| `drivers/NativeUfs/` | BSD-2-Clause | See [`drivers/NativeUfs/LICENSE`](drivers/NativeUfs/LICENSE) |
| `drivers/NativeUfs/battery/`, `drivers/Houji*`, `package-gpu/`, `uefi/sharkyboot/`, `userland/`, `tools/audio/`, `scripts/` | BSD-2-Clause-Patent / BSD-2-Clause | Adapted for Xiaomi 14 (`houji`) under the UniXNU ecosystem; see [`drivers/NativeUfs/battery/LICENSE`](drivers/NativeUfs/battery/LICENSE) and per-file `SPDX-License-Identifier` headers |
| `vendor/gpu/linux-src/`, `drivers/HoujiIris/linux/` | GPL-2.0 | Derived from Linux kernel (`msm/adreno`, `qcom/iris`, `sm8650.dtsi`); see [`vendor/gpu/COPYING-linux`](vendor/gpu/COPYING-linux) |
| `patches/xnu-11417/` | APSL-2.0 (matching target XNU) | Patches applied against Apple Open Source `xnu-11417.140.69` |
| `patches/drivers/NativeMetal/`, `patches/drivers/Adreno740/`, `patches/drivers/GopFramebuffer/`, `patches/drivers/RamBlock/`, `patches/uefi/`, `patches/xnuprelink/`, `patches/unixnu/` | Per-upstream repository license | Patches applied against the corresponding `UniXNU` / `DarwinBoot` / `XnuPrelink` repositories |
| `patches/mesa/` | MIT | Compiler optimization patches applied against Mesa / Freedreno (`ir3`) |
| `tools/sapd/` | Per-file & upstream dependency licenses | Builds locally with upstream open-source tools (`ipatool`, `apple-auth`, `unicorn`, `mbedtls`, `unfairplay` / `fairplay-decrypt` algorithms) |

## Proprietary Assets Policy

No Apple IPSW/system binaries, Qualcomm or Xiaomi proprietary firmware blobs, compiled Mach-O/boot images, or personal credentials are distributed in this repository. See [`docs/compliance-and-redistribution.md`](docs/compliance-and-redistribution.md).
