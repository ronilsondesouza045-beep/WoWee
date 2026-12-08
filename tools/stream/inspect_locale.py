#!/usr/bin/env python3
"""Where the interface, fonts and DBCs actually live in this client."""
import os

import mpyq

BASE = r"C:\Users\ronis\Downloads\WoW Brasil\Data\enUS"
NAMES = [
    "base-enUS.MPQ", "locale-enUS.MPQ", "exp-enUS.MPQ",
    "expansion-locale-enUS.MPQ", "lichking-locale-enUS.MPQ",
    "patch-enUS.MPQ", "patch-enUS-2.MPQ", "patch-enUS-3.MPQ",
    "backup-enUS.MPQ",
]


def main() -> int:
    for name in NAMES:
        path = os.path.join(BASE, name)
        if not os.path.exists(path):
            continue
        try:
            archive = mpyq.MPQArchive(path)
        except Exception as error:  # noqa: BLE001
            print(f"{name}: ERROR {type(error).__name__}: {error}")
            continue
        files = [f.decode("latin-1") for f in (archive.files or [])]
        frame = sum(1 for f in files if f.lower().startswith("interface\\framexml"))
        fonts = sum(1 for f in files if f.lower().startswith("fonts\\"))
        dbc = sum(1 for f in files if f.lower().startswith("dbfilesclient\\"))
        glues = sum(1 for f in files if f.lower().startswith("interface\\glues"))
        print(f"{name}: {len(files)} files  FrameXML:{frame} Fonts:{fonts} DBC:{dbc} Glue:{glues}")
        for f in files[:2]:
            print(f"    {f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
