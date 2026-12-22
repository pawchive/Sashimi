# Sashimi

Sashimi for your WASABI.

On-device backend for Crunchyroll on the Switch 2.

- Metadata from AniList
- Streams from Kickassanime (kaa.al) via Krussdomi
- Uses the app’s own player (HLS relay + MPEG-TS → fMP4 remux + ASS subs)
- Fake login. Home, Browse, Search, episodes, playback, history, and watchlist all work on-device.

## Requirements

- Switch 2 with kaiHEN
- Crunchyroll v1.10.0 (Patch currently only works with this exact version)

## Install

Copy `sdcard/` to the root of your SD card:

```
sdmc:/kaihen/plugins/crunchybridge.nso
sdmc:/kaihen/exefs_patches/sashimi/a27fa566ac8e93aef2dbc98e43069855.ips32
```

Reboot (or Reload Plugins if your kaiHEN supports it) and open the Crunchyroll app. you will need to clear the app from your blacklist with blacklist-tool for the app to launch.

If you previously installed a separate Crunchyroll patch (an old `crunchy-miruro` folder or Cromchroll), remove it so only the `sashimi` patch is applied.

Logs: `sdmc:/kaihen/crunchybridge.log`

## Files on the SD

| Path | What it is |
|------|------------|
| `/kaihen/crunchybridge.log` | Request log |
| `/kaihen/cache/` | Cached responses (safe to delete) |
| `/kaihen/crunchybridge-watchlist.tsv` | Watchlist |
| `/kaihen/crunchybridge-playheads.tsv` | Resume positions |
| `/kaihen/crunchybridge-opts.txt` | Optional kill switches (create it yourself), one token per line: `no-nodelay`, `no-single-send`, `no-100continue`, `xl-cards`, `sync-log` |
| `/kaihen/crunchybridge-noplay.txt` | Shows with no playable episodes (kept off home/browse/search); delete to reset |

Also answers `http://<console-ip>:8000/health` and `/debug/recent`.
Also answers `http://<console-ip>:8000/health` and `/debug/recent`.

When Crunchyroll is not the running app, Sashimi closes upstream connections, frees playback sessions, and stops periodic wakeups (it keeps only the localhost listener so the next launch connects immediately). After 10 seconds without requests it closes upstream connections, and after 30 seconds of quiet (for example with the app suspended on the HOME menu) it enters a no-wakeup idle state.

## Build

Needs Switch 2 devkit (`libounce`, `libkaihen`, libcurl, zlib):

```bash
DEVKITPRO=/opt/devkitpro make
```

## Patch

The included `.ips32` rewrites the app’s backend hosts to localhost and includes the Nintendo server bypass. To regenerate:

```bash
python3 tools/nso2bin.py path/to/main.nso main.bin
python3 tools/make_patch.py --bridge http://127.0.0.1:8000 --main main.bin --out sdcard
```

## Limitations

- Streams/subs depend on upstream sources
- No offline downloads
- Single-request server — can hitch on slow CDNs. While the app idles, Sashimi warms the metadata of shows it is displaying so opening them is fast; very long-running shows are skipped and still crawl on demand.

This project is not affiliated with Crunchyroll, AniList, or anyone else.

Thanks to systemdev on gbatemp for Cromchroll, which bypasses the Nintendo server checks
