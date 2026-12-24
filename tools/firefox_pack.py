#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Pack an unpacked conda-forge win-64 Firefox into a ustar boot module.

usage: firefox_pack.py OUT ROOT CRYPTBASE_DLL PREFS_JS START_HTML
ROOT is the extracted pkg-*.tar.zst. Files are only copied, never run. The
browser lands in usr/lib/firefox/ (Z:\\usr\\lib\\firefox inside Wine).
"""
import fnmatch
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mkimage import ustar  # noqa: E402

# Not needed to browse (updater, installer, crash UI, Windows App SDK, ML, D3D compiler).
DROP = """crashreporter.exe updater.exe updater.ini maintenanceservice*.exe uninstall/*
default-browser-agent.exe desktop-launcher/* pingsender.exe private_browsing* nmhproxy.exe
Microsoft.*.dll CoreMessagingXP.dll onnxruntime.dll mozinference.dll dxcompiler.dll *.sig
installation_dir_layout/* InstallationDirLayout.dll""".split()
DEST = "usr/lib/firefox/"


def main():
    out, root, cryptbase, prefs, start = sys.argv[1:]
    src = os.path.join(root, "Library", "bin")
    tree = {}
    for d, _, files in os.walk(src):
        for f in files:
            path = os.path.join(d, f)
            rel = os.path.relpath(path, src).replace(os.sep, "/")
            if os.path.islink(path):
                sys.exit(f"firefox_pack: unexpected link {rel}")
            if not any(fnmatch.fnmatch(rel, pat) for pat in DROP):
                tree[DEST + rel] = path
    for need in ("firefox.exe", "xul.dll", "omni.ja"):
        if DEST + need not in tree:
            sys.exit(f"firefox_pack: {need} not found under {src}")
    tree[DEST + "cryptbase.dll"] = cryptbase            # Wine 9.0 has no such DLL (src/winshim/)
    tree[DEST + "defaults/pref/mergedos.js"] = prefs
    tree["usr/share/mergedos/start.html"] = start
    members, dirs = [], set()
    for path in sorted(tree):
        parts = path.split("/")
        for i in range(1, len(parts)):
            d = "/".join(parts[:i]) + "/"
            if d not in dirs:
                dirs.add(d)
                members.append((d, b"", 0o755))
        with open(tree[path], "rb") as f:
            members.append((path, f.read(), 0o644))
    with open(out, "wb") as f:
        f.write(ustar(members))
    print(f"firefox_pack: {out}: {len(tree)} files, {os.path.getsize(out) // 1024} KiB")


main()
