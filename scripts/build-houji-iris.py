#!/usr/bin/env python3
"""Build Xiaomi 14 (houji, SM8650) Iris33 VPU3.3 hardware video codec archive.

Compiles:
  1. Embedded Xiaomi 14 OEM-signed `vpu33_4v.mbn` (`HoujiIrisFirmwareData.S`).
  2. Pinned `QcomIris` C core (`drivers/HoujiIris/qcom-iris/src/*.c`) + Linux v7.3.3
     `iris_vpu_buffer.c` + `PadIrisClock.c` + `Sm8550AppsSmmu.c`.
  3. Xiaomi 14 Iris33 platform glue (`HoujiIrisVideoProbe.cpp`), `IrisMedia.cpp`,
     `VtHost.cpp`, and late-init `VtParavirt.late.o` (`AppleVideoToolboxParavirtualizationDriver`).

Output:
  build/houji-iris/libHoujiIris.a
  build/houji-iris/build-report.json
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import ARCH, TRIPLE, check_object  # noqa: E402

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or ROOT.parent / 'device')
UNIXNU = Path(os.path.realpath(ROOT / 'components.toml')).parent
OUT = ROOT / 'build/houji-iris'
OUT.mkdir(parents=True, exist_ok=True)

C_RECIPE = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json'
CXX_RECIPE = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def find_llvm_objcopy() -> Path:
    for cand in (
        shutil.which('llvm-objcopy'),
        '/opt/homebrew/opt/llvm/bin/llvm-objcopy',
        '/usr/local/opt/llvm/bin/llvm-objcopy',
    ):
        if cand and Path(cand).is_file():
            return Path(cand)
    prefix = run(['brew', '--prefix', 'llvm'], text=True).strip()
    p = Path(prefix) / 'bin/llvm-objcopy'
    if p.is_file():
        return p
    raise SystemExit('build-houji-iris: llvm-objcopy not found')


def resolve_video_firmware() -> Path:
    candidates = []
    env_dir = os.environ.get('UNIXNU_VIDEO_FIRMWARE_DIR')
    if env_dir:
        candidates.append(Path(env_dir))
    candidates += [
        DEVICE / '.cache/firmware/video',
        ROOT / '.cache/firmware/video',
        DEVICE / '.cache/firmware',
    ]
    for d in candidates:
        if not d.is_dir():
            continue
        for name in ('vpu33_4v.mbn', 'vpu33_p4.mbn'):
            p = d / name
            if p.is_file() and p.stat().st_size >= 65536:
                return p
        for p in sorted(d.glob('vpu33*.mbn')):
            if p.is_file() and p.stat().st_size >= 65536:
                return p
    raise SystemExit(
        'Missing Xiaomi 14 signed Iris33 video firmware (vpu33_4v.mbn). '
        f'Extract into {DEVICE / ".cache/firmware/video"} or set UNIXNU_VIDEO_FIRMWARE_DIR.'
    )


def compile_unit(record: dict, src: Path, dst: Path, extra_flags: list[str], cxx: bool) -> None:
    args = record['arguments']
    cmd = [args[0]]
    i = 1
    while i < len(args):
        value = args[i]
        if value == record['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif value in ('-MD', '-MMD', '-MP'):
            pass
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += [
        '-Os',
        '-Wall', '-Wextra',
        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
        '-Wno-sign-compare', '-Wno-sign-conversion', '-Wno-missing-field-initializers',
        '-Wno-deprecated-declarations', '-Wno-unknown-warning-option',
        '-Wno-implicit-fallthrough',
    ]
    if cxx:
        cmd += ['-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-overloaded-virtual',
                '-Wno-deprecated-enum-enum-conversion']
    else:
        cmd += ['-mgeneral-regs-only']
    cmd += extra_flags
    res = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (OUT / f'{src.stem}.log').write_text(res.stdout, encoding='utf-8')
    if res.returncode:
        raise SystemExit(f'compile failed for {src.name}:\n{res.stdout[-4000:]}')
    check_object(dst.read_bytes(), src.name)


def main() -> None:
    fw_path = resolve_video_firmware().resolve()
    fw_bytes = fw_path.read_bytes()
    if fw_bytes[:4] != b'\x7fELF':
        raise SystemExit(f'{fw_path} is not an ELF/MBN image (magic={fw_bytes[:4]!r})')
    fw_sha = hashlib.sha256(fw_bytes).hexdigest()
    print(f'HOUJI IRIS33: embedding {fw_path.name} ({len(fw_bytes)} B, sha256={fw_sha[:16]}...)', flush=True)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    objcopy = find_llvm_objcopy()

    # 1. Assemble embedded firmware binary object (.incbin)
    fw_asm = OUT / 'HoujiIrisFirmwareData.S'
    fw_asm.write_text(
        '.section __DATA,__const\n'
        '.p2align 4\n'
        '.globl _houji_iris_vpu33_fw\n'
        '_houji_iris_vpu33_fw:\n'
        f'  .incbin "{fw_path}"\n'
        '.p2align 2\n'
        '.globl _houji_iris_vpu33_fw_size\n'
        '_houji_iris_vpu33_fw_size:\n'
        f'  .long {len(fw_bytes)}\n',
        encoding='utf-8',
    )
    fw_obj = OUT / 'HoujiIrisFirmwareData.o'
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', fw_asm, '-o', fw_obj])
    check_object(fw_obj.read_bytes(), fw_obj.name)

    iris_root = DEVICE / 'drivers/HoujiIris'
    qcom_iris = iris_root / 'qcom-iris'
    linux_iris = iris_root / 'linux'
    plat_dir = iris_root / 'platform'
    batt_dir = DEVICE / 'drivers/NativeUfs/battery'
    sm8550_dir = DEVICE / 'vendor/gpu/Sm8550Platform'
    armsmmu_dir = UNIXNU / 'kits/ArmSmmu4K'
    osfmk_inc = ROOT / '.cache/xnu-work/osfmk'

    c_includes = [
        '-I', str(qcom_iris / 'include'),
        '-I', str(qcom_iris / 'src'),
        '-I', str(qcom_iris / 'shim'),
        '-I', str(linux_iris),
        '-I', str(plat_dir),
        '-I', str(batt_dir),
        '-I', str(sm8550_dir),
        '-I', str(armsmmu_dir),
        '-I', str(osfmk_inc),
    ]
    cpp_includes = [
        '-I', str(qcom_iris / 'include'),
        '-I', str(qcom_iris / 'kernel'),
        '-I', str(qcom_iris / 'shim'),
        '-I', str(linux_iris),
        '-I', str(plat_dir),
        '-I', str(batt_dir),
        '-I', str(sm8550_dir),
        '-I', str(armsmmu_dir),
        '-I', str(osfmk_inc),
    ]

    c_record = json.loads(C_RECIPE.read_text().strip().rstrip(','))
    cxx_record = json.loads(CXX_RECIPE.read_text().strip().rstrip(','))

    objects: list[Path] = [fw_obj]

    # 2. Compile C units (QcomIris core + iris_vpu_buffer + PadIrisClock + Sm8550AppsSmmu)
    c_sources = (
        sorted((qcom_iris / 'src').glob('*.c'))
        + [linux_iris / 'iris_vpu_buffer.c', plat_dir / 'PadIrisClock.c', sm8550_dir / 'Sm8550AppsSmmu.c']
    )
    for src in c_sources:
        dst = OUT / (src.stem + '.c.o')
        compile_unit(c_record, src, dst, c_includes, cxx=False)
        objects.append(dst)

    # 3. Compile C++ units (HoujiIrisVideoProbe + IrisMedia + VtHost + VtParavirt.late.o)
    cpp_sources = [
        plat_dir / 'HoujiIrisVideoProbe.cpp',
        qcom_iris / 'kernel/IrisMedia.cpp',
        qcom_iris / 'kernel/VtHost.cpp',
        qcom_iris / 'kernel/VtParavirt.cpp',
    ]
    for src in cpp_sources:
        dst = OUT / (src.stem + '.o')
        compile_unit(cxx_record, src, dst, cpp_includes, cxx=True)
        if src.name == 'VtParavirt.cpp':
            late = OUT / 'VtParavirt.late.o'
            run([
                objcopy,
                '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp',
                dst,
                late,
            ])
            check_object(late.read_bytes(), late.name)
            objects.append(late)
        else:
            objects.append(dst)

    # 4. Archive into build/houji-iris/libHoujiIris.a
    archive = OUT / 'libHoujiIris.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *objects])

    (OUT / 'build-report.json').write_text(json.dumps({
        'target': TRIPLE,
        'arch': ARCH,
        'firmware_file': fw_path.name,
        'firmware_bytes': len(fw_bytes),
        'firmware_sha256': fw_sha,
        'objects': [o.name for o in objects],
        'archive_sha256': sha(archive),
    }, indent=2) + '\n', encoding='utf-8')
    print(f'HOUJI IRIS33: {len(objects)} objects ({TRIPLE}) -> {archive.name} ({archive.stat().st_size} B)', flush=True)


if __name__ == '__main__':
    main()
