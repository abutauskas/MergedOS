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
type an `http://` address or a file path, press Enter. Click links. Arrows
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
- `http://` with redirects (5 at most), chunked and length-delimited bodies,
  DNS A records; local files.

Not supported: `https://` (a message says so; there is no TLS and MergedOS
does not write its own cryptography), JavaScript, CSS, forms, cookies,
compressed responses, GIF/JPEG, `#fragments`, IPv6, `rowspan`.

## Design

| File | Role |
| --- | --- |
| `browser/html.c` | bytes to a flat token stream; no tree, no recursion |
| `browser/layout.c` | tokens to positioned boxes |
| `browser/http.c` | URLs, HTTP responses, DNS messages |
| `browser/fetch.c` | one GET as a non-blocking state machine over `kernel/net` |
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
the window against a server on loopback, malformed and random input).
`make test-browser` boots a 64 MiB QEMU machine against an HTTP server on the
host; `BROWSER_SHOT=file.png` saves a screenshot.
