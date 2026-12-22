# Sashimi

Sashimi for your WASABI.

On-device backend for Crunchyroll for the Switch 2.

- Metadata from AniList
- Streams from Kickassanime (kaa.al) via Krussdomi
- Uses the app’s own player (HLS relay + MPEG-TS → fMP4 remux + ASS subs)
- Fake login. Home, Browse, Search, episodes, playback, history, and watchlist all work on-device.

## Requirements

- Switch 2 with kaiHEN
- Crunchyroll v1.10.0

Patch only works with that exact build. The included patch also contains the startup
account-mode bypass from Cromchroll, so a separate Cromchroll patch is not needed.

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

Also answers `http://<console-ip>:8000/health` and `/debug/recent`.

## Build

Needs Switch 2 devkit (`libounce`, `libkaihen`, libcurl, zlib):

```bash
DEVKITPRO=/opt/devkitpro make
```

## Patch

The included `.ips32` rewrites the app’s backend hosts to localhost and includes the startup account-mode bypass (formerly Cromchroll) for 90DNS/blocked Nintendo services. To regenerate:

```bash
python3 tools/nso2bin.py path/to/main.nso main.bin
python3 tools/make_patch.py --bridge http://127.0.0.1:8000 --main main.bin --out sdcard
```

## Limitations

- Streams/subs depend on upstream sources
- No offline downloads
- Single-request server — can hitch on slow CDNs

This project is not affiliated with Crunchyroll, AniList, or anyone else.
