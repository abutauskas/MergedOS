#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Pocket Web in QEMU with 64 MiB, against HTTP and HTTPS servers on the host.

  tools/browser-test.py <kernel.elf32> <user.tar> [http.png [https.png]]

Loads a page (redirect, headings, list, table, pre, PNG), clicks a link with
the emulated mouse, goes back with the keyboard, keeps using the desktop while
a server stalls, opens a missing address, and closes the window.

Then https, with certificates from a throwaway CA (tools/tls_testca.py): an
http to https redirect, TLS 1.2 and 1.3, an http image refused on a secure
page, wrong host name, expired and untrusted certificates, TLS 1.1, a secure
page redirecting to http, and a machine without any entropy source.
"""
import http.server
import importlib.util
import os
import re
import shutil
import ssl
import struct
import sys
import tempfile
import threading
import time
import warnings
import zlib

spec = importlib.util.spec_from_file_location(
    "e2e", os.path.join(os.path.dirname(__file__), "e2e-test.py"))
e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(e2e)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tls_testca  # noqa: E402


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
<script>document.write("NO")</script></body></html>"""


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
        SEEN.append(("http", self.path))
        if self.path == "/":
            self.answer(302, "text/html", b"", [("Location", "/index.html")])
        elif self.path == "/tls":
            self.answer(302, "text/html", b"", [("Location", self.redirect_to)])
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


SEEN = []               # (scheme, path) of every request the servers got


class Secure(Handler):
    def do_GET(self):
        SEEN.append(("https", self.path))
        port = self.server.http_port
        if self.path == "/":
            self.answer(200, "text/html; charset=utf-8", (
                "<title>Secure page</title><h1 align=center>Hello over TLS</h1>"
                "<p align=center>Encrypted, and the certificate was checked.</p><hr>"
                "<center><img src=\"pic.png\" alt=\"secure picture\">"
                "<br><img src=\"http://10.0.2.2:%d/mixed.png\" alt=\"plain picture: not loaded\">"
                "</center><p><a href=\"/big\">a bigger page</a></p>" % port).encode())
        elif self.path == "/pic.png":
            self.answer(200, "image/png", png(160, 48, lambda x, y: (y * 5, x, 90)))
        elif self.path == "/big":
            self.answer(200, "text/html", b"<title>Big page</title>" + b"<p>sixty-four bytes of text, "
                        b"repeated until it is large</p>\n" * 3000, [("Transfer-Encoding", "chunked")])
        elif self.path == "/slow":
            time.sleep(8)
            self.answer(200, "text/html", b"<title>Slow secure page</title>late")
        elif self.path == "/down":
            self.answer(302, "text/html", b"", [("Location", "http://10.0.2.2:%d/second.html" % port)])
        else:
            self.answer(404, "text/html", b"<h1>404</h1>")


def secure_server(cert, http_port, minimum=None, maximum=None):
    warnings.filterwarnings("ignore", category=DeprecationWarning)     # the TLS 1.1 server
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    if maximum == ssl.TLSVersion.TLSv1_1:
        ctx.set_ciphers("DEFAULT:@SECLEVEL=0")
    if minimum:
        ctx.minimum_version = minimum
    if maximum:
        ctx.maximum_version = maximum
    ctx.load_cert_chain(*cert)

    class Server(http.server.ThreadingHTTPServer):
        def handle_error(self, request, client_address):
            pass                                                # refused handshakes are the point

    server = Server(("127.0.0.1", 0), Secure)
    server.socket = ctx.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
    server.http_port = http_port
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return "https://10.0.2.2:%d" % server.server_port


def machine(tmp, kernel, modules, append, extra=()):
    disk = os.path.join(tmp, "disk%d.img" % len(os.listdir(tmp)))
    with open(disk, "wb") as f:
        f.truncate(1024 * 1024)
    return e2e.Machine(kernel, disk, append,
                       ("-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0",
                        "-initrd", ",".join(modules), *extra))


def finish(m, pointer=None):
    text = m.log.decode(errors="replace")
    files = tuple(map(int, re.search(r"\[desk\] icon files (\d+) (\d+)", text).groups()))
    start = tuple(map(int, re.search(r"\[desk\] title \d+ \d+ pointer (\d+) (\d+)", text).groups()))
    m.click_at(pointer or start, files)                 # the shell takes the keyboard back
    time.sleep(1)
    m.send("poweroff" + e2e.ENTER)
    rc, log = m.finish()
    assert "panic" not in log.lower(), "kernel panic"
    return log


