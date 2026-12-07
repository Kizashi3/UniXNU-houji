#!/usr/bin/env bash
# Build houji on-device sapd (iOS 16.7 arm64 + Unicorn 2.1.4 + ipatool v2.7.0)
# and libhouji-mescal.dylib on macOS with Xcode.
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

echo "[3/6] Cross-compiling libunicorn.a for arm64-apple-ios16.7 (x86 target)"
cat > "$WORK/ios-clang" <<WRAP
#!/bin/sh
exec xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=16.7 -isysroot "$SDK" -Qunused-arguments "\$@"
WRAP
cat > "$WORK/ios-clang++" <<WRAP
#!/bin/sh
exec xcrun --sdk iphoneos clang++ -arch arm64 -miphoneos-version-min=16.7 -isysroot "$SDK" -Qunused-arguments "\$@"
WRAP
chmod +x "$WORK/ios-clang" "$WORK/ios-clang++"

cmake -S "$WORK/unicorn-2.1.4" -B "$WORK/build-unicorn-ios" -G Ninja \
  -DCMAKE_SYSTEM_NAME=Darwin \
  -DCMAKE_SYSTEM_PROCESSOR=arm64 \
  -DCMAKE_OSX_SYSROOT="$SDK" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.7 \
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

echo "[4/6] Cross-compiling sapd-ios (GOOS=ios GOARCH=arm64) and libhouji-mescal.dylib"
(
  cd "$WORK/ipatool"
  CGO_ENABLED=1 GOOS=ios GOARCH=arm64 CC="$WORK/ios-clang" \
    CGO_LDFLAGS="-Wl,-force_load,$WORK/build-unicorn-ios/libunicorn.a -Wl,-export_dynamic -framework CoreFoundation -framework IOKit -framework Security" \
    go build -trimpath -ldflags='-s -w' -o "$OUT_DIR/sapd-ios" ./cmd/sapd
)

"$WORK/ios-clang" -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib \
  -install_name /private/var/ngpu/addons-m2v/sapd/libhouji-mescal.dylib \
  -framework Foundation -lobjc \
  -o "$OUT_DIR/libhouji-mescal.dylib" \
  "$SRC_DIR/inject_mescal.m"

echo "[5/6] Signing binaries and auditing Mach-O / exported Unicorn symbols / CDHashes"
codesign --force --sign - --entitlements "$SRC_DIR/sapd-ent.plist" --identifier com.houji.sapd "$OUT_DIR/sapd-ios"
codesign --force --sign - --identifier com.houji.mescal "$OUT_DIR/libhouji-mescal.dylib"

nm -gU "$OUT_DIR/sapd-ios" | grep -q '_uc_version$'
nm -gU "$OUT_DIR/sapd-ios" | grep -q '_uc_open$'
# Verify ARC ownership in _new_fp_initType: must return +1 directly (no objc_autoreleaseReturnValue)
python3 - "$OUT_DIR/libhouji-mescal.dylib" <<'ARC_PY'
import subprocess, sys
out = subprocess.check_output(["otool", "-tV", sys.argv[1]], text=True)
lines = out.splitlines()
in_fn = False
body = []
for l in lines:
    if l.startswith("_new_fp_initType:"):
        in_fn = True
        continue
    if in_fn:
        if l and not l[0].isspace() and l.endswith(":"):
            break
        body.append(l)
if not body:
    raise SystemExit("FAIL: _new_fp_initType not found in otool -tV")
joined = "\n".join(body)
if "objc_autoreleaseReturnValue" in joined or "objc_retainAutoreleasedReturnValue" in joined:
    print(joined)
    raise SystemExit("FAIL: _new_fp_initType has ARC ownership mismatch (autorelease/retainAutoreleased)")
print(f"  [OK] _new_fp_initType ARC audit passed ({len(body)} insns, zero autoreleaseReturnValue)")
ARC_PY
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
            blob = sb[boff:boff + blen]
            if hash_type == 2:  # SHA-256
                cd_candidates.append((btype, hashlib.sha256(blob).digest()[:20].hex()))
            elif hash_type == 1:
                cd_candidates.append((btype, hashlib.sha1(blob).digest()[:20].hex()))
    if not cd_candidates:
        raise SystemExit(f"{path}: no CodeDirectory found")
    # Prefer slot 0 (primary CodeDirectory)
    cd_candidates.sort(key=lambda x: x[0])
    cdhash = cd_candidates[0][1]
    # Cross-check against codesign -dvvv
    cs_out = subprocess.check_output(["codesign", "-dvvv", str(path)], stderr=subprocess.STDOUT, text=True)
    m = re.search(r"CDHash=([0-9a-fA-F]{40})", cs_out)
    if not m or m.group(1).lower() != cdhash:
        raise SystemExit(f"{path}: CDHash mismatch parsed={cdhash} codesign={m.group(1) if m else None}")
    return cdhash

exes = []
for name in ("sapd-ios", "libhouji-mescal.dylib"):
    p = out_dir / name
    ot = subprocess.check_output(["otool", "-l", str(p)], text=True)
    m = re.search(r"cmd LC_BUILD_VERSION.*?platform (\d+).*?minos ([0-9.]+)", ot, re.S)
    if not m or m.group(1) != "2" or not m.group(2).startswith("16."):
        raise SystemExit(f"{name}: unexpected LC_BUILD_VERSION: {m.groups() if m else None}")
    cdh = extract_cdhash(p)
    sha = hashlib.sha256(p.read_bytes()).hexdigest()
    sz = p.stat().st_size
    print(f"  [OK] {name}: {sz} B platform=2 minos={m.group(2)} cdhash={cdh} sha256={sha}")
    exes.append({"name": name, "cdhash": cdh, "bytes": sz, "sha256": sha})

meta = {
    "target": "arm64-apple-ios16.7",
    "ipatool_version": "v2.7.0",
    "unicorn_version": "2.1.4",
    "executables": exes,
}
(out_dir / "sapd-cdhashes.json").write_text(json.dumps(meta, indent=2) + "\n")
PY

if [ "$SELF_TEST" = "1" ]; then
  echo "[6/6] Running host macOS live fpinit handshake + /sign self-test"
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
