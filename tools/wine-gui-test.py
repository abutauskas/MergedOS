#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Wine's notepad.exe in a window of the booted OS, in QEMU (docs/WINE_STACK.md).

  tools/wine-gui-test.py <kernel.elf32> <initrd list> [screenshot.png]

Boots to the desktop, types `wine` in the shell (which starts the compositor,
creates the prefix and runs notepad.exe), waits for the window, clicks into the
edit control with the emulated mouse, types a line and compares screenshots:
the typed text has to appear as dark pixels in the empty edit control.
Without KVM the prefix creation takes several minutes.
"""
import importlib.util
import os
import re
import struct
import sys
import tempfile
import threading
import time
import zlib

_spec = importlib.util.spec_from_file_location("e2e", os.path.join(os.path.dirname(os.path.abspath(__file__)), "e2e-test.py"))
e2e = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(e2e)

TEXT = "Hello from MergedOS"
TIMEOUT = int(os.environ.get("WINE_TIMEOUT", "2400"))


class Machine(e2e.Machine):
    def __init__(self, kernel, initrd, tmp):
        mon = os.path.join(tmp, "mon")
        self.log = b""
        self.proc = e2e.subprocess.Popen(
            [e2e.QEMU, "-m", os.environ.get("WINE_GUI_MEM", "512"), "-no-reboot", "-display", "none",
             "-serial", "stdio", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
             "-kernel", kernel, "-initrd", initrd, "-append", "setup=off de=taskbar splash=0",
             "-monitor", f"unix:{mon},server,nowait"],
            stdin=e2e.subprocess.PIPE, stdout=e2e.subprocess.PIPE, stderr=e2e.subprocess.STDOUT)
        os.set_blocking(self.proc.stdout.fileno(), False)
        self.sel = e2e.selectors.DefaultSelector()
        self.sel.register(self.proc.stdout, e2e.selectors.EVENT_READ)
        self.seen = 0
        self.mon_path, self.mon, self.tmp = mon, None, tmp
        if os.environ.get("WINE_GUI_LOG"):              # the serial log, kept current
            threading.Thread(target=self._save, args=(os.environ["WINE_GUI_LOG"],), daemon=True).start()

    def _save(self, path):
        while True:
            with open(path, "wb") as f:
                f.write(self.log)
            time.sleep(2)

    def screen(self):
        """(width, height, RGB bytes) of the emulated display."""
        path = os.path.join(self.tmp, "screen.ppm")
        if os.path.exists(path):
            os.unlink(path)
        self.monitor("screendump " + path)
        for _ in range(100):
            if os.path.exists(path):
                with open(path, "rb") as f:
                    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data := f.read())
                if m and len(data) - m.end() >= int(m[1]) * int(m[2]) * 3:
                    return int(m[1]), int(m[2]), data[m.end():]
            time.sleep(0.1)
        raise AssertionError("no screendump")

    def drain(self, seconds):
        """Keep reading the serial line so the guest never blocks on it."""
        end = time.time() + seconds
        while time.time() < end:
            if self.sel.select(0.2):
                self.log += self.proc.stdout.read() or b""


def dark(screen, x, y, w, h):
    sw, sh, px = screen
    return sum(1 for r in range(y, min(y + h, sh)) for c in range(x, min(x + w, sw))
               if sum(px[(r * sw + c) * 3:(r * sw + c) * 3 + 3]) < 200)


def light(screen, x, y, w, h):
    sw, sh, px = screen
    return sum(1 for r in range(y, min(y + h, sh)) for c in range(x, min(x + w, sw))
               if sum(px[(r * sw + c) * 3:(r * sw + c) * 3 + 3]) > 720)


def write_png(path, screen):
    w, h, px = screen
    raw = b"".join(b"\0" + px[r * w * 3:(r + 1) * w * 3] for r in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def main():
    kernel, initrd = sys.argv[1], sys.argv[2]
    shot = sys.argv[3] if len(sys.argv) > 3 else None
    with tempfile.TemporaryDirectory() as tmp:
        m = Machine(kernel, initrd, tmp)
        try:
            m.wait("msh:/>", 300)
            started = time.time()
            m.send("wine\r")
            m.wait("winegui: starting notepad.exe", TIMEOUT)
            print("wine-gui: prefix ready after %d s" % (time.time() - started))
            m.wait("[desk] app window content", TIMEOUT)
            m.wait("\n")
            text = m.log.decode(errors="replace")
            x, y, w, h = map(int, re.findall(r"\[desk\] app window content (\d+) (\d+) (\d+) (\d+)", text)[-1])
            # The first line of the empty edit control, below Wine's title and menu bars.
            edit = (x + 8, y + 52, min(w - 40, 300), 22)
            for _ in range(TIMEOUT // 10):               # until notepad has painted it
                m.drain(10)
                before = m.screen()
                if light(before, *edit) > edit[2] * edit[3] * 9 // 10:
                    break
            else:
                if shot:
                    write_png(shot, m.screen())
                raise AssertionError("the window never showed an empty edit control")
            print("wine-gui: notepad window %dx%d on screen after %d s" % (w, h, time.time() - started))
            px, py = map(int, re.search(r"\[desk\] title \d+ \d+ pointer (\d+) (\d+)", text).groups())
            m.click_at((px, py), (x + 200, y + 150))     # into the edit control
            m.drain(10)
            before = m.screen()
            for ch in TEXT:
                m.send(ch)
                m.drain(0.3)

            def typed(s):                                # dark glyphs on a still white control
                return (dark(s, *edit) > dark(before, *edit) + 200 and
                        light(s, *edit) > edit[2] * edit[3] * 7 // 10)

            for _ in range(60):
                m.drain(10)
                after = m.screen()
                if typed(after):
                    break
            m.drain(20)                                  # the rest of the line
            after = m.screen()
            if shot:
                write_png(shot, after)
            n0, n1 = dark(before, *edit), dark(after, *edit)
            assert typed(after), f"typed text did not appear ({n0} -> {n1} dark pixels)"
            print("wine-gui: PASS  (typed text shows: %d -> %d dark pixels in the edit control)" % (n0, n1))
        except AssertionError as e:
            print("wine-gui: FAIL:", e)
            return 1
        finally:
            if os.environ.get("WINE_GUI_LOG"):
                time.sleep(3)
            m.proc.kill()
    return 0


if __name__ == "__main__":
    sys.exit(main())
