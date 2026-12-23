#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Pocket Web in QEMU with 64 MiB, against an HTTP server on the host.

  tools/browser-test.py <kernel.elf32> [screenshot.png]

Loads a page (redirect, headings, list, table, pre, PNG), clicks a link with
the emulated mouse, goes back with the keyboard, keeps using the desktop while
a server stalls, opens an https and a missing address, and closes the window.
"""
import http.server
import importlib.util
import os
import re
import struct
import sys
import tempfile
import threading
import time
import zlib

spec = importlib.util.spec_from_file_location(
    "e2e", os.path.join(os.path.dirname(__file__), "e2e-test.py"))
e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(e2e)


def png(w, h, pixel):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    raw = b"".join(b"\0" + b"".join(bytes(pixel(x, y)) for x in range(w)) for y in range(h))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


PAGE = """<!DOCTYPE html><html><head><title>Test page</title><style>body{}</style></head>
<body><h1 align=center>Hello from the host</h1>
<p>This page came over MergedOS's own TCP/IP stack. It has <b>bold</b>, <font color=red>colour</font>,
caf&eacute; &amp; &lt;entities&gt;, and <a href="second.html">a link to page two</a>.</p>
<ul><li>first item<li>second item</ul>
<table border=1><tr><th>Part<th>Size<tr><td>engine</td><td>small</td></tr><tr><td>memory</td><td>bounded</td></tr></table>
<pre>int main(void)
{
    return 0;
}</pre><hr><center><img src="pic.png" alt="gradient"></center>
<p><a href="https://example.test/">a secure link</a></p><script>document.write("NO")</script></body></html>"""


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def answer(self, code, ctype, body, extra=()):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Connection", "close")
        for k, v in extra:
            self.send_header(k, v)
        if ("Transfer-Encoding", "chunked") in extra:
            self.end_headers()
            for i in range(0, len(body), 100):
                part = body[i:i + 100]
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            self.answer(302, "text/html", b"", [("Location", "/index.html")])
        elif self.path == "/index.html":
            self.answer(200, "text/html; charset=utf-8", PAGE.encode(), [("Transfer-Encoding", "chunked")])
        elif self.path == "/second.html":
            self.answer(200, "text/html", b"<title>Page two</title><h2>Second page</h2>")
        elif self.path == "/pic.png":
            self.answer(200, "image/png", png(160, 48, lambda x, y: (x, y * 5, 160)))
        elif self.path == "/slow":
            time.sleep(8)
            self.answer(200, "text/html", b"<title>Slow page</title>late")
        else:
            self.answer(404, "text/html", b"<title>Not here</title><h1>404</h1>")


def screenshot(m, path):
    ppm = m.mon_path + ".ppm"
    m.monitor("screendump " + ppm)
    time.sleep(1)
    with open(ppm, "rb") as f:
        head = [f.readline() for _ in range(3)]
        data = f.read()
    w, h = map(int, head[1].split())

    def chunk(kind, d):
        return struct.pack(">I", len(d)) + kind + d + struct.pack(">I", zlib.crc32(kind + d))
    raw = b"".join(b"\0" + data[y * w * 3:(y + 1) * w * 3] for y in range(h))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def main():
    kernel = sys.argv[1]
    shot = sys.argv[2] if len(sys.argv) > 2 else None
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = "http://10.0.2.2:%d" % server.server_port
    with tempfile.TemporaryDirectory() as tmp:
        disk = os.path.join(tmp, "disk.img")
        with open(disk, "wb") as f:
            f.truncate(1024 * 1024)
        m = e2e.Machine(kernel, disk, "setup=off browse=%s/" % url,
                        ("-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"))
        try:
            m.wait("[browser] loaded: status 200")
            m.wait("1 images")
            m.wait("[browser] link ")
            m.wait("\n")
            time.sleep(1.5)                                     # the image follows the page
            text = m.log.decode(errors="replace")
            pointer = list(map(int, re.search(r"\[desk\] title \d+ \d+ pointer (\d+) (\d+)", text).groups()))
            if shot:
                screenshot(m, shot)
            link = tuple(map(int, re.findall(r"\[browser\] link (\d+) (\d+)", text)[-1]))
            m.click_at(pointer, link)
            pointer = link
            m.wait("[browser] open %s/second.html" % url)
            m.wait("[browser] loaded: status 200")
            m.send("\b")                                        # Back
            m.wait("[browser] open %s/index.html" % url)
            m.wait("[browser] loaded: status 200")
            # A stalling server must not stop the desktop.
            m.send("g" + url + "/slow" + e2e.ENTER)
            m.wait("[browser] open %s/slow" % url)
            text = m.log.decode(errors="replace")
            files = tuple(map(int, re.search(r"\[desk\] icon files (\d+) (\d+)", text).groups()))
            started = time.time()
            m.click_at(pointer, files)
            m.wait("[desk] window open files", 4)
            assert time.time() - started < 5
            pointer = files
            m.wait("msh:/>")                                    # the launcher's `ls /`
            m.wait("[browser] loaded: status 200", 30)
            m.send("browser https://example.test/" + e2e.ENTER)
            m.wait("[browser] error: This is an https address")
            # The command focused the browser: the address bar takes the next one.
            m.send("g" + url + "/missing" + e2e.ENTER)
            m.wait("[browser] loaded: status 404")
            web = tuple(map(int, re.search(r"\[desk\] icon web (\d+) (\d+)", text).groups()))
            m.click_at(pointer, web)                            # tiles: the launcher closes it
            m.wait("[browser] closed, memory returned")
            m.send("free" + e2e.ENTER)
            m.wait("msh:/>")
            m.send("poweroff" + e2e.ENTER)
            rc, log = m.finish()
        finally:
            if m.proc.poll() is None:
                m.proc.kill()
        assert "panic" not in log.lower(), "kernel panic"
        for line in re.findall(r"^\[mem\] (?:programs|RAM:).*$", log, re.M)[-2:]:
            print("browser-test:   " + line.strip())
    server.shutdown()
    print("browser-test: 64 MiB  PASS  (redirect, chunked page, PNG, link click, back, desktop "
          "usable while loading, https message)")


if __name__ == "__main__":
    main()
