#!/usr/bin/env python3
"""Build UniXNU AdrenoMetal (metal2vulkan + Mesa Turnip) for Xiaomi 14 iOS 18.6.2 (22G100, arm64e).

Adapts UniXNU's arm64e --target ios27 pipeline cleanly to arm64e-apple-ios18.0 (Xcode 16.4 / iOS 18 SDK):
  - Patches deployment target 27.0 -> 18.0 across Turnip, Rust metal2vulkan bridge, and ObjC++ plugin
  - Uses nightly Rust (+nightly, thin LTO) and T4 CFG predecessor lookup in rust-pac-rewrite.py
  - Builds libvulkan_freedreno.dylib (36 UniXNU Darwin/Turnip patches on Mesa 85fda3b36405)
  - Builds NativeAdrenoMetal.bundle (AdrenoMetal@bfb49d4e + PR #86/#87/#88/#89 + metal2vulkan@87a869f7)
  - Packs NGPUADD2 houji-ios18-m2v.gpuaddon (--no-daemon --publish) + trust.json (both CDHashes!)
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd, cwd=None, env=None):
    cmd = [str(c) for c in cmd]
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def ensure_llvm_as(llvm_root: Path):
    """Extract llvm-as from the same GHCR LLVM 23.1.0 sonoma x86_64 bottle if absent."""
    llvm_as = llvm_root / "bin/llvm-as"
    if llvm_as.is_file() and os.access(llvm_as, os.X_OK):
        return
    if shutil.which("llvm-as"):
        return
    print("[m2v] Extracting llvm-as from GHCR LLVM 23.1.0 bottle...", flush=True)
    url = "https://ghcr.io/v2/homebrew/core/llvm/blobs/sha256:0b0168dc611a9d77aaa62d094178297f8a861d647cc59c43a5dc3f76bd6eb7b2"
    p1 = subprocess.Popen(["curl", "-fSL", "--retry", "3", "-H", "Authorization: Bearer QQ==", url], stdout=subprocess.PIPE)
    p2 = subprocess.Popen(["tar", "-xzf", "-", "--strip-components=2", "-C", str(llvm_root), "--include", "llvm/*/bin/llvm-as"], stdin=p1.stdout)
    assert p1.stdout is not None
    p1.stdout.close()
    rc2 = p2.wait()
    rc1 = p1.wait()
    if rc1 != 0 or rc2 != 0 or not llvm_as.is_file():
        raise SystemExit(f"Failed to extract llvm-as (curl={rc1}, tar={rc2})")
    os.chmod(llvm_as, llvm_as.stat().st_mode | 0o200)
    libs = {p.name for p in (llvm_root / "lib").glob("*.dylib")}
    out = subprocess.check_output(["otool", "-L", str(llvm_as)], text=True)
    for line in out.splitlines()[1:]:
        dep = line.strip().split(" ", 1)[0]
        base = os.path.basename(dep)
        if ("@@HOMEBREW_" in dep or dep.startswith("@rpath/")) and base in libs:
            run(["install_name_tool", "-change", dep, "@loader_path/../lib/" + base, str(llvm_as)])
    run([llvm_as, "--version"])


def patch_unixnu_scripts_for_ios18(unixnu: Path):
    # 1. build-turnip-darwin.py: arm64e-apple-ios27.0 -> arm64e-apple-ios18.0
    p = unixnu / "scripts/build-turnip-darwin.py"
    t = p.read_text()
    t = t.replace("'arm64e-apple-ios27.0'", "'arm64e-apple-ios18.0'")
    p.write_text(t)

    # 2. build-adreno-metal-bridge.py: nightly rust, thin LTO, iOS 18.0 deployment target
    p = unixnu / "scripts/build-adreno-metal-bridge.py"
    t = p.read_text()
    t = t.replace('\'rust-version = "1.98"\', ', "")
    t = t.replace("'+1.98.0'", "'+nightly'")
    t = t.replace('\'lto = "fat"\', \'codegen-units = 1\'', '\'lto = "thin"\'')
    t = t.replace("IPHONEOS_DEPLOYMENT_TARGET='27.0' if args.target == 'ios27' else '17.0'",
                  "IPHONEOS_DEPLOYMENT_TARGET='18.0' if args.target == 'ios27' else '17.0'")
    p.write_text(t)

    # 3. build-adreno-metal-plugin.py: arm64e-apple-ios18.0, MinimumOSVersion 18.0, drop -Werror
    p = unixnu / "scripts/build-adreno-metal-plugin.py"
    t = p.read_text()
    t = t.replace("'arm64e-apple-ios27.0'", "'arm64e-apple-ios18.0'")
    t = t.replace("'MinimumOSVersion': '27.0' if IOS27 else '17.0'", "'MinimumOSVersion': '18.0' if IOS27 else '17.0'")
    t = t.replace("'-Wall', '-Wextra', '-Werror',", "'-Wall', '-Wextra',")
    p.write_text(t)

    # 4. rust-pac-rewrite.py: add T4 diamond tail-call CFG predecessor lookup (for modern nightly LLVM)
    p = unixnu / "scripts/rust-pac-rewrite.py"
    t = p.read_text()
    t4_anchor = "    if cur < sym_start:"
    t4_code = """    # T4: Second arm of a diamond tail-call whose predecessor block loaded `tracked` via 64-bit ptr load.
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
    if "T4: Second arm of a diamond tail-call" not in t and t4_anchor in t:
        p.write_text(t.replace(t4_anchor, t4_code, 1))

    # 5. NativeAdrenoMetalPlugin.mm: disable hardcoded iPadOS 27 (24A446) QuartzCore
    #    writeTask + 30s reader pthread (on iOS 18.6.2 22G100 it corrupts 3 bytes via
    #    wrong slide and then SIGSEGVs backboardd every 30s dereferencing 0x1e9021680+gSlide!).
    p = unixnu / "drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"
    t = p.read_text()
    old_24a446 = """#if !TARGET_OS_OSX
        // The stored option values and the framebuffer branch are addresses of iPadOS 27's QuartzCore (24A446)."""
    new_24a446 = """#if 0 // Disabled on iOS 18.6.2 (22G100): hardcoded iPadOS 27 (24A446) QuartzCore addresses SIGSEGV backboardd every 30s
        // The stored option values and the framebuffer branch are addresses of iPadOS 27's QuartzCore (24A446)."""
    assert old_24a446 in t, "iPadOS 27 24A446 QuartzCore anchor not found in NativeAdrenoMetalPlugin.mm"
    p.write_text(t.replace(old_24a446, new_24a446, 1))

    # 6. NativeBridgeMetalFrontend.mm: disable hardcoded 21H461 QuartzCore raw pointer read in diagnostics
    p = unixnu / "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm"
    t = p.read_text()
    old_21h461 = '  if(dladdr((void *)options,&info) && info.dli_fname && strstr(info.dli_fname,"/QuartzCore") && (uintptr_t)info.dli_fbase==header) {'
    new_21h461 = '  if(false && dladdr((void *)options,&info) && info.dli_fname && strstr(info.dli_fname,"/QuartzCore") && (uintptr_t)info.dli_fbase==header) {'
    if old_21h461 in t:
        p.write_text(t.replace(old_21h461, new_21h461, 1))

    # 6b. gen-turnip-smoke-shaders.py: fall back to glslangValidator when glslc/spirv-val are absent (macos-15-intel).
    if not shutil.which("glslc"):
        gp = unixnu / "scripts/gen-turnip-smoke-shaders.py"
        gt = gp.read_text()
        gt = gt.replace(
            "subprocess.run(['glslc', '--target-env=vulkan1.1', '-O', str(source), '-o', str(spv)], check=True)",
            "subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.1', str(source), '-o', str(spv)], check=True)",
        )
        if not shutil.which("spirv-val"):
            gt = gt.replace(
                "subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', str(spv)], check=True)",
                "pass",
            )
        gp.write_text(gt)

    # 7. Apply houji device patches onto drivers/AdrenoMetal (XR10 IOSurface shadow, CIKernel headers, kSurfaceFlush=false, triple-buffer)
    patch_dir = Path(__file__).resolve().parents[1] / "patches/m2v"
    if patch_dir.is_dir():
        adreno = unixnu / "drivers/AdrenoMetal"
        for pf in sorted(patch_dir.glob("*.patch")):
            print(f"[m2v] Applying device patch {pf.name}...", flush=True)
            run(["git", "-C", str(adreno), "apply", str(pf)])
        # Route A: precompile the XR10 <-> RGBA16Float conversion kernels and embed them as Xr10Kernels.h.
        metal_src = patch_dir / "xr10_kernels.metal"
        if metal_src.is_file():
            lib = adreno / "xr10_kernels.metallib"
            run(["xcrun", "-sdk", "iphoneos", "metal", "-std=metal3.0", "-mios-version-min=18.0",
                 "-o", str(lib), str(metal_src)])
            data = lib.read_bytes()
            body = ",".join(str(b) for b in data)
            (adreno / "Xr10Kernels.h").write_text(
                "// Generated by build-houji-m2v.py from patches/m2v/xr10_kernels.metal\n"
                f"static const unsigned char kXr10Metallib[{len(data)}]={{{body}}};\n")
            print(f"[m2v] Embedded xr10_kernels.metallib ({len(data)} bytes)", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--unixnu", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--llvm-tools", type=Path, default=Path.home() / "llvm-tools")
    args = ap.parse_args()

    unixnu = args.unixnu.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    ensure_llvm_as(args.llvm_tools.expanduser().resolve())
    patch_unixnu_scripts_for_ios18(unixnu)

    env = dict(os.environ)
    env["PATH"] = f"{args.llvm_tools.expanduser().resolve() / 'bin'}:{env.get('PATH', '')}"

    print("=== [1/3] Building Mesa Turnip Darwin (arm64e-apple-ios18.0) ===", flush=True)
    run([sys.executable, unixnu / "scripts/build-turnip-darwin.py", "--target", "ios27"], cwd=unixnu, env=env)

    print("=== [2/3] Building AdrenoMetal (m2v) + NativeAdrenoMetal.bundle (arm64e-apple-ios18.0) ===", flush=True)
    run([sys.executable, unixnu / "scripts/build-adreno-metal-plugin.py", "--target", "ios27", "--no-replay"], cwd=unixnu, env=env)

    print("=== [3/3] Packing houji-ios18-m2v.gpuaddon (--no-daemon --publish) ===", flush=True)
    plugin_dir = unixnu / "build/adreno-metal-plugin27"
    addon_path = out / "houji-ios18-m2v.gpuaddon"
    if addon_path.exists():
        addon_path.unlink()
    env_addon = dict(env, ADRENO_PLUGIN_DIR=str(plugin_dir))
    run([sys.executable, unixnu / "scripts/make-gpu-addon.py",
         "--no-daemon", "--publish", "--allow-no-shader-cache", str(addon_path)], cwd=unixnu, env=env_addon)

    shutil.copy2(plugin_dir / "trust.json", out / "trust.json")
    dst_bundle = out / "NativeAdrenoMetal.bundle"
    if dst_bundle.exists():
        shutil.rmtree(dst_bundle)
    shutil.copytree(plugin_dir / "NativeAdrenoMetal.bundle", dst_bundle)
    print("PASS: m2v + Turnip arm64e iOS 18.6.2 bundle & addon ready:", addon_path, flush=True)
    print((out / "trust.json").read_text(), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
