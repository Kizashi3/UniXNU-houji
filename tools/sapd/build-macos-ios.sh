#!/usr/bin/env bash
# Build houji on-device sapd (iOS 18.6.2 / 22G100 arm64 + Unicorn 2.1.4 + ipatool v2.7.0)
# and libhouji-mescal.dylib (arm64e-apple-ios18.0) on macOS with Xcode 16.4.
# All Mach-Os are signed with --pagesize 4096 for the native 4K userland ABI.
# Zero Apple proprietary binaries are packaged in the output directory: sapd fetches
# and caches the OS X 10.9 SAP assets on-device into /private/var/ngpu/sapd-home.
set -euo pipefail

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
OUT_DIR=${1:?usage: build-macos-ios.sh OUTPUT-DIRECTORY [--self-test]}
SELF_TEST=0
if [ "${2:-}" = "--self-test" ]; then
  SELF_TEST=1
fi

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
test -d "$SDK/System/Library/Frameworks"

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
OUT_DIR=$(cd "$OUT_DIR" && pwd)

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

MODULE="github.com/majd/ipatool/v2@v2.7.0"
echo "[1/6] Fetching pinned $MODULE"
go mod download "$MODULE"
GOMODCACHE=$(go env GOMODCACHE)
cp -R "$GOMODCACHE/$MODULE" "$WORK/ipatool"
chmod -R u+w "$WORK/ipatool"
mkdir -p "$WORK/ipatool/cmd/sapd"
cp "$SRC_DIR/main.go" "$WORK/ipatool/cmd/sapd/main.go"

echo "[2/6] Fetching and verifying Unicorn 2.1.4"
UNICORN_ARCHIVE="${UNICORN_TARBALL:-$WORK/unicorn-2.1.4.tar.gz}"
if [ -z "${UNICORN_TARBALL:-}" ]; then
  curl -fsSL --retry 4 https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz -o "$UNICORN_ARCHIVE"
fi
echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  $UNICORN_ARCHIVE" | shasum -a 256 -c -
tar -xzf "$UNICORN_ARCHIVE" -C "$WORK"
patch -d "$WORK/unicorn-2.1.4" -p1 < "$WORK/ipatool/tools/patches/unicorn-ios.patch"

echo "[3/6] Cross-compiling libunicorn.a for arm64-apple-ios18.0 (x86 target)"
cat > "$WORK/ios-clang" <<WRAP
#!/bin/sh
exec xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=18.0 -isysroot "$SDK" -Qunused-arguments "\$@"
WRAP
cat > "$WORK/ios-clang++" <<WRAP
#!/bin/sh
exec xcrun --sdk iphoneos clang++ -arch arm64 -miphoneos-version-min=18.0 -isysroot "$SDK" -Qunused-arguments "\$@"
WRAP
cat > "$WORK/ios-arm64e-clang" <<WRAP
#!/bin/sh
exec xcrun --sdk iphoneos clang -target arm64e-apple-ios18.0 -isysroot "$SDK" -Qunused-arguments "\$@"
WRAP
chmod +x "$WORK/ios-clang" "$WORK/ios-clang++" "$WORK/ios-arm64e-clang"

cmake -S "$WORK/unicorn-2.1.4" -B "$WORK/build-unicorn-ios" -G Ninja \
  -DCMAKE_SYSTEM_NAME=Darwin \
  -DCMAKE_SYSTEM_PROCESSOR=arm64 \
  -DCMAKE_OSX_SYSROOT="$SDK" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=18.0 \
  -DCMAKE_C_COMPILER="$WORK/ios-clang" \
  -DCMAKE_CXX_COMPILER="$WORK/ios-clang++" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF \
  -DUNICORN_ARCH=x86 \
  -DUNICORN_BUILD_TESTS=OFF \
  -DUNICORN_INSTALL=OFF
cmake --build "$WORK/build-unicorn-ios" --parallel "${JOBS:-$(sysctl -n hw.ncpu)}"
test -f "$WORK/build-unicorn-ios/libunicorn.a"
ls -lh "$WORK/build-unicorn-ios/libunicorn.a"

echo "[4/6] Cross-compiling sapd-ios (arm64) and libhouji-mescal.dylib (arm64e)"
(
  cd "$WORK/ipatool"
  CGO_ENABLED=1 GOOS=ios GOARCH=arm64 CC="$WORK/ios-clang" \
    CGO_LDFLAGS="-Wl,-force_load,$WORK/build-unicorn-ios/libunicorn.a -Wl,-export_dynamic -framework CoreFoundation -framework IOKit -framework Security" \
    go build -trimpath -ldflags='-s -w' -o "$OUT_DIR/sapd-ios" ./cmd/sapd
)

