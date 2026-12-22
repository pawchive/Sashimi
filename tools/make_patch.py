#!/usr/bin/env python3
"""Generate the kaiHEN LayeredFS ExeFS IPS patch used by Sashimi.

The Crunchyroll Switch client (WASABI, build a27fa566ac8e93aef2dbc98e43069855)
bakes every backend host into a URL config table in .data, with each entry
pointing at a UTF-16LE string in .rodata. This rewrites those strings in place
so the app talks to Sashimi's on-device plugin at http://127.0.0.1:8000.

The prebuilt patch is already in sdcard/kaihen/exefs_patches/sashimi/. This
script is only needed if you want to regenerate it (for example after
decompressing your own copy of the game's main NSO with tools/nso2bin.py).

Usage:
    python3 tools/make_patch.py --bridge http://127.0.0.1:8000 \
        [--main main.bin] [--out sdcard]

Offsets in the emitted .ips32 are relative to the decompressed NSO *including* its
0x100 header, which is what kaiHEN/Atmosphere expect (flat image offset + 0x100).
The strings live ~0x4a00000 into the image, past the 24-bit limit of classic IPS,
so we emit the IPS32 variant (4-byte offsets, "IPS32"/"EEOF" markers).
"""
import argparse
import os
import struct
import sys

BUILD_ID = "a27fa566ac8e93aef2dbc98e43069855"
NSO_HEADER_SIZE = 0x100

# (flat offset of the UTF-16 string, kind, path suffix to keep on the bridge)
# kind 'url'  -> string carries a scheme; replacement = bridge_base + suffix
# kind 'host' -> bare host; replacement = bridge host:port (no scheme)
PATCH_SITES = [
    # --- Production URL config table (struct stride 0x68, base 0x574f878) ---
    (0x04A273B8, "url",  ""),                              # +0x00 API base
    (0x0496D456, "host", ""),                              # +0x08 API host
    (0x049B1514, "url",  "/csm/access"),                   # +0x20 playback session
    (0x048A8152, "url",  ""),                              # +0x30 play service
    (0x04A6756C, "url",  ""),                              # +0x38 account migrator
    (0x0492C99A, "url",  "/skip-events/production"),       # +0x40 skip markers
    (0x0498EBEA, "url",  "/v1/license/omaV3"),             # +0x48 DRM license
    (0x0496D488, "url",  ""),                              # +0x50 static CDN
    (0x048FCE52, "url",  "/v1/download/license/omaV3"),    # +0x58 DRM download lic
    (0x04A03996, "url",  ""),                              # +0x60 www
    # --- hosts referenced directly by code, not via the table ---
    (0x0498EC7E, "host", ""),                              # switch.nintendo.crunchyroll.com
    (0x04A0395E, "url",  ""),                              # eec (analytics)
    (0x04A57DE0, "url",  "/individualization/"),           # DRMtoday individualization
]


# Raw byte patches in addition to the URL/host rewrites.
#
# 0x00B35AC0 is the NSO offset (flat memory offset 0xB359C0 + 0x100 header).
# This is the SwitchRuntimeSettings StartupAccountMode check from Cromchroll:
#   cmp w0, #0  ->  cmp w0, #5
# so the client skips the RequiredWithNetworkServiceAccountAvailable startup
# gate when Nintendo's online services are blocked (e.g. 90DNS).
#
# 0x0474B170 / 0x0474C510 / 0x04750320 are FLinearColor constants in the WASABI
# native UMG widget code (flat memory offsets + 0x100):
#   0x474B070 = (0.90, 0.17, 0.01, 1)  focus/highlight orange  -> red
#   0x474C410 = (0.863, 0.056, 0.017, 1) secondary orange      -> red
#   0x4750220 = (0.80, 0.15, 0.01, 1)  dark orange            -> red
# The card/highlight native widgets build their FButtonStyle brushes with these
# values in code, so the LayeredFS ROMFS colour changes alone cannot recolor the
# focus border / highlight sweep. Same hue->red mapping as the ROMFS theme.
RAW_PATCHES = [
    (0x00B35AC0, bytes.fromhex("1f140071"), "startup account gate bypass"),
    (0x0474B170, bytes.fromhex("e371653f0762593cd4441f3c0000803f"), "focus orange -> red"),
    (0x0474C510, bytes.fromhex("dbf75c3f9cfc963cd5ae893c0000803f"), "secondary orange -> red"),
    (0x04750320, bytes.fromhex("04924c3fa6b6543cd4441f3c0000803f"), "dark orange -> red"),
]


