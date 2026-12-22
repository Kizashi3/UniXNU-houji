# Houji Adreno 750 (SM8650) GPU Build Inputs

This directory contains only **open-source** inputs used by `scripts/build-houji-gpu.py` to build `libHoujiGpu.a`:

- `Sm8550Platform/`: pinned SM8550/SM8650 GMU and command-DB platform source from `UniXNU/UniXNU-sm8550-common` (BSD-2-Clause-Patent).
- `linux-src/`: eleven pinned Linux `v6.16` source/DTS/XML files (`scripts/data/houji-adreno-inputs.json`) used strictly to derive register offsets, RSC/PDC sequences, OPP tables, and BCM bandwidth policies (GPL-2.0, see `COPYING-linux`).
- `generated/`: derived open-source C headers (`ShengGmuSource.h`, `ShengGmuVotesSource.h`, `ShengGmuCommandDbSource.h`).

## Proprietary Firmware (Not Committed)

Per UniXNU policy, Qualcomm Adreno 750 firmware binaries (`gmu_gen70900.bin`, `gen70900_sqe.fw`, `gen70900_aqe.fw`, `gen70900_zap.mbn`) and generated firmware C byte arrays (`HoujiGpuFirmware.c`) are **not** stored in this repository.

Before building locally, place the four SHA-256-verified files listed in `proprietary-files.txt` into `.cache/firmware/gpu/` (or point `UNIXNU_GPU_FIRMWARE_DIR` to their directory). `scripts/build-houji-gpu.py` verifies every SHA-256 and generates `HoujiGpuFirmware.c` strictly inside the git-ignored build output directory (`build/houji-gpu/generated/`).
