#!/usr/bin/env python3
"""Extract a 3.3.5 client's MPQs into the loose tree WoWee reads.

This mirrors tools/asset_extract (the C++ extractor) without needing a C++
toolchain: the same archive priority, the same lowercase paths, the same
manifest.json shape. It is the first half of the thin client: the server hosts
what this writes, and the phone asks for one file at a time.

    python extract_mpq.py --client "C:/.../WoW Brasil" --out D:/wowee-data \
        --profile login

Profiles and matching live in tools/android/data_profiles.json, so a tree this
writes is the same subset make_minimal_data.py would have made from a desktop
extraction. --profile full keeps everything.
"""
from __future__ import annotations

import argparse
import json
import multiprocessing
import os
import re
import shutil
import sys
import time
import zlib
from pathlib import Path

import mpyq

HERE = Path(__file__).resolve().parent
PROFILES = HERE.parent / "android" / "data_profiles.json"

# The order tools/asset_extract uses for WotLK: base archives, locale archives,
# then patch + locale patch per tier. Later archives win, exactly as they do in
# the client, so patch-enUS-3 answers last and therefore first.
WOTLK_SEQUENCE = [
    "common.mpq",
    "common-2.mpq",
    "expansion.mpq",
    "lichking.mpq",
    "enus/backup-enus.mpq",
    "enus/base-enus.mpq",
    "enus/locale-enus.mpq",
    "enus/speech-enus.mpq",
    "enus/expansion-locale-enus.mpq",
    "enus/expansion-speech-enus.mpq",
    "enus/lichking-locale-enus.mpq",
    "enus/lichking-speech-enus.mpq",
    "patch.mpq",
    "enus/patch-enus.mpq",
    "patch-2.mpq",
    "enus/patch-enus-2.mpq",
    "patch-3.mpq",
    "enus/patch-enus-3.mpq",
]

ENTRY_PATH = re.compile(r'"p":\s*"([^"]*)"')


def human(size: float) -> str:
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if size < 1024 or unit == "TB":
            return "%.1f %s" % (size, unit)
        size /= 1024.0
    return "%.1f TB" % size


def find_case_insensitive(root: Path, relative: str) -> Path | None:
    """Resolve enUS/... on a case-insensitive filesystem or a differently-cased one."""
    direct = root / relative
    if direct.is_file():
        return direct
    current = root
    for part in Path(relative).parts:
        if not current.is_dir():
            return None
        match = None
        wanted = part.lower()
        for child in current.iterdir():
            if child.name.lower() == wanted:
                match = child
                break
        if match is None:
            return None
        current = match
    return current if current.is_file() else None


def compile_pattern(pattern: str) -> re.Pattern:
    out = []
    index = 0
    while index < len(pattern):
        char = pattern[index]
        if char == "*":
            if pattern[index:index + 2] == "**":
                out.append(".*")
                index += 2
                continue
            out.append("[^/]*")
        elif char == "?":
            out.append("[^/]")
        else:
            out.append(re.escape(char))
        index += 1
    return re.compile("^" + "".join(out) + "$")


def load_profile(name: str) -> dict:
    with open(PROFILES, encoding="utf-8") as handle:
        return json.load(handle)["profiles"][name]


def build_filter(profile: dict, maps: list[str] | None,
                 extra_include: list[str] | None = None,
                 extra_exclude: list[str] | None = None):
    include = [compile_pattern(p) for p in profile.get("include", [])]
    exclude = [compile_pattern(p) for p in profile.get("exclude", [])]
    include.extend(compile_pattern(p) for p in (extra_include or []))
    exclude.extend(compile_pattern(p) for p in (extra_exclude or []))
    wanted_maps = None
    if maps and not any(m.strip().lower() == "all" for m in maps):
        wanted_maps = [compile_pattern("terrain/maps/%s/**" % m.strip().lower())
                       for m in maps if m.strip()]

    def keep(path: str) -> bool:
        if not any(p.match(path) for p in include):
            return False
        if any(p.match(path) for p in exclude):
            return False
        if wanted_maps is not None and path.startswith("terrain/maps/"):
            return any(p.match(path) for p in wanted_maps)
        return True

    return keep


