#!/usr/bin/env python3
"""Build UniXNU/NativeMetal (NativeAdrenoMetalV2, zero Vulkan/Turnip/libLLVM) for iOS 18.6.2 (22G100 arm64e) on Xiaomi 14 (Adreno 750).

Produces:
  <out>/NativeAdrenoMetal.bundle/NativeAdrenoMetal (arm64e Mach-O bundle, PAC-rewritten, 4K-signed)
  <out>/NativeAdrenoMetal.bundle/Info.plist
  <out>/houji-ios18-nativemetal.gpuaddon (NGPUADD2 packed addon for /chosen/memory-map/GpuAddon)
  <out>/trust.json (exact CDHash to append to trustcache-22G100.bundle)
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

PM4_SOURCES = (
    "src/ib_writer.cpp",
    "src/emitter.cpp",
    "src/sysmem_3d.cpp",
    "src/gmem_a740.cpp",
    "src/ubwc_a740.cpp",
    "src/descriptors_a740.cpp",
)

AIR_SOURCES = (
    "mtlb_parser.cpp",
    "bitcode_reader.cpp",
    "air_metadata.cpp",
    "air_to_nir.cpp",
    "ir3_pipeline.cpp",
    "air_to_nir_cabi.cpp",
    "air_cache.cpp",
)

MESA_LIBS = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
)

PAC_RENAMES = {
    "_pthread_create": "_nmb_pac_pthread_create",
    "__tlv_atexit": "_nmb_pac_tlv_atexit",
    "_atexit": "_nmb_pac_atexit",
    "___cxa_atexit": "_nmb_pac_cxa_atexit",
    "__dyld_register_func_for_add_image": "_nmb_pac_dyld_register_func_for_add_image",
    "__Unwind_Backtrace": "_nmb_pac_Unwind_Backtrace",
    "_dlsym": "_nmb_pac_dlsym",
}

IOKIT_TBD = """--- !tapi-tbd
tbd-version: 4
targets: [ arm64e-ios ]
install-name: '/System/Library/Frameworks/IOKit.framework/IOKit'
exports:
  - targets: [ arm64e-ios ]
    symbols:
      - _IOConnectCallMethod
      - _IOConnectCallScalarMethod
      - _IOConnectCallStructMethod
      - _IOConnectMapMemory64
      - _IOConnectUnmapMemory64
      - _IOObjectRelease
      - _IOObjectRetain
      - _IORegistryEntryCreateCFProperty
      - _IORegistryEntryGetRegistryEntryID
      - _IOServiceClose
      - _IOServiceGetMatchingService
      - _IOServiceMatching
      - _IOServiceOpen
      - _kIOMainPortDefault
      - _kIOMasterPortDefault
...
"""

IOGPU_TBD = """--- !tapi-tbd
tbd-version: 4
targets: [ arm64e-ios ]
install-name: '/System/Library/PrivateFrameworks/IOGPU.framework/IOGPU'
exports:
  - targets: [ arm64e-ios ]
    objc-classes:
      - IOGPUMetalDevice
