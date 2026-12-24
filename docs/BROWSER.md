# Pocket Web

A one-tab, 1990s-style web browser for small machines, with its own engine.
Written from scratch; no third-party browser code. It is the default browser
on a machine with about 64 MiB of RAM (`de_default_browser()`); no full
browser is shipped yet, so it also stands in on larger ones.

Open it with the globe-page launcher on the desktop, `browser [address]` (or
`web`) in the shell, or `browse=<address>` on the kernel command line. It needs
the graphical desktop.

## Using it

Buttons: back, forward, reload, home. Click the address bar (or press `g`),
type an `http://` or `https://` address or a file path, press Enter. Click links. Arrows
and space scroll, `b` pages up, a click on the scroll bar pages, Backspace or
Left goes back, `r` reloads. While its window is on top it takes the keyboard
(Ctrl-C still reaches the shell).

## What it understands

- HTML: headings, paragraphs, line breaks, rules, `div`/`center`, lists
  (nested, numbered, definition), block quotes, `pre`, links, tables (nested
  up to 4, `colspan`, `border`), bold, underline, `font color`, `body`
  colours, `align`, entities, PNG and BMP images. Scripts and style sheets are
  skipped. There is no italic (the 5x7 font has none).
- UTF-8 and Latin-1; the font covers ASCII and Latin-1, other characters show
  as a box.
- Plain text files and lone images.
- `http://` and `https://` with redirects (5 at most), chunked and
  length-delimited bodies, DNS A records; local files.

Not supported: JavaScript, CSS, forms, cookies,
compressed responses, GIF/JPEG, `#fragments`, IPv6, `rowspan`.

## https

The browser does not implement TLS. For each https request it looks up the
address and starts `/bin/webtls` (`src/webtls/`), a static program in ring 3
built on Mbed TLS 3.6.8. That process connects, does the handshake, checks
the certificate, sends the request and writes the decrypted reply into a pipe;
it parses everything the server sends at the TLS layer, certificates
included. The kernel parses the HTTP and HTML inside, as it does for http.

- TLS 1.2 and 1.3 only; ephemeral elliptic-curve key exchange; AES-GCM or
  ChaCha20-Poly1305.
- The certificate chain must end in a CA from the build host's
  `ca-certificates` bundle, name the host (or IP address) and be in date by the
  machine's CMOS clock, which is read as UTC. There is no way to continue past
  a failure, and no option to turn a check off.
- An https page is never redirected to http, and its http images are not
  loaded. Following a link to http is allowed; the address bar shows it.
- Randomness: the kernel runs HMAC_DRBG (SP 800-90A, SHA-256) seeded from
  RDSEED, RDRAND and virtio-rng. With none of them the boot log says so and
  https is refused. QEMU's default CPU has neither instruction: `make run` adds
  `-device virtio-rng-pci`. `getrandom`, `/dev/urandom` and `AT_RANDOM` come
  from the same generator.
- `webtls` and the CA list are in the `user.tar` boot module. A boot without
  it, or a build without `musl-gcc` or the Mbed TLS download, says https is not
  available.

Memory: about 310 KiB more in the boot module (program 190 KiB, CA list 120
KiB). A connection uses about 900 KiB while it runs, all returned afterwards;
idle use is unchanged apart from the module.

Not there: certificate revocation checks (CRL/OCSP), certificate transparency,
HSTS, session resumption (every image is a new handshake), client
certificates, proxies, `TLS_AES_128_CCM` and static-RSA servers. The CA list
is as old as the build. An address typed without a scheme is tried as http.

## Design

| File | Role |
| --- | --- |
| `browser/html.c` | bytes to a flat token stream; no tree, no recursion |
| `browser/layout.c` | tokens to positioned boxes |
| `browser/http.c` | URLs, HTTP responses, DNS messages |
| `browser/fetch.c` | one GET as a non-blocking state machine over `kernel/net`, or over the TLS helper |
| `src/webtls/webtls.c` | the TLS helper process; `webtls.h` is its pipe format |
| `kernel/entropy.c`, `installer/drbg.c`, `kernel/rtc.c` | random numbers and the clock |
| `browser/browser.c` | the window: toolbar, history, scrolling, links |
| `kernel/deskweb.c` | memory, files, keys and drawing on the desktop |

Everything in `browser/` is portable and allocation-free. The desktop thread
pumps the loader every 20 ms, so a slow server does not stop the desktop.

## Limits

Page content is treated as hostile. One arena of about 3 MiB is taken when the
window opens and returned when it closes: 256 KiB per response, 192 KiB of
text, 12000 tokens and boxes, 768 links, 12 images sharing 768 KiB of pixels.
A larger page is cut off with a note in the status line. A page from the
network cannot link to or embed local files.

## Tests

`make test-host` runs `tests/test_browser.c` under ASan/UBSan (parsers, layout,
the window against a server on loopback, a scripted TLS helper, the DRBG,
malformed and random input). `make test-browser` boots 64 MiB QEMU machines
against HTTP and HTTPS servers on the host, with certificates from a throwaway
CA that only that run trusts (`tools/tls_testca.py`, needs `openssl`);
`BROWSER_SHOT=file.png` and `HTTPS_SHOT=file.png` save screenshots.