"$WORK/ios-arm64e-clang" -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib \
  -install_name /System/Library/Extensions/libhouji-mescal.dylib \
  -framework Foundation -lobjc \
  -o "$OUT_DIR/libhouji-mescal.dylib" \
  "$SRC_DIR/inject_mescal.m"

echo "[5/6] Signing with --pagesize 4096 and auditing Mach-O / ARC / CDHashes"
codesign --force --sign - --pagesize 4096 --entitlements "$SRC_DIR/sapd-ent.plist" --identifier com.houji.sapd "$OUT_DIR/sapd-ios"
codesign --force --sign - --pagesize 4096 --identifier com.houji.mescal "$OUT_DIR/libhouji-mescal.dylib"

codesign --verify --strict "$OUT_DIR/sapd-ios"
codesign --verify --strict "$OUT_DIR/libhouji-mescal.dylib"

nm -gU "$OUT_DIR/sapd-ios" | grep -q '_uc_version$'
nm -gU "$OUT_DIR/sapd-ios" | grep -q '_uc_open$'

# Verify ARC ownership in init-family hooks: must return +1 directly (no objc_autoreleaseReturnValue)
python3 - "$OUT_DIR/libhouji-mescal.dylib" <<'ARC_PY'
import subprocess, sys
out = subprocess.check_output(["otool", "-tV", sys.argv[1]], text=True)
lines = out.splitlines()
for fn in ("_new_fp_initLogKey", "_new_fp_initType"):
    in_fn = False
    body = []
    for l in lines:
        if l.startswith(fn + ":"):
            in_fn = True
            continue
        if in_fn:
            if l and not l[0].isspace() and l.endswith(":"):
                break
            body.append(l)
    if not body:
        raise SystemExit(f"FAIL: {fn} not found in otool -tV")
    joined = "\n".join(body)
    if "objc_autoreleaseReturnValue" in joined or "objc_retainAutoreleasedReturnValue" in joined:
        print(joined)
        raise SystemExit(f"FAIL: {fn} has ARC ownership mismatch (autorelease/retainAutoreleased)")
    print(f"  [OK] {fn} ARC audit passed ({len(body)} insns, zero autoreleaseReturnValue)")
ARC_PY

otool -h "$OUT_DIR/sapd-ios"
otool -h "$OUT_DIR/libhouji-mescal.dylib"
otool -l "$OUT_DIR/sapd-ios" | grep -A 6 LC_BUILD_VERSION | head -n 10
otool -l "$OUT_DIR/libhouji-mescal.dylib" | grep -A 6 LC_BUILD_VERSION | head -n 10

python3 - "$OUT_DIR" <<'PY'
import hashlib, json, re, struct, subprocess, sys
from pathlib import Path

out_dir = Path(sys.argv[1])

def extract_cdhash(path: Path) -> str:
    data = path.read_bytes()
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        raise SystemExit(f"{path}: expected 64-bit Mach-O, got {magic:#x}")
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off = 32
    cs_off = cs_sz = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", data, off)
        if cmd == 0x1D:  # LC_CODE_SIGNATURE
            cs_off, cs_sz = struct.unpack_from("<II", data, off + 8)
            break
        off += sz
    if not cs_off or not cs_sz:
        raise SystemExit(f"{path}: missing LC_CODE_SIGNATURE")
    sb = data[cs_off:cs_off + cs_sz]
    sb_magic, _, sb_cnt = struct.unpack_from(">III", sb, 0)
    if sb_magic != 0xFADE0CC0:
        raise SystemExit(f"{path}: bad SuperBlob magic {sb_magic:#x}")
    cd_candidates = []
    for i in range(sb_cnt):
        btype, boff = struct.unpack_from(">II", sb, 12 + i * 8)
        bmagic, blen = struct.unpack_from(">II", sb, boff)
        if bmagic == 0xFADE0C02:  # CodeDirectory
            hash_type = sb[boff + 37]
            page_shift = sb[boff + 39]
            if page_shift != 12:
                raise SystemExit(f"{path}: expected CodeDirectory pageSize shift 12 (4096 B), got {page_shift}")
            blob = sb[boff:boff + blen]
            if hash_type == 2:  # SHA-256
                cd_candidates.append((btype, hashlib.sha256(blob).digest()[:20].hex()))
            elif hash_type == 1:
                cd_candidates.append((btype, hashlib.sha1(blob).digest()[:20].hex()))
    if not cd_candidates:
        raise SystemExit(f"{path}: no CodeDirectory found")
    cd_candidates.sort(key=lambda x: x[0])
    cdhash = cd_candidates[0][1]

    cs_out = subprocess.check_output(["codesign", "--display", "--verbose=4", str(path)], stderr=subprocess.STDOUT, text=True)
    if not re.search(r"^Page size=4096$", cs_out, re.M):
        raise SystemExit(f"{path}: expected Page size=4096:\n{cs_out}")
    m = re.search(r"CDHash=([0-9a-fA-F]{40})", cs_out)
    if not m or m.group(1).lower() != cdhash:
        raise SystemExit(f"{path}: CDHash mismatch parsed={cdhash} codesign={m.group(1) if m else None}")
    return cdhash

