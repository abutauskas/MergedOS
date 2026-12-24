#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Windows Firefox's window on the booted OS, in QEMU (docs/WINE_STACK.md).

  tools/firefox-test.py <kernel.elf32> <initrd list> [screenshot.png] [URL]

Boots to the desktop with 3 GiB, types `wine firefox`, waits for the browser
window and checks on screenshots that its toolbar is painted: a light bar with
the address text in it. It does NOT check the page below the toolbar (see the
status in docs/WINE_STACK.md). About ten minutes without KVM.
"""
import importlib.util
import os
import re
import sys
import tempfile
import time

_spec = importlib.util.spec_from_file_location("g", os.path.join(os.path.dirname(os.path.abspath(__file__)), "wine-gui-test.py"))
g = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(g)

TIMEOUT = int(os.environ.get("WINE_TIMEOUT", "1800"))


def pale(screen, x, y, w, h):
    """Pixels of the address field's light grey (or lighter)."""
    sw, sh, px = screen
    return sum(1 for r in range(y, min(y + h, sh)) for c in range(x, min(x + w, sw))
               if sum(px[(r * sw + c) * 3:(r * sw + c) * 3 + 3]) > 690)


def main():
    kernel, initrd = sys.argv[1], sys.argv[2]
    shot = sys.argv[3] if len(sys.argv) > 3 else None
    url = sys.argv[4] if len(sys.argv) > 4 else ""
    os.environ.setdefault("WINE_GUI_MEM", "3072")
    with tempfile.TemporaryDirectory() as tmp:
        m = g.Machine(kernel, initrd, tmp)
        try:
            m.wait("msh:/>", 300)
            started = time.time()
            m.send(("wine firefox " + url).strip() + "\r")
            m.wait("winegui: starting /usr/lib/firefox/firefox.exe", TIMEOUT)
            deadline = time.time() + TIMEOUT
            window = None
            while not window:                   # the first windows are small splash/helper ones
                if time.time() > deadline:
                    raise AssertionError("no browser window")
                m.drain(10)
                for x, y, w, h in re.findall(rb"\[desk\] app window content (\d+) (\d+) (\d+) (\d+)", m.log):
                    if int(w) > 800 and int(h) > 500:
                        window = int(x), int(y), int(w), int(h)
            x, y, w, h = window
            bar = (x + w // 4, y + 55, w // 2, 26)      # the address field, under the tab strip
            while True:
                m.drain(10)
                s = m.screen()
                if pale(s, *bar) > bar[2] * bar[3] * 8 // 10 and g.dark(s, *bar) > 100:
                    break
                if time.time() > deadline:
                    if shot:
                        g.write_png(shot, s)
                    raise AssertionError("the toolbar was never painted")
            print("firefox: browser window %dx%d with its toolbar after %d s" % (w, h, time.time() - started))
            m.drain(float(os.environ.get("FIREFOX_SETTLE", "30")))
            if shot:
                g.write_png(shot, m.screen())
            print("firefox: PASS")
        finally:
            m.proc.kill()


main()