...
"""


def run(cmd: list[str | Path], **kw) -> None:
    s = [str(x) for x in cmd]
    print("+", " ".join(s), flush=True)
    subprocess.run(s, check=True, **kw)


def read(cmd: list[str | Path]) -> str:
    return subprocess.check_output([str(x) for x in cmd], text=True).strip()


def find_llvm_objcopy() -> str:
    for cand in (
        shutil.which("llvm-objcopy"),
        "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
        "/usr/local/opt/llvm/bin/llvm-objcopy",
    ):
        if cand and Path(cand).is_file():
            return str(cand)
    try:
        p = Path(read(["brew", "--prefix", "llvm"])) / "bin/llvm-objcopy"
        if p.is_file():
            return str(p)
    except Exception:
        pass
    raise SystemExit("llvm-objcopy not found")


def apply_nativemetal_patches(nm_dir: Path) -> None:
    patch_dir = Path(__file__).resolve().parent.parent / 'patches' / 'nativemetal'
    if not patch_dir.is_dir():
        return
    for pf in sorted(patch_dir.glob('*.patch')):
        chk = subprocess.run(['git', '-C', str(nm_dir), 'apply', '--reverse', '--check', str(pf)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if chk.returncode == 0:
            print(f'Patch already applied: {pf.name}')
            continue
        run(['git', '-C', str(nm_dir), 'apply', str(pf)])
        print(f'Applied NativeMetal patch: {pf.name}')


def patch_nativemetal_for_ios18(nm_dir: Path) -> None:
    apply_nativemetal_patches(nm_dir)
    # 1. Enable real XNU IOKit transport on target_os = "ios" (same AGXAccelerator ABI as macOS)
    for rel in (
        "rust/backend-xnu-adreno/src/transport.rs",
        "rust/backend-xnu-adreno/src/lib.rs",
        "rust/native-metal-v2-ffi/src/lib.rs",
    ):
        p = nm_dir / rel
        txt = p.read_text()
        if 'any(target_os = "macos", target_os = "ios")' not in txt:
            patched = txt.replace('target_os = "macos"', 'any(target_os = "macos", target_os = "ios")')
            assert patched != txt, f"expected target_os = macos in {rel}"
            p.write_text(patched)
            print(f"Patched iOS target_os cfg in {rel}")

    # 2. Patch NativeAdrenoMetalV2.mm:
    #    (a) nm_check_publish_marker supports BOTH iOS flat bundles (/System/Library/Extensions/NativeAdrenoMetal.bundle/NativeAdrenoMetal)
    #        and macOS nested bundles (.../Contents/MacOS/NativeAdrenoMetal).
    #    (b) supportsFamily: on iOS returns YES for Apple1..Apple3 (withheld from RenderBox.framework to avoid imageblock tile shaders)
    #        so iOS 18 QuartzCore/backboardd/SpringBoard accept the Metal device natively.
    mm = nm_dir / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    txt = mm.read_text()
    old_marker = """    // .../GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal
    NSString *bundleDir = [[[exePath stringByDeletingLastPathComponent]
        stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];"""
    new_marker = """    // Support both macOS (.../Contents/MacOS/NativeAdrenoMetal) and iOS flat (.../NativeAdrenoMetal.bundle/NativeAdrenoMetal)
    NSString *exeDir = [exePath stringByDeletingLastPathComponent];
    NSString *bundleDir = [exeDir hasSuffix:@"/Contents/MacOS"]
        ? [[exeDir stringByDeletingLastPathComponent] stringByDeletingLastPathComponent]
        : exeDir;"""
    if old_marker in txt:
        txt = txt.replace(old_marker, new_marker, 1)
        print("Patched nm_check_publish_marker for iOS flat bundle layout")

    old_fam = """- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    switch (gpuFamily) {
        case MTLGPUFamilyCommon1:"""
    new_fam = """- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    switch (gpuFamily) {
#if TARGET_OS_IPHONE
        case MTLGPUFamilyApple1:
        case MTLGPUFamilyApple2:
        case MTLGPUFamilyApple3: {
            Dl_info caller{};
            const char *fn = (dladdr(__builtin_return_address(0), &caller) && caller.dli_fname) ? caller.dli_fname : "";
            if (strstr(fn, "/RenderBox.framework/")) return NO;
            return YES;
        }
#endif
        case MTLGPUFamilyCommon1:"""
    if old_fam in txt and "case MTLGPUFamilyApple1:" not in txt:
        txt = txt.replace(old_fam, new_fam, 1)
        print("Patched supportsFamily: Apple1..3 (non-RenderBox) for iOS 18")

    # 3. iPhoneOS 18.5 SDK compatibility:
    #    - Replace macOS-only <IOSurface/IOSurface.h> with <IOSurface/IOSurfaceRef.h> + optional ObjC header
    #    - Define macOS-only Metal enum constants (BC1..BC7, StorageModeManaged, BarrierScopeRenderTargets)
    #      so API_UNAVAILABLE(ios) does not reject switch/option code
    #    - Resolve IOSurfaceCreateMachPort via dlsym (SPI stripped from public iPhoneOS IOSurface.tbd)
    ios_shim = """#import <IOSurface/IOSurfaceRef.h>
#if __has_include(<IOSurface/IOSurfaceObjC.h>)
#import <IOSurface/IOSurfaceObjC.h>
#endif
#if TARGET_OS_IPHONE
#define MTLStorageModeManaged ((MTLStorageMode)1)
#define MTLResourceStorageModeManaged ((MTLResourceOptions)(1UL << MTLResourceStorageModeShift))
#define MTLBarrierScopeRenderTargets ((MTLBarrierScope)(1UL << 2))
#define MTLPixelFormatBC1_RGBA ((MTLPixelFormat)130)
#define MTLPixelFormatBC1_RGBA_sRGB ((MTLPixelFormat)131)
#define MTLPixelFormatBC2_RGBA ((MTLPixelFormat)132)
#define MTLPixelFormatBC2_RGBA_sRGB ((MTLPixelFormat)133)
#define MTLPixelFormatBC3_RGBA ((MTLPixelFormat)134)
#define MTLPixelFormatBC3_RGBA_sRGB ((MTLPixelFormat)135)
#define MTLPixelFormatBC4_RUnorm ((MTLPixelFormat)140)
#define MTLPixelFormatBC4_RSnorm ((MTLPixelFormat)141)
#define MTLPixelFormatBC5_RGUnorm ((MTLPixelFormat)142)
#define MTLPixelFormatBC5_RGSnorm ((MTLPixelFormat)143)
#define MTLPixelFormatBC6H_RGBFloat ((MTLPixelFormat)150)
#define MTLPixelFormatBC6H_RGBUfloat ((MTLPixelFormat)151)
#define MTLPixelFormatBC7_RGBAUnorm ((MTLPixelFormat)152)
#define MTLPixelFormatBC7_RGBAUnorm_sRGB ((MTLPixelFormat)153)
typedef NSInteger MTLBufferSparseTier;
static constexpr MTLBufferSparseTier MTLBufferSparseTierNone = 0;
typedef NSInteger MTLTextureSparseTier;
static constexpr MTLTextureSparseTier MTLTextureSparseTierNone = 0;
#endif"""
    assert "#import <IOSurface/IOSurface.h>" in txt, "expected IOSurface.h import"
    txt = txt.replace("#import <IOSurface/IOSurface.h>", ios_shim, 1)

    old_port = "    return IOSurfaceCreateMachPort(surf);"
    new_port = """    using CreatePortFn = mach_port_t (*)(IOSurfaceRef);
    static CreatePortFn sCreatePort = (CreatePortFn)dlsym(RTLD_DEFAULT, "IOSurfaceCreateMachPort");
    return sCreatePort ? sCreatePort(surf) : MACH_PORT_NULL;"""
    assert old_port in txt, "expected IOSurfaceCreateMachPort call"
    txt = txt.replace(old_port, new_port, 1)

    txt = txt.replace("@interface NMV2FunctionReflection : MTLFunctionReflection {",
                      "@interface NMV2FunctionReflection : NSObject {", 1)
    txt = txt.replace("[self synchronizeResource:texture];",
                      "((void (*)(id, SEL, id))objc_msgSend)(self, @selector(synchronizeResource:), texture);")
    txt = txt.replace("[self synchronizeTexture:texture slice:slice level:level];",
                      "((void (*)(id, SEL, id, NSUInteger, NSUInteger))objc_msgSend)(self, @selector(synchronizeTexture:slice:level:), texture, slice, level);")
    txt = txt.replace("[e textureBarrier];",
                      "((void (*)(id, SEL))objc_msgSend)(e, @selector(textureBarrier));")

    mm.write_text(txt)
    print("Patched NativeAdrenoMetalV2.mm for iPhoneOS 18.5 SDK headers, Metal 4 types, and dlsym IOSurfaceCreateMachPort")


def build_mesa_ios18(mesa_src: Path, mesa_build: Path, ios_sdk: str, meson: str) -> None:
    if all((mesa_build / lib).is_file() for lib in MESA_LIBS):
        print("Mesa arm64e-apple-ios18.0 static compiler libs already present (cache hit!)")
        return
    clang = read(["xcrun", "--sdk", "iphoneos", "--find", "clang"])
    clangxx = read(["xcrun", "--sdk", "iphoneos", "--find", "clang++"])
    ar = read(["xcrun", "--sdk", "iphoneos", "--find", "ar"])
    strip = read(["xcrun", "--sdk", "iphoneos", "--find", "strip"])
    mesa_build.mkdir(parents=True, exist_ok=True)
    cross = mesa_build / "ios18-arm64e.cross"
    flags = ["-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk, "-fstack-protector-strong", "-O2"]
    cross.write_text(
        f"[binaries]\nc = {clang!r}\ncpp = {clangxx!r}\nar = {ar!r}\nobjc = {clang!r}\nstrip = {strip!r}\n"
        "pkg-config = '/usr/bin/false'\n"
        "[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64e'\nendian = 'little'\n"
        "[properties]\nneeds_exe_wrapper = true\n"
        f"[built-in options]\nc_args = {flags!r}\ncpp_args = {flags!r}\nobjc_args = {flags!r}\n"
        f"c_link_args = {flags!r}\ncpp_link_args = {flags!r}\nobjc_link_args = {flags!r}\n"
    )
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IR3_", "FD_MESA_", "NIR_", "MESA_SHADER_"))}
    env.update(CC=clang, CXX=clangxx, CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="")
    opts = [
        "-Dgallium-drivers=", "-Dvulkan-drivers=", "-Dplatforms=",
        "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled",
        "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled",
        "-Dllvm=disabled", "-Dshared-glapi=disabled", "-Dxmlconfig=disabled",
        "-Dshader-cache=disabled", "-Dtools=freedreno", "-Dbuild-tests=false",
        "-Dvideo-codecs=", "-Dlibunwind=disabled", "-Dlmsensors=disabled",
        "-Dvalgrind=disabled", "-Dexpat=disabled", "-Dzstd=disabled", "-Dzlib=disabled",
        "-Dbuildtype=release", "-Db_ndebug=true",
    ]
    if not (mesa_build / "build.ninja").is_file():
        run([meson, "setup", mesa_build, mesa_src, "--cross-file", cross, "--wrap-mode=nodownload", *opts], env=env)
    run(["ninja", "-C", mesa_build, *MESA_LIBS], env=env)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--nativemetal", type=Path, required=True)
    ap.add_argument("--unixnu", type=Path, required=True)
    ap.add_argument("--mesa-src", type=Path, required=True)
    ap.add_argument("--mesa-build", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--meson", default="meson")
    ap.add_argument("--cargo", default="cargo")
    ap.add_argument("--cargo-target-dir", type=Path, default=None)
    args = ap.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    ios_sdk = read(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"])
    mac_sdk = read(["xcrun", "--sdk", "macosx", "--show-sdk-path"])
    ios_clang = read(["xcrun", "--sdk", "iphoneos", "--find", "clang"])
    ios_clangxx = read(["xcrun", "--sdk", "iphoneos", "--find", "clang++"])

    # 1. Patch NativeMetal checkout for iOS 18 arm64e
    patch_nativemetal_for_ios18(args.nativemetal)

    # 2. Build Mesa 85fda3b36405 11 static ir3/nir/util libs for arm64e-apple-ios18.0
    build_mesa_ios18(args.mesa_src, args.mesa_build, ios_sdk, args.meson)

    # 3. Stage minimal iOS 18 private SDK shim (IOKit + IOGPU TBDs + headers)
    shim = out / "ios18-sdk-shim"
    if shim.exists():
        shutil.rmtree(shim)
    fw_dir = shim / "Frameworks"
    inc_dir = shim / "include"
    (fw_dir / "IOKit.framework").mkdir(parents=True)
    (fw_dir / "IOGPU.framework").mkdir(parents=True)
    (fw_dir / "IOKit.framework/IOKit.tbd").write_text(IOKIT_TBD)
    (fw_dir / "IOGPU.framework/IOGPU.tbd").write_text(IOGPU_TBD)
    shutil.copytree(Path(mac_sdk) / "System/Library/Frameworks/IOKit.framework/Headers", inc_dir / "IOKit")
    (inc_dir / "mach").mkdir(parents=True)
    shutil.copy2(Path(mac_sdk) / "usr/include/mach/mach_vm.h", inc_dir / "mach/mach_vm.h")

    # 4. Build Rust native-metal-v2-ffi for arm64e-apple-ios (with -Z build-std=std,panic_unwind)
    cargo_env = os.environ.copy()
    cargo_target = (args.cargo_target_dir or (out / "cargo-target")).resolve()
    cargo_env["CARGO_TARGET_DIR"] = str(cargo_target)
    cargo_env["RUSTC_BOOTSTRAP"] = "1"
    cargo_env["IPHONEOS_DEPLOYMENT_TARGET"] = "18.0"
    cargo_env["SDKROOT"] = ios_sdk
    cargo_env["CC_arm64e_apple_ios"] = ios_clang
    cargo_env["CFLAGS_arm64e_apple_ios"] = f"-target arm64e-apple-ios18.0 -isysroot {ios_sdk}"
    cargo_env["AR_arm64e_apple_ios"] = read(["xcrun", "--sdk", "iphoneos", "--find", "ar"])
    run(
        [
            args.cargo,
            "build",
            "--release",
            "--manifest-path", args.nativemetal / "Cargo.toml",
            "-p", "native-metal-v2-ffi",
            "--target", "arm64e-apple-ios",
            "-Z", "build-std=std,panic_unwind",
        ],
        env=cargo_env,
    )
    rust_a = cargo_target / "arm64e-apple-ios/release/libnative_metal_v2_ffi.a"
    assert rust_a.is_file(), f"Missing {rust_a}"

    # 5. PAC symbol rename on Rust staticlib + compile RustPacBoundary.c
    objcopy = find_llvm_objcopy()
    pac_a = out / "libnative_metal_v2_ffi_pac.a"
    run([objcopy, *[f"--redefine-sym={a}={b}" for a, b in PAC_RENAMES.items()], rust_a, pac_a])

    objc_dir = args.nativemetal / "objc/NativeAdrenoMetalV2"
    pm4_dir = args.nativemetal / "cpp/pm4-a740"
    air_dir = args.nativemetal / "cpp/air-to-nir"
    obj_dir = out / "objs"
    obj_dir.mkdir(parents=True, exist_ok=True)

    pac_o = obj_dir / "RustPacBoundary.o"
    run([
        ios_clang, "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
        "-O2", "-std=c11", "-fstack-protector-strong", "-c",
        objc_dir / "RustPacBoundary.c", "-o", pac_o,
    ])

    # 6. Compile pm4-a740 + air-to-nir + NativeAdrenoMetalV2.mm
    cxx_common = [
        ios_clangxx, "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
        "-std=c++20", "-O2", "-fstack-protector-strong",
        "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Wno-unused-parameter",
        "-isystem", str(inc_dir),
        f"-I{args.nativemetal / 'schema/include'}",
        f"-I{pm4_dir / 'include'}",
        f"-I{pm4_dir / 'third_party/mesa-registers/generated'}",
        f"-I{air_dir / 'include'}",
        f"-I{objc_dir}",
    ]

    air_flags = [
        ios_clangxx, "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
        "-std=c++20", "-O2", "-fstack-protector-strong",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        f"-I{air_dir / 'include'}", f"-I{air_dir / 'src'}",
    ]
    for sub in ("include", "src", "src/compiler", "src/compiler/nir", "src/freedreno", "src/freedreno/common", "src/freedreno/ir3"):
        air_flags += ["-isystem", str(args.mesa_src / sub)]
    for sub in ("src", "src/compiler", "src/compiler/nir", "src/freedreno/ir3", "src/freedreno/isa"):
        air_flags += ["-isystem", str(args.mesa_build / sub)]

    objs: list[Path] = [pac_o]
    def _compile(cmd_and_out):
        cmd, o = cmd_and_out
        run(cmd)
        return o

    tasks = []
    for rel in PM4_SOURCES:
        o = obj_dir / (Path(rel).stem + ".o")
        tasks.append((cxx_common + ["-c", str(pm4_dir / rel), "-o", str(o)], o))
    for name in AIR_SOURCES:
        o = obj_dir / ("air_" + Path(name).stem + ".o")
        tasks.append((air_flags + ["-c", str(air_dir / "src" / name), "-o", str(o)], o))
    mm_o = obj_dir / "NativeAdrenoMetalV2.o"
    tasks.append((cxx_common + ["-fobjc-arc", "-Wno-deprecated-declarations", "-Wno-unguarded-availability-new", "-c", str(objc_dir / "NativeAdrenoMetalV2.mm"), "-o", str(mm_o)], mm_o))

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        objs += list(pool.map(_compile, tasks))

    # 7. Link arm64e iOS 18 flat bundle -> rust-pac-rewrite -> strip -> 4K codesign
    bundle = out / "NativeAdrenoMetal.bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    bundle.mkdir(parents=True)
    exe = bundle / "NativeAdrenoMetal"
    link_map = out / "NativeAdrenoMetal.map"
    mesa_lib_paths = [str(args.mesa_build / lib) for lib in MESA_LIBS]

    run([
        ios_clangxx, "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
        "-bundle", "-Wl,-dead_strip", f"-Wl,-map,{link_map}",
        "-F", str(fw_dir),
        *[str(o) for o in objs],
        str(pac_a),
        *mesa_lib_paths,
        "-lobjc", "-lz",
        "-framework", "Foundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-framework", "IOGPU",
        "-o", str(exe),
    ])

    # Patch rust-pac-rewrite.py in temp dir with CFG predecessor lookup (T4) for two-arm diamond
    # vtable tail-calls (e.g., ldr x3, [x9,#0x18]; cbz w8, arm2; ... br x3; arm2: ... br x3).
    rpr_patched = out / "rust-pac-rewrite-ios18.py"
    rpr_src = (args.unixnu / "scripts/rust-pac-rewrite.py").read_text()
    t4_anchor = "    if cur < sym_start:"
    t4_code = """    # T4: Second arm of a diamond tail-call whose predecessor block loaded `tracked` via 64-bit ptr load
    # before branching to `bb_start` (cur + 4). Every incoming branch targeting bb_start must provide ptr_load.
    if cur >= sym_start and is_ctrl_barrier(read_word(data, cur, vmaddr, fileoff)):
        bb_start = cur + 4
        preds = []
        for scan in range(sym_start, bb_start, 4):
            sw = read_word(data, scan, vmaddr, fileoff)
            tgt = None
            if (sw & 0xFC000000) == 0x14000000:
                tgt = scan + (_sxt(sw & 0x3FFFFFF, 26) << 2)
            elif (sw & 0xFF000010) == 0x54000000 or (sw & 0x7E000000) == 0x34000000:
                tgt = scan + (_sxt((sw >> 5) & 0x7FFFF, 19) << 2)
            elif (sw & 0x7E000000) == 0x36000000:
                tgt = scan + (_sxt((sw >> 5) & 0x3FFF, 14) << 2)
            if tgt == bb_start:
                preds.append(scan)
        if preds:
            all_ok = True
            for pred_pc in preds:
                pcur, psteps, ptrk, found_ld = pred_pc - 4, 0, tracked, False
                while pcur >= sym_start and psteps < max_lookback:
                    pw = read_word(data, pcur, vmaddr, fileoff)
                    if is_ctrl_barrier(pw):
                        break
                    if is_64bit_ptr_load(pw, ptrk):
                        found_ld = True
                        break
                    pmv = decode_mov_reg(pw)
                    if pmv is not None and pmv[0] == ptrk:
                        ptrk = pmv[1]; pcur -= 4; psteps += 1; continue
                    if not is_definitely_non_writing(pw, ptrk):
                        break
                    pcur -= 4; psteps += 1
                if not found_ld:
                    all_ok = False
                    break
            if all_ok:
                return 'cfg_ptr_load'

    if cur < sym_start:"""
    assert t4_anchor in rpr_src, "T4 anchor not found in rust-pac-rewrite.py"
    rpr_patched.write_text(rpr_src.replace(t4_anchor, t4_code, 1))
    run([sys.executable, rpr_patched, exe, link_map, "libnative_metal_v2_ffi_pac.a"])
    run(["strip", "-x", exe])

    (bundle / "Info.plist").write_bytes(plistlib.dumps({
        "CFBundleIdentifier": "org.unixnu.NativeAdrenoMetal",
        "CFBundleName": "NativeAdrenoMetal",
        "CFBundleExecutable": "NativeAdrenoMetal",
        "CFBundlePackageType": "BNDL",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleVersion": "1",
        "CFBundleShortVersionString": "1.0",
        "MinimumOSVersion": "18.0",
        "NSPrincipalClass": "NativeAdrenoMetalDevice",
    }, fmt=plistlib.FMT_XML))

    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier", "org.unixnu.NativeAdrenoMetal", bundle])
    run(["codesign", "--verify", "--strict", bundle])
    detail = subprocess.run(["codesign", "--display", "--verbose=4", str(bundle)], capture_output=True, text=True, check=True).stderr
    cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)[1]
    assert re.search(r"^Page size=4096$", detail, re.M), "4K codesign required"

    hdr = exe.read_bytes()[:16]
    magic, cputype, subtype = int.from_bytes(hdr[0:4], "little"), int.from_bytes(hdr[4:8], "little"), int.from_bytes(hdr[8:12], "little")
    assert (magic, cputype, subtype & 0xffffff) == (0xfeedfacf, 0x100000c, 2), f"Not arm64e Mach-O: {hex(magic)} {hex(cputype)} {hex(subtype)}"

    # 8. Pack NGPUADD2 gpuaddon bundle via UniXNU/scripts/make-gpu-addon.py
    addon_path = out / "houji-ios18-nativemetal.gpuaddon"
    addon_path.unlink(missing_ok=True)
    env_addon = os.environ.copy()
    env_addon["ADRENO_PLUGIN_DIR"] = str(out)
    run([
        sys.executable, args.unixnu / "scripts/make-gpu-addon.py",
        "--publish", "--no-daemon", "--allow-no-shader-cache", "--prefix", "addons",
        addon_path,
    ], env=env_addon)

    trust = {
        "cdhash": cdhash,
        "bundle": "NativeAdrenoMetal.bundle",
        "executable_bytes": exe.stat().st_size,
        "executable_sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "addon_bytes": addon_path.stat().st_size,
        "addon_sha256": hashlib.sha256(addon_path.read_bytes()).hexdigest(),
        "target": "arm64e-apple-ios18.0",
        "chip": "Adreno 750 (0x43051401)",
    }
    (out / "trust.json").write_text(json.dumps(trust, indent=2) + "\n")
    print(f"PASS: Built NativeAdrenoMetal.bundle ({exe.stat().st_size} B, arm64e, CDHash={cdhash}) -> {addon_path.name} ({addon_path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
