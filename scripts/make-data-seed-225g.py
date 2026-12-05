#!/usr/bin/env python3
"""Build a verified 225 GiB sparse APFS Data seed (OwnerData) on macOS.

Uses a macOS SPARSEBUNDLE (-layout NONE -fs APFS) so the runner only uses ~200 MiB
of physical disk while creating an exact 225 GiB (241,591,910,400 B) raw APFS
container, populates the 20H392 private/var seed + watchdog-only skip-setup prefs,
verifies with Apple fsck_apfs -n, exports non-zero 4 KiB runs into a self-verifying
HJSPRS01 gzip archive (~5-20 MiB), and round-trip verifies reconstruction via a
second clean sparsebundle + fsck_apfs -n before publishing.
"""
import argparse
import gzip
import hashlib
import json
import os
import pathlib
import plistlib
import shutil
import stat
import struct
import subprocess

BUILD = "20H392"
MOBILE = 501
WATCHDOG_ONLY = ("com.apple.watchdogd", "com.apple.datamigrator")
MINI = (
    "ShouldRunDiagnosticsMiniBuddy",
    "ShouldRunHSA2MiniBuddy",
    "ShouldRunKeychainSyncMiniBuddy",
    "ShouldRunMesaMiniBuddy",
    "ShouldRunPaymentMiniBuddy",
    "ShouldRunStandardMiniBuddy",
    "SilentICDPUpgrade",
)
MAGIC = b"HJSPRS01"
ZERO_4K = b"\x00" * 4096


def merge_pref(root: pathlib.Path, name: str, values: dict):
    path = root / "mobile/Library/Preferences" / (name + ".plist")
    path.parent.mkdir(parents=True, exist_ok=True)
    data = plistlib.loads(path.read_bytes()) if path.exists() else {}
    data.update(values)
    path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY))
    os.chmod(path, 0o600)
    os.chown(path, MOBILE, MOBILE)


