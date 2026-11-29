"""Register the Wi-Fi controller after the board's IOKit patches."""
from pathlib import Path
import sys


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


if __name__ == "__main__":
    register(Path(sys.argv[1]))