def scan_archives(client: Path, wanted: callable, limit: int | None) -> dict[str, list[tuple[int, str]]]:
    """Map normalized path -> [(archive index, name in that archive)], newest first.

    Later archives overwrite earlier ones, which is the client's priority rule.
    A path can still need more than one candidate: 3.3.5's patch archives list
    files they only mark as deleted, SFileOpenFileEx fails on those, and the
    client falls back to the archive below. The C++ extractor walks that list
    per file, so this records it rather than only the top entry.
    """
    chosen: dict[str, list[tuple[int, str]]] = {}
    for index, relative in enumerate(WOTLK_SEQUENCE):
        path = find_case_insensitive(client / "Data", relative)
        if path is None:
            continue
        try:
            archive = mpyq.MPQArchive(str(path))
        except Exception as error:  # noqa: BLE001 - report and continue with the rest
            print("  ! cannot open %s: %s: %s" % (path, type(error).__name__, error))
            continue
        names = [n.decode("latin-1") for n in (archive.files or [])]
        kept = 0
        for name in names:
            if name.startswith("("):
                continue
            normalized = name.replace("/", "\\").lower()
            mapped = name.replace("\\", "/").lower()
            if not wanted(mapped):
                continue
            chosen.setdefault(normalized, []).append((index, name))
            kept += 1
            if limit is not None and len(chosen) >= limit:
                return {key: list(reversed(value)) for key, value in chosen.items()}
        print("  %-34s %7d listed, %7d candidates" % (relative, len(names), kept))
    print("  %d candidate paths" % len(chosen))
    return {key: list(reversed(value)) for key, value in chosen.items()}


# One archive handle set per process. mpyq's MPQArchive owns a single open file
# and seeks it for every read, so two threads sharing one interleave their
# offsets; two processes cannot. That is also why this is a process pool and
# not a thread pool - the GIL made 12 threads slower than one.
_WORKER: dict = {"client": None, "out": None, "archives": None}


def _worker_init(client: str, out: str) -> None:
    _WORKER["client"] = Path(client)
    _WORKER["out"] = Path(out)
    _WORKER["archives"] = None


def _worker_handles() -> dict:
    archives = _WORKER["archives"]
    if archives is None:
        archives = {}
        for index, relative in enumerate(WOTLK_SEQUENCE):
            path = find_case_insensitive(_WORKER["client"] / "Data", relative)
            if path is None:
                continue
            try:
                archives[index] = mpyq.MPQArchive(str(path))
            except Exception:  # noqa: BLE001 - the scan already reported it
                pass
        _WORKER["archives"] = archives
    return archives


def _worker_extract(item: tuple) -> tuple:
    """Hash lookups in mpyq are case-insensitive, but read_file still needs a
    name that exists in that archive's own listfile; the one recorded during
    the scan is exactly that.

    The candidates arrive newest archive first. An entry a patch only marks as
    deleted reads as None, which is the client's cue to fall through to the
    archive below - so a None here is not a missing file, it is the next try."""
    key, candidates = item
    try:
        archives = _worker_handles()
        name = candidates[0][1] if candidates else key
        data = None
        for index, candidate in candidates:
            name = candidate
            archive = archives.get(index)
            if archive is None:
                continue
            try:
                data = archive.read_file(name)
            except Exception:  # noqa: BLE001 - a damaged entry is one missing file
                data = None
            if data:
                break
        if not data:
            return ("fail", key, name)
        mapped = name.replace("\\", "/").lower()
        target = _WORKER["out"] / mapped
        target.parent.mkdir(parents=True, exist_ok=True)
        with open(target, "wb") as handle:
            handle.write(data)
        return ("ok", key, mapped, len(data), zlib.crc32(data) & 0xFFFFFFFF)
    except OSError as error:
        return ("oserror", key, "%s: %s" % (key, error))
    except Exception as error:  # noqa: BLE001 - one bad file must not kill the pool
        return ("error", key, "%s: %s" % (type(error).__name__, error))