def https_tests(kernel, user_tar, http_url, http_port, shot):
    with tempfile.TemporaryDirectory() as tmp:
        ca, other = tls_testca.CA(tmp, "trusted"), tls_testca.CA(tmp, "other")
        good = ca.issue("good", "IP:10.0.2.2")
        v12 = secure_server(good, http_port, maximum=ssl.TLSVersion.TLSv1_2)
        v13 = secure_server(good, http_port, minimum=ssl.TLSVersion.TLSv1_3)
        bad = {
            "belongs to a different host name": secure_server(ca.issue("name", "DNS:other.test"), http_port),
            "has expired": secure_server(ca.issue("old", "IP:10.0.2.2", start=1577836800, end=1609459200),
                                         http_port),
            "does not trust": secure_server(other.issue("stranger", "IP:10.0.2.2"), http_port),
            "TLS handshake with the server failed": secure_server(good, http_port, ssl.TLSVersion.TLSv1,
                                                    ssl.TLSVersion.TLSv1_1),
        }
        trust = os.path.join(tmp, "testca.tar")
        ca.module(trust, os.path.join(os.path.dirname(kernel), "webtls", "ca.der"))
        modules = [trust, user_tar]                             # the first module wins

        SEEN.clear()
        Handler.redirect_to = v13 + "/"
        m = machine(tmp, kernel, modules, "setup=off browse=%s/tls" % http_url,
                    ("-device", "virtio-rng-pci"))
        try:
            m.wait("[entropy] seeded from virtio-rng")
            m.wait("[browser] loaded: status 200", 180)         # redirected, over TLS 1.3
            m.wait("unencrypted images on a secure page were not loaded", 120)
            time.sleep(2)
            if shot:
                screenshot(m, shot)
            assert ("https", "/pic.png") in SEEN, SEEN
            assert ("http", "/mixed.png") not in SEEN, "mixed content was fetched"

            def go(address, marker, timeout=120):
                m.send("g" + address + e2e.ENTER)
                m.wait("[browser] open " + address)
                m.wait(marker, timeout)

            go(v12 + "/", "[browser] loaded: status 200")       # TLS 1.2
            time.sleep(3)
            go(v13 + "/big", "[browser] loaded: status 200, 180", 180)
            # A stalled secure page: the desktop goes on, and memory with the helper alive.
            text = m.log.decode(errors="replace")
            files = tuple(map(int, re.search(r"\[desk\] icon files (\d+) (\d+)", text).groups()))
            pointer = tuple(map(int, re.search(r"\[desk\] title \d+ \d+ pointer (\d+) (\d+)", text).groups()))
            go(v13 + "/slow", "")
            time.sleep(4)
            started = time.time()
            m.click_at(pointer, files)                          # the shell takes the keyboard
            m.wait("[desk] window open files", 4)
            assert time.time() - started < 5
            m.wait("msh:/>")
            m.send("free" + e2e.ENTER)
            m.wait("boot module")
            m.wait("msh:/>")
            during = m.log.decode(errors="replace")
            m.wait("[browser] loaded: status 200", 60)
            m.send("browser " + v13 + "/down" + e2e.ENTER)
            m.wait("refused", 120)
            assert ("http", "/second.html") not in SEEN, "https was downgraded"
            for why, url in bad.items():
                go(url + "/", why)
            assert sum(path == "/" for _, path in SEEN) == 2, "a request went over a bad certificate: %s" % SEEN
            finish(m, files)
        finally:
            if m.proc.poll() is None:
                m.proc.kill()
        for line in re.findall(r"^\[mem\] (?:programs|RAM:|kernel footprint).*$", during, re.M)[-3:]:
            print("browser-test:   during https: " + line.strip())

        # RDRAND instead of virtio-rng; then no source at all.
        for extra, marker, want in (
                (("-cpu", "qemu64,+rdrand"), "[entropy] seeded from rdrand", "[browser] loaded: status 200"),
                ((), "[entropy] no hardware source", "no trustworthy random number source")):
            SEEN.clear()
            m = machine(tmp, kernel, modules, "setup=off browse=%s/" % v13, extra)
            try:
                m.wait(marker)
                m.wait(want, 180)
                finish(m)
            finally:
                if m.proc.poll() is None:
                    m.proc.kill()
            assert bool(SEEN) == bool(extra), SEEN
    print("browser-test: https   PASS  (redirect, TLS 1.2 and 1.3, mixed content, wrong host, expired, "
          "untrusted, TLS 1.1, downgrade, virtio-rng, RDRAND, no entropy)")


def main():
    kernel, user_tar = sys.argv[1], sys.argv[2]
    shot = sys.argv[3] if len(sys.argv) > 3 else None
    https_shot = sys.argv[4] if len(sys.argv) > 4 else None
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
            m.send("browser " + url + "/missing" + e2e.ENTER)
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
    print("browser-test: 64 MiB  PASS  (redirect, chunked page, PNG, link click, back, desktop "
          "usable while loading)")
    https_tests(kernel, user_tar, url, server.server_port, https_shot)
    server.shutdown()


if __name__ == "__main__":
    main()