def populate_owner_data(target: pathlib.Path, source_root: pathlib.Path):
    source = source_root / "private/var"
    count = total = 0

    def carry_owner(src, dst):
        st = os.stat(src, follow_symlinks=False)
        os.chown(dst, st.st_uid, st.st_gid, follow_symlinks=False)

    for current, dirs, files in os.walk(source, followlinks=False):
        dirs[:] = [name for name in dirs if name != "staged_system_apps"]
        dest = target / pathlib.Path(current).relative_to(source)
        dest.mkdir(exist_ok=True)
        os.chmod(dest, stat.S_IMODE(pathlib.Path(current).stat().st_mode))
        carry_owner(current, dest)
        for name in list(dirs) + files:
            src, dst = pathlib.Path(current) / name, dest / name
            if src.is_symlink():
                os.symlink(os.readlink(src), dst)
                if name in dirs:
                    dirs.remove(name)
            elif src.is_file():
                shutil.copy2(src, dst)
                carry_owner(src, dst)
                count += 1
                total += src.stat().st_size

    for name in (
        "keybags", "mobile/tmp", "mobile/Library/Preferences", "tmp", "run",
        "db/dyld", "cores", "logs", "spool", "lib", "preferences",
        "containers/Data", "containers/Shared", "containers/Bundle",
    ):
        (target / name).mkdir(parents=True, exist_ok=True)
    os.chmod(target / "tmp", 0o1777)
    os.chmod(target / "mobile/tmp", 0o1777)
    for current, dirs, files in os.walk(target / "mobile"):
        for entry in dirs + files:
            os.chown(os.path.join(current, entry), MOBILE, MOBILE, follow_symlinks=False)
        os.chown(current, MOBILE, MOBILE, follow_symlinks=False)
    for name in ("keybags", "db", "run", "lib", "preferences", "cores", "logs", "spool", "containers"):
        os.chown(target / name, 0, 0)

    # Apply exact seed-skip-setup.py --watchdog-only mutations
    merge_pref(target, "com.apple.purplebuddy", {
        "SetupDone": True,
        "SetupFinishedAllSteps": True,
        "SetupVersion": 11,
        "daemonizeNeedsToRun": False,
    })
    merge_pref(target, "com.apple.purplebuddy.notbackedup", {k: False for k in MINI})
    merge_pref(target, "com.apple.managedconfiguration.notbackedup", {
        "LockdownActivationIndicatesCloudConfigurationAvailable": False,
    })
    merge_pref(target, "com.apple.springboard", {
        "BKNoWatchdogs": True,
        "FBLaunchWatchdogExceptions": {"com.apple.purplebuddy": 100.0},
        "MCForceShowCloudConfigurationUI": False,
        "SBDisableAutoDim": True,
        "SBDontDimOrLockOnAC": False,
        "SBDontLockEver": False,
        "SBDisableIdleSleep": True,
        "SBLastSystemVersion": BUILD,
        "SBFWebClipUtilitiesLastSanitizedBuildVersionUserDefaultsKey": BUILD,
        "SBShowBatteryPercentage": True,
        "CAEnableDeepFramebuffer": False,
        "CAEnableFramebufferCompression": False,
        "CAEnableIOSurfaceCompression": False,
        "ForceNoBuddy": True,
    })
    # Pre-seed 8-bit BGRA display prefs so backboardd never allocates a 10-bit b3a8 deep framebuffer on Boot #1
    # and set ForceNoBuddy=True in .GlobalPreferences so SetupAssistant skips the post-update MiniBuddy screen.
    ca_prefs = {
        "CAEnableDeepFramebuffer": False,
        "CAEnableFramebufferCompression": False,
        "CAEnableIOSurfaceCompression": False,
    }
    merge_pref(target, "com.apple.backboardd", ca_prefs)
    merge_pref(target, ".GlobalPreferences", {
        **ca_prefs,
        "ForceNoBuddy": True,
        "AppleLanguages": ["zh-Hans-US", "en"],
        "AppleLocale": "zh-Hans_US",
    })
    root_prefs = target / "root/Library/Preferences"
    root_prefs.mkdir(parents=True, exist_ok=True)
    for d in (target / "root", target / "root/Library", root_prefs):
        os.chmod(d, 0o755)
        os.chown(d, 0, 0)
    for fn, vals in (
        ("com.apple.backboardd.plist", ca_prefs),
        (".GlobalPreferences.plist", {"CAEnableDeepFramebuffer": False, "ForceNoBuddy": True}),
    ):
        rp = root_prefs / fn
        rp.write_bytes(plistlib.dumps(vals, fmt=plistlib.FMT_BINARY))
        os.chmod(rp, 0o644)
        os.chown(rp, 0, 0)
    merge_pref(target, "com.apple.DataMigration", {"LastSystemVersion": BUILD})
    merge_pref(target, "com.apple.migration", {
        "LastSystemVersion": BUILD,
        "DMUserDataDisposition": {
            "SyntheticDidUpgrade": False,
            "buildVersion": BUILD,
        },
    })
    for sub in ("Bundle", "Data/System", "Shared/SystemGroup", "Temp"):
        d = target / "containers" / sub
        d.mkdir(parents=True, exist_ok=True)
        os.chown(d, MOBILE, MOBILE)

    ark_uuid = "3F2A9C1E-5B7D-4A62-9E10-8C4D6B2F77A1"
    ark = target / "containers/Data/System" / ark_uuid
    internal = ark / "Library/internal"
    internal.mkdir(parents=True, exist_ok=True)
    meta = ark / ".com.apple.mobile_container_manager.metadata.plist"
    meta.write_bytes(plistlib.dumps({
        "MCMMetadataIdentifier": "com.apple.mobileactivationd",
        "MCMMetadataUUID": ark_uuid,
        "MCMMetadataContentClass": 1,
        "MCMMetadataSchemaVersion": 1,
    }, fmt=plistlib.FMT_BINARY))
    (internal / "data_ark.plist").write_bytes(plistlib.dumps({
        "-ActivationState": "Activated",
        "-BrickState": False,
        "-BuildVersion": BUILD,
        "-ProductVersion": "16.7.16",
        "-DataMigrationCompleted": True,
        "-PreSydroDataMigrationCompleted": True,
    }, fmt=plistlib.FMT_BINARY))
    for d in (ark, ark / "Library"):
        os.chmod(d, 0o755)
        os.chown(d, 0, 0)
    os.chmod(internal, 0o755)
    os.chown(internal, MOBILE, MOBILE)
    os.chmod(meta, 0o644)
    os.chown(meta, 0, 0)
    os.chmod(internal / "data_ark.plist", 0o600)
    os.chown(internal / "data_ark.plist", MOBILE, MOBILE)

    # Also seed the kernel-expected activation ark UUID and ManagedConfiguration LastMigratedBuild=20H392
    for extra_ark_uuid in ("62339402-23CD-44D6-A850-53E6216F1EBC1",):
        eark = target / "containers/Data/System" / extra_ark_uuid
        eint = eark / "Library/internal"
        eint.mkdir(parents=True, exist_ok=True)
        emeta = eark / ".com.apple.mobile_container_manager.metadata.plist"
        emeta.write_bytes(plistlib.dumps({
            "MCMMetadataIdentifier": "com.apple.mobileactivationd",
            "MCMMetadataUUID": extra_ark_uuid,
            "MCMMetadataContentClass": 1,
            "MCMMetadataSchemaVersion": 1,
        }, fmt=plistlib.FMT_BINARY))
        (eint / "data_ark.plist").write_bytes(plistlib.dumps({
            "-ActivationState": "Activated",
            "-BrickState": False,
            "-BuildVersion": BUILD,
            "-ProductVersion": "16.7.16",
            "-DataMigrationCompleted": True,
            "-PreSydroDataMigrationCompleted": True,
        }, fmt=plistlib.FMT_BINARY))
        for d in (eark, eark / "Library"):
            os.chmod(d, 0o755)
            os.chown(d, 0, 0)
        os.chmod(eint, 0o755)
        os.chown(eint, MOBILE, MOBILE)
        os.chmod(emeta, 0o644)
        os.chown(emeta, 0, 0)
        os.chmod(eint / "data_ark.plist", 0o600)
        os.chown(eint / "data_ark.plist", MOBILE, MOBILE)

    mc_root = target / "containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles"
    mc_pub = mc_root / "Library/ConfigurationProfiles/PublicInfo"
    mc_pub.mkdir(parents=True, exist_ok=True)
    mc_meta = mc_pub / "MCMeta.plist"
    mc_meta.write_bytes(plistlib.dumps({"LastMigratedBuild": BUILD}, fmt=plistlib.FMT_BINARY))
    os.chmod(mc_meta, 0o644)
    os.chown(mc_meta, 0, 0)

    # Populate /private/var/ngpu/launchd with stock 20H392 LaunchDaemons (including
    # com.apple.mobileactivationd.plist) + com.houji.vktest.plist probe marker so
    # houji-launchd-bind=1 succeeds on boot (exact Boot 46 behavior, zero Setup hang).
    ngpu_dir = target / "ngpu"
    launchd_dir = ngpu_dir / "launchd"
    launchd_dir.mkdir(parents=True, exist_ok=True)
    for d in (ngpu_dir, launchd_dir):
        os.chmod(d, 0o755)
        os.chown(d, 0, 0)
    src_ld = source_root / "System/Library/LaunchDaemons"
    ld_count = 0
    for item in sorted(src_ld.iterdir()):
        dst_item = launchd_dir / item.name
        if item.is_symlink():
            os.symlink(os.readlink(item), dst_item)
            os.chown(dst_item, 0, 0, follow_symlinks=False)
        elif item.is_file():
            shutil.copy2(item, dst_item)
            os.chmod(dst_item, 0o644)
            os.chown(dst_item, 0, 0)
            ld_count += 1
    vk_plist = launchd_dir / "com.houji.vktest.plist"
    vk_plist.write_bytes(plistlib.dumps({
        "Label": "com.houji.vktest",
        "ProgramArguments": ["/private/var/ngpu/bin/vktest"],
        "RunAtLoad": False,
        "KeepAlive": False,
        "ThrottleInterval": 30,
        "StandardOutPath": "/dev/console",
        "StandardErrorPath": "/dev/console",
        "EnvironmentVariables": {
            "TU_DARWIN_OPEN_TYPE": "0x4147",
            "TU_DARWIN_SERVICE": "IOAcceleratorES",
            "TU_DEBUG": "sysmem,nocb",
        },
    }, fmt=plistlib.FMT_BINARY))
    os.chmod(vk_plist, 0o644)
    os.chown(vk_plist, 0, 0)
    print(f"Populated /ngpu/launchd with {ld_count} OS plists + com.houji.vktest.plist")

    db = target / "db/com.apple.xpc.launchd"
    db.mkdir(parents=True, exist_ok=True)
    (db / "disabled.plist").write_bytes(plistlib.dumps(
        {label: True for label in WATCHDOG_ONLY}, fmt=plistlib.FMT_BINARY))
    os.chmod(db / "disabled.plist", 0o644)
    os.chown(db / "disabled.plist", 0, 0)
    return count, total


