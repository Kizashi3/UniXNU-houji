#!/usr/bin/env python3
"""UniXNU scripts/ entrypoint for building HoujiAudio.driver (CoreAudio HAL)."""
import os
import subprocess
import sys
from pathlib import Path


def resolve_device_dir() -> Path:
    env_dev = os.environ.get("UNIXNU_DEVICE")
    if env_dev and Path(env_dev).is_dir():
        return Path(env_dev).resolve()
    here = Path(__file__).resolve().parents[1]
    if (here / "tools/audio/build-houji-audio-hal.py").is_file():
        return here
    raise SystemExit("Cannot locate tools/audio/build-houji-audio-hal.py; set UNIXNU_DEVICE")


def main() -> None:
    device = resolve_device_dir()
    target = device / "tools/audio/build-houji-audio-hal.py"
    sys.exit(subprocess.call([sys.executable, str(target), *sys.argv[1:]]))


if __name__ == "__main__":
    main()