def read_utf16(data, off):
    chars = []
    for k in range(0, 512, 2):
        (c,) = struct.unpack_from("<H", data, off + k)
        if c == 0:
            break
        chars.append(chr(c))
    return "".join(chars)


def ips_record(offset, payload):
    # IPS32: 4-byte big-endian offset, 2-byte big-endian length, then payload.
    return struct.pack(">I", offset) + struct.pack(">H", len(payload)) + payload


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bridge", default="http://127.0.0.1:8000",
                    help="bridge base URL the Switch will talk to (scheme://host:port, no trailing /)")
    ap.add_argument("--main", default="main.bin", help="flat NSO image (tools/nso2bin.py output)")
    ap.add_argument("--out", default="sdcard", help="output root (SD-card layout is written under <out>/kaihen)")
    ap.add_argument("--name", default="sashimi", help="exefs_patches folder name")
    ap.add_argument("--skip-drm", action="store_true",
                    help="blank the DRMtoday individualization URL so the Electra CDM skips the "
                         "OMA registration handshake on startup (streams are non-DRM)")
    args = ap.parse_args()

    bridge = args.bridge.rstrip("/")
    if "://" not in bridge:
        sys.exit("error: --bridge must include a scheme, e.g. http://192.168.1.100:8000")
    scheme, hostport = bridge.split("://", 1)
    if scheme != "http":
        print(f"warning: scheme is '{scheme}'. Plain http is recommended to bypass nn::ssl/pinning.", file=sys.stderr)

    data = open(args.main, "rb").read()
    records = []
    report = []
    # With --skip-drm, empty these URLs so the CDM never attempts the OMA handshake.
    blank_offsets = {0x04A57DE0} if args.skip_drm else set()
    for off, kind, suffix in PATCH_SITES:
        original = read_utf16(data, off)
        if off in blank_offsets:
            replacement = ""
        else:
            replacement = (bridge + suffix) if kind == "url" else hostport
        if len(replacement) > len(original):
            sys.exit(
                f"error: replacement '{replacement}' ({len(replacement)} chars) does not fit over "
                f"'{original}' ({len(original)} chars) at {off:#x}. Use a shorter --bridge host/port."
            )
        # UTF-16LE replacement + null + zero-fill the remaining original chars.
        payload = replacement.encode("utf-16-le") + b"\x00\x00"
        payload += b"\x00" * ((len(original) - len(replacement)) * 2)
        records.append(ips_record(off + NSO_HEADER_SIZE, payload))
        report.append((off, kind, original, replacement))

    for off, payload, desc in RAW_PATCHES:
        records.append(ips_record(off, payload))
        report.append((off, "raw", payload.hex(), desc))

    ips = b"IPS32" + b"".join(records) + b"EEOF"

    patch_dir = os.path.join(args.out, "kaihen", "exefs_patches", args.name)
    os.makedirs(patch_dir, exist_ok=True)
    ips_path = os.path.join(patch_dir, BUILD_ID + ".ips32")
    with open(ips_path, "wb") as f:
        f.write(ips)

    # A contents folder so the layout is self-documenting (romfs mods would go here).
    contents = os.path.join(args.out, "kaihen", "contents", "0100C090153B4000")
    os.makedirs(contents, exist_ok=True)

    print(f"wrote {ips_path} ({len(ips)} bytes, {len(records)} records)")
    print(f"bridge: {bridge}")
    print(f"{'offset':>12}  {'kind':4}  original -> replacement")
    for off, kind, original, replacement in report:
        print(f"{off:#012x}  {kind:4}  {original}  ->  {replacement}")


if __name__ == "__main__":
    main()