def fsck_sparsebundle(bundle: pathlib.Path, expected_bytes: int):
    info = plistlib.loads(subprocess.check_output([
        "hdiutil", "attach", "-nomount", "-readonly", "-nobrowse", "-plist", str(bundle)
    ]))
    dev = info["system-entities"][0]["dev-entry"]
    rdev = dev.replace("/dev/disk", "/dev/rdisk", 1)
    try:
        with open(rdev, "rb") as f:
            blk0 = f.read(4096)
        assert blk0[32:36] == b"NXSB", f"Missing NXSB magic on {rdev}: {blk0[32:36]!r}"
        bsize, bcount = struct.unpack_from("<IQ", blk0, 36)
        assert bsize == 4096 and bsize * bcount == expected_bytes, (
            f"APFS geometry mismatch: bsize={bsize} bcount={bcount} total={bsize*bcount} != {expected_bytes}"
        )
        print(f"Verified NXSB on {rdev}: bsize={bsize} bcount={bcount} ({expected_bytes} B)")
        subprocess.run(["fsck_apfs", "-n", rdev], check=True)
        print(f"fsck_apfs -n PASSED on {rdev}")
    finally:
        subprocess.run(["hdiutil", "detach", dev], check=True)


def export_hjsprs(bundle: pathlib.Path, out_gz: pathlib.Path, volume_uuid: str, expected_bytes: int):
    info = plistlib.loads((bundle / "Info.plist").read_bytes())
    band_size = int(info["band-size"])
    bundle_size = int(info["size"])
    assert bundle_size == expected_bytes, f"Bundle size {bundle_size} != {expected_bytes}"
    assert band_size % 4096 == 0, f"Unaligned band-size {band_size}"

    bands_dir = bundle / "bands"
    band_files = sorted(bands_dir.iterdir(), key=lambda p: int(p.name, 16))
    print(f"Scanning {len(band_files)} allocated bands (band_size={band_size})...")

    runs = []
    cur_off = None
    cur_buf = bytearray()

    def flush():
        nonlocal cur_off, cur_buf
        if cur_off is not None and cur_buf:
            b = bytes(cur_buf)
            runs.append((cur_off, len(b), hashlib.sha256(b).digest(), b))
        cur_off = None
        cur_buf = bytearray()

    for bf in band_files:
        idx = int(bf.name, 16)
        base_off = idx * band_size
        raw = bf.read_bytes()
        # Pad partial trailing band with zeros to 4K boundary
        rem = len(raw) % 4096
        if rem:
            raw += b"\x00" * (4096 - rem)
        for rel in range(0, len(raw), 4096):
            off = base_off + rel
            if off >= expected_bytes:
                break
            blk = raw[rel:rel + 4096]
            if blk != ZERO_4K:
                if cur_off is None:
                    cur_off = off
                    cur_buf.extend(blk)
                elif cur_off + len(cur_buf) == off:
                    cur_buf.extend(blk)
                else:
                    flush()
                    cur_off = off
                    cur_buf.extend(blk)
            else:
                flush()
        flush()

    total_nonzero = sum(r[1] for r in runs)
    max_end = max((r[0] + r[1] for r in runs), default=0)
    print(f"Extracted {len(runs)} non-zero runs, total_nonzero={total_nonzero} B ({total_nonzero/1048576:.2f} MiB), max_end={max_end}")

    uuid_bytes = volume_uuid.encode("ascii")[:36].ljust(36, b"\x00")
    hdr = struct.pack("<8sIIQII36s", MAGIC, 1, 4096, expected_bytes, len(runs), 0, uuid_bytes)
    assert len(hdr) == 68

    with gzip.open(out_gz, "wb", compresslevel=9) as gz:
        gz.write(hdr)
        for off, length, digest, data in runs:
            gz.write(struct.pack("<QQ32s", off, length, digest))
            gz.write(data)

    gz_size = out_gz.stat().st_size
    print(f"Wrote {out_gz}: {gz_size} B ({gz_size/1048576:.2f} MiB)")
    return {
        "runs": len(runs),
        "allocated_bands": len(band_files),
        "band_size": band_size,
        "nonzero_bytes": total_nonzero,
        "max_nonzero_end": max_end,
        "gz_bytes": gz_size,
        "gz_sha256": hashlib.sha256(out_gz.read_bytes()).hexdigest(),
    }


