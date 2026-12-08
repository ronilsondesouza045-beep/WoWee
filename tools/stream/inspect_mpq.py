#!/usr/bin/env python3
"""Quick look at the MPQ archives a 3.3.5 client ships.

Prints the listfile size of each archive and a few entries, so the extractor
can be pointed at the right files without opening a GUI.
"""
import os
import sys

import mpyq

BASE = r"C:\Users\ronis\Downloads\WoW Brasil\Data"
NAMES = [
    "common.MPQ", "common-2.MPQ", "expansion.MPQ", "lichking.MPQ",
    "patch.MPQ", "patch-2.MPQ", "patch-3.MPQ",
]


def main() -> int:
    for name in NAMES:
        path = os.path.join(BASE, name)
        if not os.path.exists(path):
            print(f"{name}: missing")
            continue
        try:
            archive = mpyq.MPQArchive(path)
        except Exception as error:  # noqa: BLE001 - a broken archive is data here
            print(f"{name}: ERROR {type(error).__name__}: {error}")
            continue
        files = [f.decode("latin-1") for f in (archive.files or [])]
        print(f"{name}: {len(files)} files, format {archive.header.get('format_version')}")
        for sample in files[:4]:
            print(f"    {sample}")
        # Interface coverage is what the thin client cares about first.
        frame = sum(1 for f in files if f.lower().startswith("interface\\framexml"))
        fonts = sum(1 for f in files if f.lower().startswith("fonts\\"))
        dbc = sum(1 for f in files if f.lower().startswith("dbfilesclient\\"))
        print(f"    FrameXML: {frame}  Fonts: {fonts}  DBC: {dbc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
