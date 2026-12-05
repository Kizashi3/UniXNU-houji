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
import base64
import gzip
import sqlite3
import time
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

TCC_MEDIA_CLIENTS = (
    ("kTCCServiceMediaLibrary", "com.apple.Preferences"),
    ("kTCCServiceMediaLibrary", "com.apple.Music.MusicWidgets"),
    ("kTCCServiceMediaLibrary", "com.apple.Music"),
)

TCC_DDL_SQL = """
CREATE TABLE admin (key TEXT PRIMARY KEY NOT NULL, value INTEGER NOT NULL);
CREATE TABLE policies (    id        INTEGER    NOT NULL PRIMARY KEY,     bundle_id    TEXT    NOT NULL,     uuid        TEXT    NOT NULL,     display        TEXT    NOT NULL,     UNIQUE (bundle_id, uuid));
CREATE TABLE active_policy (    client        TEXT    NOT NULL,     client_type    INTEGER    NOT NULL,     policy_id    INTEGER NOT NULL,     PRIMARY KEY (client, client_type),     FOREIGN KEY (policy_id) REFERENCES policies(id) ON DELETE CASCADE ON UPDATE CASCADE);
CREATE TABLE access (    service        TEXT        NOT NULL,     client         TEXT        NOT NULL,     client_type    INTEGER     NOT NULL,     auth_value     INTEGER     NOT NULL,     auth_reason    INTEGER     NOT NULL,     auth_version   INTEGER     NOT NULL,     csreq          BLOB,     policy_id      INTEGER,     indirect_object_identifier_type    INTEGER,     indirect_object_identifier         TEXT NOT NULL DEFAULT 'UNUSED',     indirect_object_code_identity      BLOB,     flags          INTEGER,     last_modified  INTEGER     NOT NULL DEFAULT (CAST(strftime('%s','now') AS INTEGER)),     PRIMARY KEY (service, client, client_type, indirect_object_identifier),    FOREIGN KEY (policy_id) REFERENCES policies(id) ON DELETE CASCADE ON UPDATE CASCADE);
CREATE TABLE access_overrides (    service        TEXT    NOT NULL PRIMARY KEY);
CREATE TABLE expired (    service        TEXT        NOT NULL,     client         TEXT        NOT NULL,     client_type    INTEGER     NOT NULL,     csreq          BLOB,     last_modified  INTEGER     NOT NULL ,     expired_at     INTEGER     NOT NULL DEFAULT (CAST(strftime('%s','now') AS INTEGER)),     PRIMARY KEY (service, client, client_type));
CREATE INDEX active_policy_id ON active_policy(policy_id);
"""

MEDIA_LIBRARY_USER_VERSION = 2050080
MEDIA_LIBRARY_DDL_GZ_B64 = (
    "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"
    "nNpMBjv/B0D+5vpidgAA"
)