def roundtrip_verify(out_gz: pathlib.Path, work_dir: pathlib.Path, expected_bytes: int):
    rt_bundle = work_dir / "roundtrip.sparsebundle"
    if rt_bundle.exists():
        shutil.rmtree(rt_bundle)
    # Create an empty unformatted sparsebundle of exact size (no FS), then write ONLY our HJSPRS01 runs!
    size_mib = expected_bytes >> 20
    subprocess.run([
        "hdiutil", "create", "-size", f"{size_mib}m", "-layout", "NONE",
        "-type", "SPARSEBUNDLE", str(rt_bundle),
    ], check=True)
    info = plistlib.loads((rt_bundle / "Info.plist").read_bytes())
    band_size = int(info["band-size"])
    bands_dir = rt_bundle / "bands"
    bands_dir.mkdir(exist_ok=True)

    # Clear any pre-created bands so roundtrip starts from pure zero container
    for f in list(bands_dir.iterdir()):
        f.unlink()

    open_bands = {}

    def get_band(bidx: int):
        if bidx not in open_bands:
            open_bands[bidx] = bytearray(band_size)
        return open_bands[bidx]

    with gzip.open(out_gz, "rb") as gz:
        hdr = gz.read(68)
        magic, ver, bsz, cbytes, rcnt, _, _ = struct.unpack("<8sIIQII36s", hdr)
        assert magic == MAGIC and ver == 1 and bsz == 4096 and cbytes == expected_bytes
        for _ in range(rcnt):
            off, length, exp_sha = struct.unpack("<QQ32s", gz.read(48))
            data = gz.read(length)
            assert len(data) == length and hashlib.sha256(data).digest() == exp_sha
            pos = 0
            while pos < length:
                abs_off = off + pos
                bidx = abs_off // band_size
                boff = abs_off % band_size
                take = min(length - pos, band_size - boff)
                buf = get_band(bidx)
                buf[boff:boff + take] = data[pos:pos + take]
                pos += take

    for bidx, buf in open_bands.items():
        (bands_dir / f"{bidx:x}").write_bytes(bytes(buf))
    open_bands.clear()

    # 1. Apple fsck_apfs -n on reconstructed container!
    fsck_sparsebundle(rt_bundle, expected_bytes)

    # 2. Mount reconstructed container read-only and verify critical seed files & ownership!
    mnt = work_dir / "rt-mnt"
    mnt.mkdir(exist_ok=True)
    att = plistlib.loads(subprocess.check_output([
        "hdiutil", "attach", "-readonly", "-nobrowse", "-owners", "on",
        "-mountpoint", str(mnt), "-plist", str(rt_bundle),
    ]))
    dev = att["system-entities"][0]["dev-entry"]
    try:
        pb = plistlib.loads((mnt / "mobile/Library/Preferences/com.apple.purplebuddy.plist").read_bytes())
        assert pb.get("SetupDone") is True
        dis = plistlib.loads((mnt / "db/com.apple.xpc.launchd/disabled.plist").read_bytes())
        assert dis.get("com.apple.watchdogd") is True
        bb = plistlib.loads((mnt / "mobile/Library/Preferences/com.apple.backboardd.plist").read_bytes())
        assert bb.get("CAEnableDeepFramebuffer") is False
        gp = plistlib.loads((mnt / "mobile/Library/Preferences/.GlobalPreferences.plist").read_bytes())
        assert gp.get("CAEnableDeepFramebuffer") is False and gp.get("ForceNoBuddy") is True
        for lp in ("ngpu/launchd/com.apple.mobileactivationd.plist", "ngpu/launchd/com.houji.vktest.plist"):
            st_lp = os.stat(mnt / lp)
            assert st_lp.st_uid == 0 and st_lp.st_gid == 0, f"Bad owner on {lp}: {st_lp.st_uid}:{st_lp.st_gid}"
        st = os.stat(mnt / "mobile/Library/Preferences/com.apple.purplebuddy.plist")
        assert st.st_uid == MOBILE and st.st_gid == MOBILE
        stvfs = os.statvfs(mnt)
        fs_bytes = stvfs.f_frsize * stvfs.f_blocks
        print(f"Round-trip mount PASSED! statvfs total={fs_bytes} B ({fs_bytes/1e9:.2f} GB / {fs_bytes/(1<<30):.2f} GiB)")
        assert abs(fs_bytes - expected_bytes) < (1 << 30), f"Unexpected mounted size {fs_bytes}"
    finally:
        subprocess.run(["hdiutil", "detach", dev], check=True)
    shutil.rmtree(rt_bundle)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--os-mount", type=pathlib.Path, required=True)
    ap.add_argument("--output", type=pathlib.Path, required=True)
    ap.add_argument("--size-gib", type=int, default=225)
    args = ap.parse_args()

    size_bytes = args.size_gib << 30
    size_mib = args.size_gib << 10
    out_dir = args.output.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    bundle = out_dir / f"owner-data-{args.size_gib}g.sparsebundle"
    if bundle.exists():
        shutil.rmtree(bundle)

    subprocess.run([
        "hdiutil", "create", "-size", f"{size_mib}m", "-layout", "NONE",
        "-fs", "APFS", "-volname", "OwnerData", "-type", "SPARSEBUNDLE", str(bundle),
    ], check=True)

    mnt = out_dir / "mnt"
    mnt.mkdir(exist_ok=True)
    att = plistlib.loads(subprocess.check_output([
        "hdiutil", "attach", "-nobrowse", "-owners", "on",
        "-mountpoint", str(mnt), "-plist", str(bundle),
    ]))
    dev = att["system-entities"][0]["dev-entry"]
    try:
        vols = [e for e in att["system-entities"] if e.get("mount-point") == str(mnt)]
        assert len(vols) == 1, f"Expected 1 mounted vol, got {vols}"
        dinfo = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", vols[0]["dev-entry"]]))
        volume_uuid = dinfo["VolumeUUID"]
        count, total = populate_owner_data(mnt, args.os_mount)
        subprocess.run(["sync"], check=True)
    finally:
        subprocess.run(["hdiutil", "detach", dev], check=True)

    fsck_sparsebundle(bundle, size_bytes)
    out_gz = out_dir / f"owner-data-{args.size_gib}g.hjsprs.gz"
    stats = export_hjsprs(bundle, out_gz, volume_uuid, size_bytes)
    roundtrip_verify(out_gz, out_dir, size_bytes)
    shutil.rmtree(bundle)

    report = {
        "volume_uuid": volume_uuid,
        "size_gib": args.size_gib,
        "bytes": size_bytes,
        "blocks_4k": size_bytes >> 12,
        "source_regular_files": count,
        "source_regular_bytes": total,
        "watchdog_only_disabled": list(WATCHDOG_ONLY),
        "roundtrip_fsck_apfs": "PASS",
        **stats,
    }
    (out_dir / "seed-225g.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
