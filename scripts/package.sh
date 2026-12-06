#!/usr/bin/env bash
# Xiaomi 14 (houji / SM8650) device packaging script.
# Implements the UniXNU packaging contract (deps, preflight, patches, build, pack, verify)
# driven by board.toml ([package], [firmware], [payload], [bootimg]).
# usage: scripts/package.sh [--os 16|ios-16.7.16-20H392] [--no-deps] [--check] [--uefi DIR] [options]
set -euo pipefail
DEVICE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
exec python3 "$DEVICE/scripts/houji-release.py" -D "$DEVICE" "$@"
