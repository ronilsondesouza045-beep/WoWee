#!/usr/bin/env python3
"""Serve an extracted WoWee Data tree over HTTP for the thin client.

The client asks for manifest.json once, then for one asset at a time. Every
response is byte-identical to the file on disk, supports Range, and carries an
ETag, so a client can resume an interrupted fetch and a CDN in front of this
can cache it. Nothing here reads the game's archives; point --root at the tree
tools/stream/extract_mpq.py (or asset_extract) produced.

    python bridge_server.py --root D:/wowee-data --port 8787

Endpoints:
    GET  /health                 liveness + inventory
    GET  /manifest.json          the asset manifest
    GET  /<relative path>        one asset, Range supported
    GET  /v1/stats               bytes and requests since start
"""
from __future__ import annotations

import argparse
import gzip
import json
import mimetypes
import os
import signal
import sys
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import unquote, urlsplit

HERE = Path(__file__).resolve().parent

# Assets are binary blobs; a guessed type only matters to a browser, and the
# client ignores it. The manifest is the one thing worth compressing.
JSON_TYPES = {"application/json"}


class Stats:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.requests = 0
        self.hits = 0
        self.misses = 0
        self.bytes = 0
        self.manifest_bytes = 0
        self.started = time.time()
        self.files = 0
        self.total_bytes = 0
        self.prefixes: dict[str, int] = {}

    def request(self) -> None:
        with self.lock:
            self.requests += 1

    def served(self, size: int, path: str) -> None:
        with self.lock:
            self.hits += 1
            self.bytes += size
            prefix = path.split("/", 1)[0] if "/" in path else path
            self.prefixes[prefix] = self.prefixes.get(prefix, 0) + 1

    def missed(self) -> None:
        with self.lock:
            self.misses += 1

    def snapshot(self) -> dict:
        with self.lock:
            top = sorted(self.prefixes.items(), key=lambda item: item[1], reverse=True)[:12]
            return {
                "ok": True,
                "uptimeSeconds": round(time.time() - self.started, 1),
                "requests": self.requests,
                "hits": self.hits,
                "misses": self.misses,
                "bytesServed": self.bytes,
                "files": self.files,
                "totalBytes": self.total_bytes,
                "topPrefixes": dict(top),
            }


STATS = Stats()
ROOT: Path | None = None
TOKEN: str | None = None
LOG = None


def etag_for(path: Path) -> str:
    stat = path.stat()
    return '"%x-%x"' % (stat.st_mtime_ns, stat.st_size)