exes = []
expected = (
    ("sapd-ios", "arm64", "usr-libexec/sapd-ios"),
    ("libhouji-mescal.dylib", "arm64e", "addons/libhouji-mescal.dylib"),
)
for name, arch, addon_path in expected:
    p = out_dir / name
    raw_hdr = p.read_bytes()[:16]
    m_magic, cputype, cpusub = struct.unpack_from("<III", raw_hdr, 0)
    if m_magic != 0xFEEDFACF or cputype != 0x0100000C:
        raise SystemExit(f"{name}: expected arm64 Mach-O, got magic={m_magic:#x} cputype={cputype:#x}")
    subtype = cpusub & 0xFFFFFF
    want_sub = 2 if arch == "arm64e" else 0
    if subtype != want_sub:
        raise SystemExit(f"{name}: expected cpusubtype {want_sub} ({arch}), got {subtype}")
    ot = subprocess.check_output(["otool", "-l", str(p)], text=True)
    m = re.search(r"cmd LC_BUILD_VERSION.*?platform (\d+).*?minos ([0-9.]+)", ot, re.S)
    if not m or m.group(1) != "2" or not m.group(2).startswith("18."):
        raise SystemExit(f"{name}: unexpected LC_BUILD_VERSION: {m.groups() if m else None}")
    cdh = extract_cdhash(p)
    sha = hashlib.sha256(p.read_bytes()).hexdigest()
    sz = p.stat().st_size
    print(f"  [OK] {name}: {sz} B arch={arch} platform=2 minos={m.group(2)} page=4096 cdhash={cdh} sha256={sha}")
    exes.append({"name": name, "arch": arch, "addon_path": addon_path, "cdhash": cdh, "bytes": sz, "sha256": sha})

meta = {
    "os_build": "22G100",
    "ios_target": "ios18.0",
    "ipatool_version": "v2.7.0",
    "unicorn_version": "2.1.4",
    "executables": exes,
}
(out_dir / "sapd-cdhashes.json").write_text(json.dumps(meta, indent=2) + "\n")
PY

if [ "$SELF_TEST" = "1" ]; then
  echo "[6/6] Running detached launchd-cache sig test + live host fpinit /sign self-test"
  python3 "$SRC_DIR/merge_launchd_cache.py" --self-test

  HOST_HOME="$WORK/host-sapd-home"
  mkdir -p "$HOST_HOME"
  (
    cd "$WORK/ipatool"
    go build -o "$WORK/sapd-host" ./cmd/sapd
  )
  SAPD_HOME="$HOST_HOME" SAPD_ADDR="127.0.0.1:18099" "$WORK/sapd-host" >"$WORK/host-sapd.log" 2>&1 &
  HOST_PID=$!
  trap 'kill "$HOST_PID" 2>/dev/null || true; rm -rf "$WORK"' EXIT

  READY=0
  for _ in $(seq 1 90); do
    if curl -fsS http://127.0.0.1:18099/health 2>/dev/null | grep -q '"ready":true'; then
      READY=1
      break
    fi
    sleep 1
  done
  cat "$WORK/host-sapd.log"
  if [ "$READY" != "1" ]; then
    echo "FAIL: sapd-host did not become ready within 90s" >&2
    exit 1
  fi
  SIG_LEN=$(printf 'houji-sapd-ci-self-test-payload-47-bytes-012345' | \
    curl -fsS -X POST --data-binary @- -H 'Content-Type: application/octet-stream' \
      http://127.0.0.1:18099/sign | wc -c | tr -d ' ')
  echo "  [OK] Live host /sign returned $SIG_LEN bytes"
  test "$SIG_LEN" -ge 100
  kill "$HOST_PID" 2>/dev/null || true
  wait "$HOST_PID" 2>/dev/null || true
else
  echo "[6/6] Host self-test skipped (pass --self-test to run)"
fi

ls -lh "$OUT_DIR"
