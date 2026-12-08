#!/usr/bin/env python3
"""Why a handful of MPQ entries refuse to come out with mpyq."""
import sys
from pathlib import Path

import mpyq

sys.path.insert(0, str(Path(__file__).parent))
import extract_mpq  # noqa: E402

TARGET = sys.argv[1] if len(sys.argv) > 1 else "Character\\BloodElf\\Female\\BLOODELFFEMALEFACELOWER02_02.BLP"
CLIENT = Path(r"C:\Users\ronis\Downloads\WoW Brasil")


def main() -> int:
    want = TARGET.lower()
    for index, relative in enumerate(extract_mpq.WOTLK_SEQUENCE):
        path = extract_mpq.find_case_insensitive(CLIENT / "Data", relative)
        if path is None:
            continue
        archive = mpyq.MPQArchive(str(path))
        names = [n.decode("latin-1") for n in (archive.files or [])]
        for name in names:
            if name.replace("/", "\\").lower() == want:
                print("found in", relative, "as", name)
                try:
                    data = archive.read_file(name)
                    print("read:", None if data is None else len(data))
                except Exception as error:  # noqa: BLE001
                    print("read failed:", type(error).__name__, error)
                # Try the exact bytes before and after a case fold.
                raw = name.encode("latin-1")
                for attempt in (raw, raw.lower(), raw.upper()):
                    try:
                        data = archive.read_file(attempt)
                        print("bytes", attempt[:24], "->", None if data is None else len(data))
                    except Exception as error:  # noqa: BLE001
                        print("bytes", attempt[:24], "failed", type(error).__name__, error)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
