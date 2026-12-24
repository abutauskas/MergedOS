#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""PEM certificate bundle to concatenated DER, what webtls reads.

  tools/ca_bundle.py <bundle.pem> <out.der>
"""
import re
import ssl
import sys


def main():
    with open(sys.argv[1], encoding="ascii", errors="replace") as f:
        pems = re.findall(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", f.read(), re.S)
    if not pems:
        sys.exit("ca_bundle: no certificates in " + sys.argv[1])
    with open(sys.argv[2], "wb") as f:
        for pem in pems:
            f.write(ssl.PEM_cert_to_DER_cert(pem))


if __name__ == "__main__":
    main()