def seed_tcc_and_media(target: pathlib.Path):
    """Pre-seed clean 20H392 TCC.db and MediaLibrary.sqlitedb so Settings -> iPhone Storage
    and Music do not crash with MPMediaLibrary databasePath == nil on a fresh Data volume."""
    tcc_dir = target / "mobile/Library/TCC"
    tcc_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(tcc_dir, 0o700)
    os.chown(tcc_dir, MOBILE, MOBILE)
    tcc_db = tcc_dir / "TCC.db"
    if tcc_db.exists():
        tcc_db.unlink()
    con = sqlite3.connect(str(tcc_db))
    con.execute("PRAGMA page_size = 4096")
    con.execute("PRAGMA journal_mode = WAL")
    con.executescript(TCC_DDL_SQL)
    con.execute("INSERT INTO admin (key, value) VALUES ('version', 27)")
    now = int(time.time())
    for service, client in TCC_MEDIA_CLIENTS:
        con.execute(
            "INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,"
            "csreq,policy_id,indirect_object_identifier_type,indirect_object_identifier,"
            "indirect_object_code_identity,flags,last_modified) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (service, client, 0, 2, 4, 1, None, None, 0, "UNUSED", None, 0, now),
        )
    con.commit()
    con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    con.close()
    for suf in ("", "-wal", "-shm"):
        p = tcc_dir / ("TCC.db" + suf)
        if p.exists():
            os.chmod(p, 0o644)
            os.chown(p, MOBILE, MOBILE)

    media_root = target / "mobile/Media"
    itunes_ctrl = media_root / "iTunes_Control"
    itunes_dir = itunes_ctrl / "iTunes"
    itunes_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(media_root, 0o750)
    os.chown(media_root, MOBILE, MOBILE)
    for d in (itunes_ctrl, itunes_dir):
        os.chmod(d, 0o755)
        os.chown(d, MOBILE, MOBILE)
    media_db = itunes_dir / "MediaLibrary.sqlitedb"
    if media_db.exists():
        media_db.unlink()
    media_ddl = gzip.decompress(base64.b64decode(MEDIA_LIBRARY_DDL_GZ_B64)).decode("utf-8")
    con2 = sqlite3.connect(str(media_db))
    con2.execute("PRAGMA page_size = 4096")
    con2.execute("PRAGMA journal_mode = WAL")
    con2.executescript(media_ddl)
    con2.execute(f"PRAGMA user_version = {MEDIA_LIBRARY_USER_VERSION}")
    con2.commit()
    con2.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    con2.close()
    for suf in ("", "-wal", "-shm"):
        p = itunes_dir / ("MediaLibrary.sqlitedb" + suf)
        if p.exists():
            os.chmod(p, 0o644)
            os.chown(p, MOBILE, MOBILE)
    print(f"Pre-seeded TCC.db ({tcc_db.stat().st_size} B, {len(TCC_MEDIA_CLIENTS)} rows) + MediaLibrary.sqlitedb ({media_db.stat().st_size} B)")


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
    lockdown_dir = target / "root/Library/Lockdown"
    lockdown_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(lockdown_dir, 0o755)
    os.chown(lockdown_dir, 0, 0)
    ld_ark = lockdown_dir / "data_ark.plist"
    ld_ark.write_bytes(plistlib.dumps({
        "-UseRaptorCerts": True,
        "-HasSiDP": True,
        "-ProtocolVersion": "2",
        "-DarkProductVersion": "16.7.16",
        "-PairRecordProtectionClass": 4,
        "-DeviceName": "iPhone",
    }, fmt=plistlib.FMT_BINARY))
    os.chmod(ld_ark, 0o644)
    os.chown(ld_ark, 0, 0)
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
        os.chown(d, MOBILE, MOBILE)
    os.chmod(internal, 0o755)
    os.chown(internal, MOBILE, MOBILE)
    os.chmod(meta, 0o644)
    os.chown(meta, 0, 0)
    os.chmod(internal / "data_ark.plist", 0o600)
    os.chown(internal / "data_ark.plist", MOBILE, MOBILE)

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
    seed_tcc_and_media(target)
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
        st_ark = os.stat(mnt / "containers/Data/System/3F2A9C1E-5B7D-4A62-9E10-8C4D6B2F77A1")
        assert st_ark.st_uid == MOBILE and st_ark.st_gid == MOBILE, f"Bad ark owner: {st_ark.st_uid}:{st_ark.st_gid}"
        for lp in ("ngpu/launchd/com.apple.mobileactivationd.plist", "ngpu/launchd/com.houji.vktest.plist"):
            st_lp = os.stat(mnt / lp)
            assert st_lp.st_uid == 0 and st_lp.st_gid == 0, f"Bad owner on {lp}: {st_lp.st_uid}:{st_lp.st_gid}"
        st = os.stat(mnt / "mobile/Library/Preferences/com.apple.purplebuddy.plist")
        assert st.st_uid == MOBILE and st.st_gid == MOBILE
        tcc_mnt = mnt / "mobile/Library/TCC/TCC.db"
        media_mnt = mnt / "mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb"
        for dbp in (tcc_mnt, media_mnt):
            st_db = os.stat(dbp)
            assert st_db.st_uid == MOBILE and st_db.st_gid == MOBILE, f"Bad owner on {dbp}: {st_db.st_uid}:{st_db.st_gid}"
        tcc_tmp = work_dir / "rt-TCC.db"
        media_tmp = work_dir / "rt-MediaLibrary.sqlitedb"
        shutil.copy2(tcc_mnt, tcc_tmp)
        shutil.copy2(media_mnt, media_tmp)
        c1 = sqlite3.connect(str(tcc_tmp))
        assert c1.execute("PRAGMA integrity_check").fetchone()[0] == "ok"
        assert c1.execute("SELECT value FROM admin WHERE key='version'").fetchone()[0] == 27
        for svc, cli in TCC_MEDIA_CLIENTS:
            r = c1.execute("SELECT auth_value FROM access WHERE service=? AND client=? AND client_type=0", (svc, cli)).fetchone()
            assert r == (2,), f"Bad TCC row for {svc}/{cli}: {r}"
        c1.close()
        c2 = sqlite3.connect(str(media_tmp))
        assert c2.execute("PRAGMA integrity_check").fetchone()[0] == "ok"
        assert c2.execute("PRAGMA user_version").fetchone()[0] == MEDIA_LIBRARY_USER_VERSION
        c2.close()
        tcc_tmp.unlink()
        media_tmp.unlink()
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
