#!/usr/bin/env python3
import json, re, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parents[1]
out = Path(sys.argv[1]).resolve()
target = sys.argv[2] if len(sys.argv) > 2 else "arm64e-apple-ios18.0"
ios_sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
mac_sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()

bundle = out / "HoujiAudio.driver"
shutil.rmtree(bundle, ignore_errors=True)
bundle.mkdir(parents=True)

with tempfile.TemporaryDirectory() as tmp:
    hdrs = Path(tmp) / "CoreAudio"
    hdrs.mkdir()
    for h in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
        (hdrs / h).symlink_to(Path(mac_sdk) / "System/Library/Frameworks/CoreAudio.framework/Headers" / h)
    # Symlink IOKit headers from macOS SDK if iphoneos SDK lacks IOKitLib.h
    ios_iokit = Path(ios_sdk) / "System/Library/Frameworks/IOKit.framework/Headers/IOKitLib.h"
    if not ios_iokit.is_file():
        (Path(tmp) / "IOKit").symlink_to(Path(mac_sdk) / "System/Library/Frameworks/IOKit.framework/Headers")
    exe = bundle / "HoujiAudio"
    subprocess.run([
        "xcrun", "clang", "-target", target, "-isysroot", ios_sdk,
        "-I", tmp,
        "-I", str(REPO / "drivers/NativeUfs/battery/audio"),
        "-O2", "-g0", "-Wall", "-Wextra", "-Werror",
        "-bundle", "-fvisibility=hidden",
        "-framework", "CoreFoundation", "-framework", "IOKit",
        str(ROOT / "HoujiAudioPlugIn.c"), "-o", str(exe),
    ], check=True)

shutil.copy(ROOT / "Info.plist", bundle / "Info.plist")
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "org.unixnu.houji.audio", str(bundle)], check=True)
subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
detail = subprocess.run(["codesign", "--display", "--verbose=4", str(bundle)],
                        capture_output=True, text=True, check=True).stderr
m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
assert m, f"CDHash not found in:\n{detail}"
cdhash = m.group(1)
(out / "trust.json").write_text(json.dumps({"cdhash": cdhash}, indent=2) + "\n")
print(f"[OK] Built {bundle} CDHash={cdhash}")