def copy_repo_tables(repo_data: Path, out: Path) -> int:
    patterns = [
        "expansions/*/dbc_layouts.json",
        "expansions/*/expansion.json",
        "expansions/*/opcodes.json",
        "expansions/*/update_fields.json",
        "opcodes/aliases.json",
        "opcodes/canonical.json",
    ]
    count = 0
    for pattern in patterns:
        for source in sorted(repo_data.glob(pattern)):
            if not source.is_file():
                continue
            target = out / source.relative_to(repo_data)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
            count += 1
    return count


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--client", required=True,
                        help="the folder holding Wow.exe and Data/")
    parser.add_argument("--out", required=True, help="where the loose tree and manifest go")
    parser.add_argument("--profile", default="login",
                        help="login, world or full (from tools/android/data_profiles.json)")
    parser.add_argument("--maps", default=None,
                        help="comma separated maps for the world profile, or all")
    parser.add_argument("--repo-data", default=str(HERE.parent.parent / "Data"),
                        help="the repository's Data/ (expansion profiles and opcodes)")
    parser.add_argument("--threads", dest="processes", type=int,
                        default=min(8, os.cpu_count() or 4),
                        help="parallel extractor processes")
    parser.add_argument("--processes", dest="processes", type=int,
                        help=argparse.SUPPRESS)
    parser.add_argument("--limit", type=int, default=None,
                        help="stop after N candidates; for a smoke test")
    parser.add_argument("--include", action="append", default=[],
                        metavar="GLOB",
                        help="extra include pattern on top of the profile (repeatable)")
    parser.add_argument("--exclude", action="append", default=[],
                        metavar="GLOB",
                        help="extra exclude pattern (repeatable)")
    parser.add_argument("--skip-repo-tables", action="store_true")
    args = parser.parse_args()

    profile = load_profile(args.profile)
    maps = args.maps.split(",") if args.maps else profile.get("default_maps")
    processes = max(1, min(args.processes or 1, 32))
    keep = build_filter(profile, maps, args.include, args.exclude)
    client = Path(args.client).expanduser().resolve()
    out = Path(args.out).expanduser().resolve()
    out.mkdir(parents=True, exist_ok=True)

    print("profile %s: %s" % (args.profile, profile.get("summary", "")))
    if maps:
        print("maps: %s" % ", ".join(maps))
    print("client %s" % client)
    print("out    %s" % out)
    print("\nscanning archives")
    started = time.time()
    chosen = scan_archives(client, keep, args.limit)
    if not chosen:
        print("nothing matched; check --client and --profile")
        return 1

    # mpyq is pure Python, so threads spend their time holding the GIL and 12
    # of them extracted 400 files in 97 seconds. Processes each open the
    # archives they need and never share a seek cursor, which is also the one
    # thing mpyq cannot do across threads: an MPQArchive owns a single open
    # file handle, so a shared instance interleaves seeks and reads garbage.
    entries: list[tuple[str, str, int, int]] = []  # key, p, size, crc
    done = 0
    failed = 0
    written = 0
    bytes_written = 0
    last_report = 0.0
    total = len(chosen)

    print("\nextracting %d files with %d process(es)" % (total, processes))

    items = list(chosen.items())
    pool = None
    if processes > 1:
        pool = multiprocessing.Pool(processes, initializer=_worker_init,
                                    initargs=(str(client), str(out)))
        results = pool.imap_unordered(_worker_extract, items, chunksize=32)
    else:
        _worker_init(str(client), str(out))
        results = map(_worker_extract, items)

    try:
        for result in results:
            done += 1
            if result[0] == "ok":
                _, key, mapped, size, crc = result
                entries.append((key, mapped, size, crc))
                written += 1
                bytes_written += size
            else:
                failed += 1
                if failed <= 10:
                    print("\n  ! %s %s" % (result[0], result[2]))
            now = time.time()
            if now - last_report >= 1.0 or done == total:
                last_report = now
                print("\r  %d/%d  %s written" % (done, total, human(bytes_written)),
                      end="", flush=True)
    finally:
        if pool is not None:
            pool.close()
            pool.join()
    print("\n\n%d files, %s" % (written, human(bytes_written)))
    if failed:
        print("%d files could not be extracted" % failed)

    entries.sort(key=lambda e: e[0])
    manifest = out / "manifest.json"
    with open(manifest, "w", encoding="utf-8", newline="\n") as handle:
        handle.write("{\n")
        handle.write('  "version": 1,\n')
        handle.write('  "basePath": ".",\n')
        handle.write('  "expansion": "wotlk",\n')
        handle.write('  "fileCount": %d,\n' % len(entries))
        handle.write('  "entries": {\n')
        for position, (key, mapped, size, crc) in enumerate(entries):
            escaped_key = key.replace("\\", "\\\\").replace('"', '\\"')
            escaped_path = mapped.replace("\\", "\\\\").replace('"', '\\"')
            handle.write('    "%s": {"p": "%s", "s": %d, "h": "%08x"}%s\n'
                         % (escaped_key, escaped_path, size, crc,
                            "," if position + 1 < len(entries) else ""))
        handle.write("  }\n")
        handle.write("}\n")

    extra = 0
    if not args.skip_repo_tables:
        repo_data = Path(args.repo_data).expanduser().resolve()
        if repo_data.is_dir():
            extra = copy_repo_tables(repo_data, out)
    elapsed = time.time() - started
    print("wrote %s (%d entries, %.1f MB)%s"
          % (manifest, len(entries), manifest.stat().st_size / 1e6,
             ", plus %d expansion/opcode files" % extra if extra else ""))
    print("done in %s" % time.strftime("%H:%M:%S", time.gmtime(elapsed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
