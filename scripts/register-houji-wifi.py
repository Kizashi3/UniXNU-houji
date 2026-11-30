"""Register or remove the Wi-Fi controller in the IOKit configuration table."""
import argparse
from pathlib import Path


ANCHOR = 'const char * gIOKernelConfigTables =\n    "("\n'
PERSONALITY = """    "   {"
    "     'IOClass'         = IO80211Controller;"
    "     'IOProviderClass' = IOResources;"
    "     'IOResourceMatch' = IOBSD;"
    "     'IOMatchCategory' = IO80211Controller;"
    "   },"
"""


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
    (unregister if args.remove else register)(args.path)
