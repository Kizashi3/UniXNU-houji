#!/usr/bin/env python3
"""Fetch & relocate prebuilt LLVM 23.1.0 + z3 + zstd sonoma x86_64 bottles from GHCR."""
import os
import shutil
import subprocess
import sys
from pathlib import Path

BOTTLES = [
    (
        "llvm",
        "https://ghcr.io/v2/homebrew/core/llvm/blobs/sha256:0b0168dc611a9d77aaa62d094178297f8a861d647cc59c43a5dc3f76bd6eb7b2",
        [
            "llvm/*/bin/llvm-objcopy",
            "llvm/*/bin/llvm-nm",
            "llvm/*/bin/llvm-ar",
            "llvm/*/bin/llvm-strip",
            "llvm/*/bin/llvm-mc",
            "llvm/*/bin/llvm-readobj",
            "llvm/*/lib/libLLVM*.dylib",
            "llvm/*/lib/c++/*.dylib",
        ],
    ),
    (
        "z3",
        "https://ghcr.io/v2/homebrew/core/z3/blobs/sha256:c425f32bab80691b5f38e709fbe2c66de6cec21c393128829eab1b80bd0d98c1",
        ["z3/*/lib/libz3*.dylib"],
    ),
    (
        "zstd",
        "https://ghcr.io/v2/homebrew/core/zstd/blobs/sha256:8b8656acd6f30bcbbb9a033ae840afea299c9f0852f71b7540492b0fe7a36742",
        ["zstd/*/lib/libzstd*.dylib"],
    ),
]


def main() -> int:
    root = Path(sys.argv[1]).expanduser().resolve()
    bin_dir = root / "bin"
    lib_dir = root / "lib"
    objcopy = bin_dir / "llvm-objcopy"
    if not (objcopy.is_file() and os.access(objcopy, os.X_OK)):
        bin_dir.mkdir(parents=True, exist_ok=True)
        lib_dir.mkdir(parents=True, exist_ok=True)
        for name, url, patterns in BOTTLES:
            print(f"[ci-llvm] Downloading {name} sonoma bottle...", flush=True)
            curl_cmd = ["curl", "-fSL", "--retry", "3", "-H", "Authorization: Bearer QQ==", url]
            tar_cmd = ["tar", "-xzf", "-", "--strip-components=2", "-C", str(root)]
            for pat in patterns:
                tar_cmd.extend(["--include", pat])
            p1 = subprocess.Popen(curl_cmd, stdout=subprocess.PIPE)
            p2 = subprocess.Popen(tar_cmd, stdin=p1.stdout)
            assert p1.stdout is not None
            p1.stdout.close()
            rc2 = p2.wait()
            rc1 = p1.wait()
            if rc1 != 0 or rc2 != 0:
                print(f"[ci-llvm] WARN {name} curl={rc1} tar={rc2}", flush=True)
        cxx_dir = lib_dir / "c++"
        if cxx_dir.is_dir():
            for p in cxx_dir.glob("*.dylib"):
                dst = lib_dir / p.name
                if not dst.exists():
                    shutil.copy2(p, dst, follow_symlinks=False)
        libs = {p.name: p for p in lib_dir.glob("*.dylib")}
        print(f"[ci-llvm] Extracted bins={[p.name for p in sorted(bin_dir.glob('*'))]} libs={sorted(libs)}", flush=True)
        targets = [
            p for p in list(bin_dir.glob("*")) + list(lib_dir.glob("*.dylib"))
            if p.is_file() and not p.is_symlink()
        ]
        for t in targets:
            os.chmod(t, t.stat().st_mode | 0o200)
            is_bin = (t.parent.name == "bin")
            out = subprocess.check_output(["otool", "-L", str(t)], text=True)
            for line in out.splitlines()[1:]:
                dep = line.strip().split(" ", 1)[0]
                base = os.path.basename(dep)
                if ("@@HOMEBREW_" in dep or dep.startswith("@rpath/")) and base in libs:
                    new_dep = ("@loader_path/../lib/" if is_bin else "@loader_path/") + base
                    if dep != new_dep:
                        subprocess.run(["install_name_tool", "-change", dep, new_dep, str(t)], check=True)
            if not is_bin:
                subprocess.run(["install_name_tool", "-id", "@loader_path/" + t.name, str(t)], check=True)

    # Smoke-test Mach-O --remove-section + --globalize-symbol immediately!
    subprocess.run([str(objcopy), "--version"], check=True)
    test_c = Path("/tmp/oc_test.c")
    test_o = Path("/tmp/oc_test.o")
    test_o2 = Path("/tmp/oc_test2.o")
    test_c.write_text("static int foo(void){return 1;}\n")
    subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios18.0", "-c", str(test_c), "-o", str(test_o)], check=True)
    subprocess.run([str(objcopy), "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=_foo", str(test_o), str(test_o2)], check=True)
    for p in (test_c, test_o, test_o2):
        p.unlink(missing_ok=True)
    print("[ci-llvm] Mach-O llvm-objcopy smoke test PASSED!", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
