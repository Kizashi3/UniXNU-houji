#!/usr/bin/env python3
"""Build houji SM8650 NativeUfs + arm64e deferred IOBlockStorageDevice adapter.

Produces build/sheng-ufs/libShengUfs.a (the exact archive path linked by
UniXNU/scripts/build-xnu-4k-baseline.sh when XNU_NATIVE_UFS=1).
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def find_objcopy() -> str:
    for candidate in (
        shutil.which("llvm-objcopy"),
        "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
        "/usr/local/opt/llvm/bin/llvm-objcopy",
    ):
        if candidate and Path(candidate).is_file():
            return str(candidate)
    try:
        prefix = subprocess.check_output(["brew", "--prefix", "llvm"], text=True).strip()
        p = Path(prefix) / "bin/llvm-objcopy"
        if p.is_file():
            return str(p)
    except Exception:
        pass
    raise SystemExit("build-houji-source-storage: llvm-objcopy not found")


def compile_cpp(record: dict, source: Path, output: Path, includes: list[str], extra: list[str]) -> None:
    arguments = record["arguments"]
    cmd = []
    i = 0
    replaced = False
    while i < len(arguments):
        val = arguments[i]
        if val == record["file"]:
            cmd.append(str(source))
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(output)])
            i += 1
        elif val in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP"):
            pass
        elif val == "-Xclang" and i + 1 < len(arguments) and arguments[i + 1].startswith("-W"):
            i += 1
        elif val.startswith("-O") and any(e.startswith("-O") for e in extra):
            pass
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit("IOPlatformExpert.cpo.json missing source path")
    cmd += [
        "-Wall", "-Wextra", "-Wno-error",
        "-Wno-unused-parameter", "-Wno-c99-designator",
        "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
        "-Wno-unknown-warning-option", "-Wno-sign-conversion", "-Wno-implicit-int-conversion",
        "-mgeneral-regs-only",
        *includes,
        *extra,
    ]
    (output.with_suffix(".cmd.json")).write_text(json.dumps(cmd, indent=2) + "\n")
    res = subprocess.run(cmd, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (output.with_suffix(".log")).write_text(res.stdout)
    if res.returncode != 0:
        print(f"=== FAILED compiling {source.name} ===", file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        raise SystemExit(res.returncode)
    print(f"COMPILED {source.name} -> {output.name} ({output.stat().st_size} B)")


def compile_c(record: dict, source: Path, output: Path, includes: list[str], extra: list[str]) -> None:
    arguments = record["arguments"]
    cmd = []
    i = 0
    replaced = False
    while i < len(arguments):
        val = arguments[i]
        if val == record["file"]:
            cmd.extend(["-x", "c", "-std=gnu11", str(source)])
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(output)])
            i += 1
        elif i == 0 and val.endswith("clang++"):
            cmd.append(val[:-2])
        elif val in ("-MF", "-MT", "-MQ", "-MJ", "-x"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP", "--driver-mode=g++", "-fsized-deallocation",
                     "-fc++-static-destructors=none", "-fapple-kext", "-xc++", "-xobjective-c++",
                     "-fno-rtti", "-fno-exceptions", "-fcheck-new", "-fapple-pragma-pack"):
            pass
        elif val.startswith("-std=") or val.startswith("-stdlib="):
            pass
        elif val == "-Xclang" and i + 1 < len(arguments) and arguments[i + 1].startswith("-W"):
            i += 1
        elif val.startswith("-O") and any(e.startswith("-O") for e in extra):
            pass
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit("IOPlatformExpert.cpo.json missing source path")
    cmd += [
        "-Wall", "-Wextra", "-Wno-error",
        "-Wno-unused-parameter", "-Wno-unknown-warning-option",
        "-Wno-sign-conversion", "-Wno-implicit-int-conversion",
        "-mgeneral-regs-only",
        *includes,
        *extra,
    ]
    (output.with_suffix(".cmd.json")).write_text(json.dumps(cmd, indent=2) + "\n")
    res = subprocess.run(cmd, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (output.with_suffix(".log")).write_text(res.stdout)
    if res.returncode != 0:
        print(f"=== FAILED compiling C {source.name} ===", file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        raise SystemExit(res.returncode)
    print(f"COMPILED C {source.name} -> {output.name} ({output.stat().st_size} B)")


def main() -> int:
    device = Path(os.environ.get("UNIXNU_DEVICE", str(ROOT))).resolve()
    driver_dir = device / "drivers/NativeUfs"
    if not (driver_dir / "NativeUfs.cpp").is_file():
        driver_dir = ROOT / "drivers/NativeUfs"
    if not (driver_dir / "NativeUfs.cpp").is_file():
        raise SystemExit(f"NativeUfs.cpp not found under {device} or {ROOT}")

    storage = ROOT / "refer/IOStorageFamily"
    ioblock_orig = storage / "IOBlockStorageDevice.cpp"
    if not ioblock_orig.is_file():
        raise SystemExit(f"Missing {ioblock_orig}; fetch IOStorageFamily first")

    storage_inc = ROOT / "build/storage-abi/include"
    if not (storage_inc / "IOKit/storage/IOBlockStorageDevice.h").is_file():
        raise SystemExit(f"Missing prepared storage headers in {storage_inc}")

    recipe = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.loads(recipe.read_text().strip().rstrip(","))

    out = ROOT / "build/houji-source-storage"
    out.mkdir(parents=True, exist_ok=True)

    # Generate deferred IOBlockStorageDevice adapter subclassing prelinked IOBlockStorageDevice at runtime
    orig_text = ioblock_orig.read_text()
    macro = "OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)"
    if orig_text.count(macro) != 1:
        raise SystemExit(f"Expected exactly 1 {macro} in {ioblock_orig}")
    ioblock_gen = out / "IOBlockStorageDevice.cpp"
    ioblock_gen.write_text(orig_text.replace(macro, """
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
"""))

    unixnu_root = Path(os.path.realpath(ROOT / "components.toml")).parent if (ROOT / "components.toml").exists() else ROOT
    ramblock_src = (ROOT / "drivers/RamBlock") if (ROOT / "drivers/RamBlock/NativeRamBlock.cpp").is_file() else (unixnu_root / "drivers/RamBlock")
    ramblock_dir = out / "ramblock"
    shutil.rmtree(ramblock_dir, ignore_errors=True)
    shutil.copytree(ramblock_src, ramblock_dir, ignore=shutil.ignore_patterns(".git"))
    rb_patch_dir = device / "patches/drivers/RamBlock"
    if rb_patch_dir.is_dir():
        for pf in sorted(rb_patch_dir.glob("*.patch")):
            rev = subprocess.run(["patch", "-d", str(ramblock_dir), "-p1", "-R", "--dry-run", "--silent", "--force", "-i", str(pf)],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if rev.returncode == 0:
                continue
            subprocess.run(["patch", "-d", str(ramblock_dir), "-p1", "--forward", "--quiet", "-i", str(pf)], check=True)
    keystore_dir = (ROOT / "drivers/AppleKeyStoreState") if (ROOT / "drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp").is_file() else (unixnu_root / "drivers/AppleKeyStoreState")
    for req in (ramblock_dir / "NativeRamBlock.cpp", keystore_dir / "NativeKeyStoreEvents.cpp"):
        if not req.is_file():
            raise SystemExit(f"Missing required UniXNU driver source: {req}")
    includes = [
        "-I", str(storage_inc),
        "-I", str(driver_dir),
        "-I", str(driver_dir / "battery"),
        "-I", str(driver_dir / "battery/baseband"),
        "-I", str(driver_dir / "battery/audio"),
        "-I", str(ramblock_dir),
        "-I", str(keystore_dir),
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
    ]
    extra = ["-DNATIVE_UFS_ROOT_PUBLICATION=1"]

    objcopy = find_objcopy()
    sources = [
        ioblock_gen,
        driver_dir / "NativeUfs.cpp",
        ramblock_dir / "NativeRamBlock.cpp",
        keystore_dir / "NativeKeyStoreEvents.cpp",
        driver_dir / "HoujiKeyStore.cpp",
        driver_dir / "HoujiSourceStorage.cpp",
    ]
    objects = []
    for src in sources:
        obj = out / (src.stem + ".o")
        unit_extra = [*extra, "-Oz"]
        compile_cpp(record, src, obj, includes, unit_extra)
        if src.name in ("IOBlockStorageDevice.cpp", "NativeUfs.cpp", "NativeRamBlock.cpp"):
            late = obj.with_suffix(".late.o")
            sym = f"__GLOBAL__sub_I_{src.name}"
            subprocess.run(
                [objcopy, "--remove-section=__DATA,__mod_init_func", f"--globalize-symbol={sym}", str(obj), str(late)],
                check=True,
            )
            nm_out = subprocess.check_output(["xcrun", "nm", "-g", str(late)], text=True)
            if sym not in nm_out:
                raise SystemExit(f"Expected globalized symbol {sym} missing in {late}")
            objects.append(late)
        else:
            objects.append(obj)

    battery_dir = driver_dir / "battery"
    if (battery_dir / "HoujiBatteryEntry.cpp").is_file():
        units = sorted([*battery_dir.glob("*.c"), *battery_dir.glob("*.cpp")])
        bb_cpp = battery_dir / "baseband/coachz_baseband.cpp"
        if bb_cpp.is_file():
            units.append(bb_cpp)
        for unit in units:
            obj = out / (unit.stem + ".battery.o")
            bat_extra = [*extra, "-Oz"]
            if unit.suffix == ".c":
                compile_c(record, unit, obj, includes, bat_extra)
            else:
                compile_cpp(record, unit, obj, includes, bat_extra)
            objects.append(obj)

    audio_dir = battery_dir / "audio"
    if audio_dir.is_dir():
        for unit in sorted([*audio_dir.glob("*.c"), *audio_dir.glob("*.cpp")]):
            obj = out / (unit.stem + ".audio.o")
            aud_extra = [*extra, "-Oz"]
            if unit.suffix == ".c":
                compile_c(record, unit, obj, includes, aud_extra)
                objects.append(obj)
            else:
                compile_cpp(record, unit, obj, includes, aud_extra)
                if unit.name in ("HoujiAudioService.cpp", "HoujiTorch.cpp", "HoujiHaptics.cpp"):
                    late = obj.with_suffix(".late.o")
                    sym = f"__GLOBAL__sub_I_{unit.name}"
                    subprocess.run(
                        [objcopy, "--remove-section=__DATA,__mod_init_func", f"--globalize-symbol={sym}", str(obj), str(late)],
                        check=True,
                    )
                    nm_out = subprocess.check_output(["xcrun", "nm", "-g", str(late)], text=True)
                    if sym not in nm_out:
                        raise SystemExit(f"Expected globalized symbol {sym} missing in {late}")
                    objects.append(late)
                else:
                    objects.append(obj)

    bt_dir = device / "drivers/HoujiBluetooth"
    if not (bt_dir / "HoujiBluetoothProbe.cpp").is_file():
        bt_dir = ROOT / "drivers/HoujiBluetooth"
    if (bt_dir / "HoujiBluetoothProbe.cpp").is_file():
        bsd_recipe = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json"
        bsd_record = json.loads(bsd_recipe.read_text().strip().rstrip(","))
        bt_includes = [
            "-I", str(bt_dir),
            "-I", str(bt_dir / "qbt/include"),
            "-I", str(bt_dir / "qbt/src"),
            "-I", str(bt_dir / "qbt/shim"),
            "-I", str(bt_dir / "qbt/linux"),
            *includes,
        ]
        bt_c_sources = [
            bt_dir / "qbt/src/qbt_core.c",
            bt_dir / "qbt/src/qbt_geni.c",
            bt_dir / "qbt/src/qbt_linux.c",
            bt_dir / "qbt/src/qbt_transport.c",
            bt_dir / "qbt/linux/btqca.c",
            bt_dir / "HoujiBluetoothFirmware.c",
            bt_dir / "HoujiBtHciShim.c",
        ]
        for unit in bt_c_sources:
            obj = out / (unit.stem + ".bt.o")
            compile_c(bsd_record, unit, obj, bt_includes, [*extra, "-DKERNEL", "-Oz"])
            objects.append(obj)
        bt_cpp_sources = [
            bt_dir / "HoujiGeniUart.cpp",
            bt_dir / "HoujiBluetoothProbe.cpp",
        ]
        for unit in bt_cpp_sources:
            obj = out / (unit.stem + ".bt.o")
            compile_cpp(record, unit, obj, bt_includes, [*extra, "-Oz"])
            objects.append(obj)

    cam_dir = device / "drivers/HoujiCamera"
    if not (cam_dir / "HoujiCameraProbe.cpp").is_file():
        cam_dir = ROOT / "drivers/HoujiCamera"
    if (cam_dir / "HoujiCameraProbe.cpp").is_file():
        cam_includes = ["-I", str(cam_dir), *includes]
        cam_cpp_sources = [
            cam_dir / "HoujiCameraPower.cpp",
            cam_dir / "HoujiCameraCci.cpp",
            cam_dir / "HoujiCameraTables.cpp",
            cam_dir / "HoujiCameraCsiphy.cpp",
            cam_dir / "HoujiCameraService.cpp",
            cam_dir / "HoujiCameraProbe.cpp",
        ]
        for unit in cam_cpp_sources:
            obj = out / (unit.stem + ".cam.o")
            compile_cpp(record, unit, obj, cam_includes, [*extra, "-Oz"])
            if unit.name == "HoujiCameraService.cpp":
                late = obj.with_suffix(".late.o")
                sym = f"__GLOBAL__sub_I_{unit.name}"
                subprocess.run(
                    [objcopy, "--remove-section=__DATA,__mod_init_func", f"--globalize-symbol={sym}", str(obj), str(late)],
                    check=True,
                )
                nm_out = subprocess.check_output(["xcrun", "nm", "-g", str(late)], text=True)
                if sym not in nm_out:
                    raise SystemExit(f"Expected globalized symbol {sym} missing in {late}")
                objects.append(late)
            else:
                objects.append(obj)

    archive = out / "libHoujiSourceStorage.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]], check=True)

    # Place at the exact path build-xnu-4k-baseline.sh links under XNU_NATIVE_UFS=1
    target_dir = ROOT / "build/sheng-ufs"
    target_dir.mkdir(parents=True, exist_ok=True)
    target_archive = target_dir / "libShengUfs.a"
    shutil.copyfile(archive, target_archive)
    print(f"PASS: built {target_archive} ({target_archive.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
