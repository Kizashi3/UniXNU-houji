# AGENTS.md — UniXNU-houji

This repository is the independent community device port for **Xiaomi 14 (`houji`, Qualcomm SM8650)** targeting **iOS 16.7.16 (Build 20H392, Darwin 23.6)** on top of [UniXNU](https://github.com/UniXNU/UniXNU).

## Mandatory Compliance Rules

1. **Never commit proprietary or binary artifacts.** Do not commit Apple IPSW files, `.dmg` files, kernelcaches, APFS root/Data disk images, TrustCaches, Android `boot.img` / `payload.img` images, compiled Mach-O/dylib/addon binaries, compiled `.dtb` blobs, Qualcomm firmware blobs (`.bin`, `.fw`, `.mbn`, `.elf`, `.gwfw`), C byte arrays generated from proprietary firmware, or per-device seeds (`UNIXNU_UNIQUE_CHIP_ID`).
2. **Declare external inputs in `proprietary-files.txt`.** All non-redistributable inputs live under git-ignored `.cache/firmware/` and are verified by SHA-256 at build time.
3. **Keep GitHub Actions artifacts non-public-release.** Workflows must use `permissions: contents: read` and upload temporary build outputs only via `actions/upload-artifact` with short retention — never publish binaries, Apple DMGs, or Data seeds to public GitHub Releases or Git branches.
4. **Board scope (`houji` only).** Keep this repository scoped strictly to Xiaomi 14 (`houji`, SM8650); do not import unrelated OEM board packages, UEFI overlays, or targets. Shared upstream UniXNU components must retain proper provenance attribution.
5. **Preserve baseline immutability.** Never rewrite or move existing `baseline/*` Git tags.

## Required Verification Before Pushing

- Run `python3 scripts/verify-houji-compliance.py` to confirm zero binary/proprietary blobs and clean board scope.
- Run host unit tests in `package-gpu/tests/`:
  - `cc -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_thermal_host.c -o /tmp/houji_thermal_host && /tmp/houji_thermal_host`
  - `c++ -std=c++17 -O2 -Wall -Wextra -Werror -I package-gpu package-gpu/tests/houji_dvfs_host.cpp -o /tmp/houji_dvfs_host && /tmp/houji_dvfs_host`
- Verify all 57 patches in `patches/xnu/*.patch` apply cleanly against pinned `xnu-10063.141.1` (`d8b80295`).
- Read `docs/README.md`, `docs/build-guide.md`, and `docs/compliance-and-redistribution.md` before changing build pipelines or packaging scripts.
