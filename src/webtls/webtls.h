/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_WEBTLS_H
#define MERGEDOS_WEBTLS_H

/*
 * What the ring-3 TLS helper (webtls.c) writes to its standard output, read
 * by the browser (browser/fetch.c): frames of a type byte, a 16-bit
 * little-endian length and that many bytes.
 */
#define WEBTLS_DATA   'D'       /* decrypted bytes from the server           */
#define WEBTLS_CLOSED 'C'       /* the server ended the TLS session properly */
#define WEBTLS_ERROR  'E'       /* why the connection failed, as text        */
#define WEBTLS_MAX    2048

#endif /* MERGEDOS_WEBTLS_H */
