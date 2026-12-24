#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Throwaway certificates for browser-test.py, made with the openssl command.

Nothing here is ever shipped: the test hands the machine its CA as an extra
boot module that shadows /usr/share/webtls/ca.der for that run only.
"""
import os
import ssl
import subprocess
import tarfile
import time

CONFIG = """[ca]
default_ca = test
[test]
database = {d}/index.txt
new_certs_dir = {d}
serial = {d}/serial
default_md = sha256
policy = any
unique_subject = no
[any]
commonName = supplied
"""


def run(*args):
    subprocess.run(["openssl", *args], check=True, capture_output=True)


def stamp(t):
    return time.strftime("%Y%m%d%H%M%SZ", time.gmtime(t))


class CA:
    def __init__(self, tmp, name):
        self.d = os.path.join(tmp, name)
        os.mkdir(self.d)
        for f, text in (("index.txt", ""), ("serial", "01\n"), ("ca.cnf", CONFIG.format(d=self.d))):
            with open(os.path.join(self.d, f), "w") as out:
                out.write(text)
        self.key, self.crt = self.d + "/ca.key", self.d + "/ca.crt"
        run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", self.key, "-out", self.crt,
            "-days", "30", "-subj", "/CN=MergedOS test " + name,
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign")

    def issue(self, name, san, start=None, end=None):
        """A server certificate (ECDSA); returns (certificate file, key file)."""
        base = os.path.join(self.d, name)
        now = time.time()
        with open(base + ".ext", "w") as f:
            f.write("subjectAltName=%s\nbasicConstraints=CA:FALSE\nextendedKeyUsage=serverAuth\n" % san)
        run("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
            "-keyout", base + ".key", "-out", base + ".csr", "-subj", "/CN=" + name)
        run("ca", "-batch", "-config", self.d + "/ca.cnf", "-cert", self.crt, "-keyfile", self.key,
            "-startdate", stamp(start or now - 86400), "-enddate", stamp(end or now + 7 * 86400),
            "-extfile", base + ".ext", "-in", base + ".csr", "-out", base + ".crt", "-notext")
        return base + ".crt", base + ".key"

    def module(self, path, shipped):
        """A boot module for one test run: the shipped bundle plus this CA, so
        that the machine parses (and pays for) as many anchors as usual."""
        der = self.d + "/ca.der"
        with open(self.crt) as f, open(shipped, "rb") as base, open(der, "wb") as out:
            out.write(base.read() + ssl.PEM_cert_to_DER_cert(f.read()))
        with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT) as tar:
            tar.add(der, "usr/share/webtls/ca.der")
