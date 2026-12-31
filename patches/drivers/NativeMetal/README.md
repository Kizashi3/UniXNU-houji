# NativeMetal V2 Patches for Xiaomi 14 (`houji`, SM8650 / Adreno 750) — iOS 18.6.2

These patches apply in sorted order on top of upstream [`UniXNU/NativeMetal`](https://github.com/UniXNU/NativeMetal) pinned at commit:

- **Base commit**: `24d15979cf470f90b312c2c5db42f41a80638e0b`

## Patch Series

1. `0001-upstream-pr95.patch` — Upstream NativeMetal PR #95.
2. `0002-upstream-pr96.patch` — Upstream NativeMetal PR #96.
3. `0003-upstream-pr92.patch` — Upstream NativeMetal PR #92.
4. `0004-upstream-pr98.patch` — Upstream NativeMetal PR #98.
5. `0005-houji-ios18-nativemetal-v2.patch` — Xiaomi 14 iOS 18.6.2 (`22G100`, `arm64e`, 4 KiB page) adaptations and Adreno 750 120 Hz optimizations:
   - iOS 18.6.2 SDK / `IOGPU` ABI compatibility and `NativeMetalYCbCr` (`420v`/`420f`/`x420`/`xf20`) video texture support;
   - Adreno 750 `2x`/`4x MSAA` `TILE6_2` GMEM framebuffer fetch + HW-VSC path (eliminates SYSMEM fallback in MapKit/VectorKit);
   - Expanded compact FB-GMEM tile limit (`16 -> 32`), high-bpp wide LUT UBWC 4.0 promotion, non-compositor multi-render-pass CB coalescing guard, adaptive sticky Ring 0 in-flight backpressure, and heavy `*PosterExtension` 30 Hz cooperative pacing;
   - Fat LTO (`lto = "fat"`) release configuration.
6. `0006-houji-rotation-ubwc-fix.patch` — Landscape rotation, fullscreen game, and wallpaper blur UBWC 4.0 companion invalidation & dimension-mismatch fix (paired with `patches/drivers/Adreno740/houji-ubwc-anchor-invalidate.patch` and `patches/drivers/GopFramebuffer/houji-z2-ubwc-stale-slot.patch`).

7. `0007-houji-b3a8-rt-shadow.patch` — 2-plane `RGB10A8_2P_XR10` (`'b3a8'`, `MTLPixelFormat` `550`/`551`) `RenderTarget`/`ShaderWrite` `IOSurface` shadow backing (`RGBA16Float` GMEM-padded shadow BO with 6-band LUT pack/unpack, fixing solid-black WebKit/Safari pages such as `cn.bing.com` while preserving full Display P3 + `A8` alpha and `MTLBlit`/`replaceRegion`/`getBytes` coherency).

8. `0008-houji-ubwc-companion-repair.patch` — Prevent wake-from-blank UBWC4 companion desynchronization: untag `Opd2404UbwcSurfId` before kernel `BO_FREE` clears `gUbwcEntries[]`, track `_ubwcKernelPaired` on `NMV2IoSurfaceRoot`, and re-pair via `nm_v2_resource_pair_ubwc_companion` / `nm_v2_link_scanout_address` whenever a RW producer reuses an existing companion ID whose root is not yet kernel-paired.

9. `0009-houji-ycbcr-s420-neon-mt.patch` 鈥?ARM64 NEON 16-byte unrolled, 2-thread YCbCr `S420` planar copy in `NativeMetalYCbCr` (`420f`/`420v`/`x420`/`xf20`), eliminating high-resolution camera preview compositor stalls (~0.8 ms/frame vs ~16 ms scalar, restoring sustained 115鈥?20 Hz UI during live camera preview).

Apply automatically via [`scripts/build-houji-nativemetal.py`](../../../scripts/build-houji-nativemetal.py).
