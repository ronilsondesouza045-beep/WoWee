# Streaming assets from a bridge

A thin client: the app is ~90 MB, the game is 13 GB, and the two do not have to
be in the same place. The client asks a bridge for one file at a time, writes it
where an extraction would have put it, and reads it. The second run reads it
from disk. Nothing in the game code knows the difference.

```
extract_mpq.py  ->  loose tree + manifest.json  ->  bridge_server.py  <-  wowee.exe
   (once)                (the bridge's root)         (HTTP)            (WOWEE_DATA_URL)
```

## 1. Build the tree (once, on a machine that has the game)

```bash
python tools/stream/extract_mpq.py \
  --client "C:/Path/To/World of Warcraft" \
  --out D:/wowee-data \
  --profile full \
  --exclude 'world/**' --exclude 'terrain/**' \
  --exclude 'spell/**' --exclude 'creature/**' --exclude 'sound/**'
```

That is the login screen, character select, character creation, every DBC, the
fonts and the whole FrameXML interface: about 3.7 GB and 124k files. Drop the
`--exclude` flags for a full world tree (~13 GB).

`--profile full` is the honest one for 3.3.5. The `login` and `world` profiles
in `tools/android/data_profiles.json` were written against a different
extractor's layout (`db/`, `misc/fonts/`); 3.3.5 keeps its tables in
`dbfilesclient/` and its fonts in `fonts/`. `--include` and `--exclude` take
extra globs if a profile is close but not exact.

## 2. Serve it

```bash
python tools/stream/bridge_server.py --root D:/wowee-data --port 8787
```

Endpoints: `/health`, `/v1/stats`, `/manifest.json` (gzipped when asked),
`/<relative path>` (Range and ETag). A token is optional:

```bash
python tools/stream/bridge_server.py --root D:/wowee-data --token SECRET
```

The client sends it as `Authorization: Bearer SECRET` when `WOWEE_DATA_TOKEN`
is set.

The manifest is 19 MB of JSON and 2.3 MB gzipped, and the client asks for gzip
and inflates it: that single number is the difference between a cold start and
a progress bar on a phone. Assets are already compressed and always travel
verbatim.

## 3. Point the client at it

Desktop:

```
set WOW_DATA_PATH=D:\wowee-stream
set WOWEE_DATA_URL=http://127.0.0.1:8787
wowee.exe
```

`WOW_DATA_PATH` may be an empty directory. The client copies its own expansion
tables into it, fetches `manifest.json`, and starts asking for assets. A tree
that is already complete is never touched: a file is only fetched when the
manifest lists it and the disk does not have it.

Instead of environment variables, drop `remote.cfg` beside the data:

```
url=http://127.0.0.1:8787
token=
concurrency=8
```

## 4. Reachable from anywhere, for free

A quick Cloudflare tunnel needs no account and no card:

```bash
cloudflared tunnel --url http://127.0.0.1:8787
```

It prints one `https://<random>.trycloudflare.com` address; that is the bridge,
and `WOWEE_DATA_URL` takes it as-is. Verified end to end: 19.5 MB of manifest
arrives as 2.4 MB gzipped in about three seconds, and the client is on the
login screen with 39 files and 28 MB on disk.

Two things to know. The random hostname changes every time cloudflared starts,
so bake it into a build only after it is stable, or set it at runtime on
Android with `adb shell setprop debug.wowee.bridge https://...`. And it is a
public URL: start the bridge with `--token` before you hand it out, or the
whole 28 GB is open to whoever finds the hostname.

Android:

```bash
WOWEE_BRIDGE_URL=http://192.168.0.10:8787 ./gradlew assembleRelease
```

The APK then skips the setup screen entirely — there are no packs to install —
and streams from that address. `adb shell setprop debug.wowee.bridge
http://other-host:8787` overrides it without a rebuild.

TLS on Windows: the client copies the machine's ROOT certificate store into
the TLS context before adding OpenSSL's default paths, because a stock Windows
box has no `/etc/ssl/certs` and every https bridge otherwise failed with
"certificate verify failed".

## What the client does with a miss

- `resolveFile` answers from the manifest without touching the network, so the
  ~58 `fileExists` callers stay cheap.
- `readFile` blocks on one GET for a file that is listed but absent, then reads
  it normally. Per-path gates mean two threads asking for the same texture make
  one request.
- Every download is checked against the manifest's size and CRC32 before it is
  renamed into place from `.part`.
- Six consecutive failures open a 20-second circuit breaker, so a cold world
  with no network does not spend every frame on socket timeouts.
- Free space under 512 MB evicts the oldest files this mode downloaded, down to
  2 GB, and never touches anything older than the `.wowee-remote-origin` stamp.

## Known gaps

- Base-fallback entries are not fetched remotely: one bridge is one tree.
- `loadDBC`'s JSON-sidecar branch looks on disk and stays unavailable until the
  sidecar has been read once through the asset manager.
- Terrain sidecar probing degrades to the ADT, which is correct but costs the
  first frame a fetch.
