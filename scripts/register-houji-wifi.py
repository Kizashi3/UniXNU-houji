"""Register or remove the Wi-Fi controller in the IOKit configuration table."""
import argparse
import json
from pathlib import Path


ANCHOR = 'const char * gIOKernelConfigTables =\n    "("\n'
PERSONALITY = """    "   {"
    "     'IOClass'         = IO80211Controller;"
    "     'IOProviderClass' = IOResources;"
    "     'IOResourceMatch' = IOBSD;"
    "     'IOMatchCategory' = IO80211Controller;"
    "   },"
"""


CONFIG_PATH = Path(__file__).with_name("houji-wifi-config.json")


def ensure_configs(path):
    root = path.parents[1]
    configs = json.loads(CONFIG_PATH.read_text())
    for relative, entry in configs.items():
        target = root / relative
        if not target.is_file():
            raise FileNotFoundError(target)
        text = target.read_text()
        if entry["marker"] in text:
            continue
        if not text.endswith("\n"):
            text += "\n"
        text += "\n" + entry["marker"] + "\n" + "\n".join(entry["lines"]) + "\n"
        target.write_text(text, newline="\n")


def register(path):
    text = path.read_text()
    if text.count(ANCHOR) != 1:
        raise ValueError("Unexpected XNU IOKit configuration table")
    if text.count(PERSONALITY) == 1:
        return
    if "IO80211Controller" in text:
        raise ValueError("Conflicting IO80211Controller registration")
    path.write_text(text.replace(ANCHOR, ANCHOR + PERSONALITY, 1), newline="\n")


def unregister(path):
    text = path.read_text()
    count = text.count(PERSONALITY)
    if count == 0:
        return
    if count != 1:
        raise ValueError("Duplicated IO80211Controller registration")
    path.write_text(text.replace(PERSONALITY, "", 1), newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--remove", action="store_true")
    parser.add_argument("path", type=Path)
    args = parser.parse_args()
    ensure_configs(args.path)
    (unregister if args.remove else register)(args.path)