def parse_range(header: str, size: int) -> tuple[int, int] | None:
    """A single byte range, or None when the request is not one we honour."""
    if not header.startswith("bytes="):
        return None
    spec = header[6:].split(",")[0].strip()
    if "-" not in spec:
        return None
    start_text, end_text = spec.split("-", 1)
    if start_text == "":
        # suffix range: the last N bytes
        length = int(end_text or "0")
        if length <= 0:
            return None
        return max(0, size - length), size - 1
    start = int(start_text)
    end = int(end_text) if end_text else size - 1
    if start < 0 or start >= size or end < start:
        return None
    return start, min(end, size - 1)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "wowee-bridge/0.1"

    # Keep the terminal readable: one line per request, but only in verbose mode.
    def log_message(self, fmt: str, *args) -> None:  # noqa: A003 - the base name
        if LOG is not None:
            LOG.write("%s %s\n" % (time.strftime("%Y-%m-%dT%H:%M:%S"), fmt % args))
            LOG.flush()

    def _authorized(self) -> bool:
        if not TOKEN:
            return True
        header = self.headers.get("Authorization", "")
        return header == "Bearer " + TOKEN

    def _error(self, status: HTTPStatus, message: str) -> None:
        body = json.dumps({"ok": False, "error": message}).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_HEAD(self) -> None:  # noqa: N802 - the base class spells it this way
        self._serve(head_only=True)

    def do_GET(self) -> None:  # noqa: N802
        self._serve(head_only=False)

    def _serve(self, head_only: bool) -> None:
        STATS.request()
        if ROOT is None:
            self._error(HTTPStatus.INTERNAL_SERVER_ERROR, "no root configured")
            return
        parsed = urlsplit(self.path)
        path = unquote(parsed.path)
        if path == "/health":
            self._json({"ok": True, "root": str(ROOT), "files": STATS.files,
                        "bytes": STATS.total_bytes}, head_only)
            return
        if path == "/v1/stats":
            self._json(STATS.snapshot(), head_only)
            return
        if not self._authorized():
            self._error(HTTPStatus.UNAUTHORIZED, "bad token")
            return
        if path in ("/manifest.json", "/v1/manifest.json"):
            self._file(ROOT / "manifest.json", head_only, compress=True)
            return
        if path in ("", "/"):
            self._json({"ok": True, "hint": "GET /manifest.json or /<asset path>"},
                       head_only)
            return
        relative = path.lstrip("/")
        # Refuse anything that can leave the root. The client builds URLs from
        # the manifest, but this endpoint is public and a URL is a URL.
        candidate = (ROOT / relative).resolve()
        try:
            inside = candidate.is_relative_to(ROOT.resolve())
        except ValueError:
            inside = False
        if not inside:
            self._error(HTTPStatus.FORBIDDEN, "outside the root")
            STATS.missed()
            return
        if not candidate.is_file():
            STATS.missed()
            self._error(HTTPStatus.NOT_FOUND, relative)
            return
        self._file(candidate, head_only)

    def _json(self, payload: dict, head_only: bool) -> None:
        body = json.dumps(payload).encode()
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if not head_only:
            self.wfile.write(body)

    def _file(self, path: Path, head_only: bool, compress: bool = False) -> None:
        try:
            stat = path.stat()
        except OSError:
            STATS.missed()
            self._error(HTTPStatus.NOT_FOUND, str(path))
            return
        size = stat.st_size
        etag = etag_for(path)
        if self.headers.get("If-None-Match") == etag:
            self.send_response(HTTPStatus.NOT_MODIFIED)
            self.send_header("ETag", etag)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        mime = mimetypes.guess_type(path.name)[0] or "application/octet-stream"
        gz_ok = (compress and not head_only and size > 1024
                 and "gzip" in self.headers.get("Accept-Encoding", ""))
        body = None
        if gz_ok:
            # Compressed before the headers, not after: two Content-Length
            # sends made every gzip response invalid (the first announced the
            # uncompressed size and the second was ignored).
            body = gzip.compress(path.read_bytes(), compresslevel=6)
        range_header = self.headers.get("Range")
        status = HTTPStatus.OK
        start, end = 0, size - 1
        partial = False
        if range_header and not gz_ok:
            parsed = parse_range(range_header, size)
            if parsed is not None:
                start, end = parsed
                status = HTTPStatus.PARTIAL_CONTENT
                partial = True

        length = end - start + 1
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("ETag", etag)
        self.send_header("Cache-Control", "public, max-age=31536000, immutable")
        if partial:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
        if body is not None:
            # Only the manifest takes this path; assets are already compressed.
            self.send_header("Content-Encoding", "gzip")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            STATS.served(len(body), path.name)
            return
        self.send_header("Content-Length", str(length))
        self.end_headers()
        if head_only:
            return
        with open(path, "rb") as handle:
            handle.seek(start)
            remaining = length
            while remaining > 0:
                chunk = handle.read(min(65536, remaining))
                if not chunk:
                    break
                try:
                    self.wfile.write(chunk)
                except (BrokenPipeError, ConnectionResetError):
                    return
                remaining -= len(chunk)
        STATS.served(length, path.name)


def inventory(root: Path) -> tuple[int, int]:
    files = 0
    total = 0
    for entry in root.rglob("*"):
        try:
            if entry.is_file():
                files += 1
                total += entry.stat().st_size
        except OSError:
            continue
    return files, total


def main() -> int:
    global ROOT, TOKEN, LOG
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True, help="the extracted Data tree")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8787)
    parser.add_argument("--token", default=os.environ.get("WOWEE_DATA_TOKEN"),
                        help="require Authorization: Bearer <token>")
    parser.add_argument("--access-log", default=None, help="write one line per request")
    parser.add_argument("--no-scan", action="store_true",
                        help="skip the startup inventory on a very large tree")
    args = parser.parse_args()

    ROOT = Path(args.root).expanduser().resolve()
    if not (ROOT / "manifest.json").is_file():
        print("no manifest.json in %s - that is not an extracted data root" % ROOT)
        return 1
    TOKEN = args.token or None
    if args.access_log:
        LOG = open(args.access_log, "a", encoding="utf-8")
    if not args.no_scan:
        files, total = inventory(ROOT)
        STATS.files = files
        STATS.total_bytes = total
        print("root: %s" % ROOT)
        print("inventory: %d files, %.1f GB" % (files, total / 1e9))
    else:
        print("root: %s (inventory skipped)" % ROOT)

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.daemon_threads = True
    print("listening on http://%s:%d  (health: /health)" % (args.host, args.port))
    if TOKEN:
        print("token required")
    signal.signal(signal.SIGINT, lambda *_: server.shutdown())
    try:
        server.serve_forever(poll_interval=0.25)
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
