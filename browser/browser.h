/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_BROWSER_H
#define MERGEDOS_BROWSER_H

/*
 * Pocket Web: a one-tab HTML browser for small machines (docs/BROWSER.md).
 *
 * html.c turns bytes into a flat token stream, layout.c turns tokens into
 * positioned boxes, http.c parses URLs, HTTP and DNS messages, fetch.c drives
 * one request over the network stack without ever blocking, and browser.c is
 * the window: toolbar, history, scrolling, links.
 *
 * Portable and allocation-free: everything lives in one arena the host gives
 * br_init(), all sizes are fixed below, and nothing recurses. Page content is
 * hostile input: every limit ends in truncation or an error page.
 */
#include <mergedos/compat.h>
#include "kernel/net/net.h"

#define BR_URL_MAX     512
#define BR_BODY_MAX    (256 * 1024)     /* one response, compressed image included */
#define BR_TEXT_MAX    (192 * 1024)     /* decoded text, hrefs and alt strings     */
#define BR_TOKS_MAX    12000
#define BR_BOXES_MAX   12000
#define BR_LINKS_MAX   768
#define BR_IMAGES_MAX  12
#define BR_PIXELS_MAX  (768 * 1024)     /* RGB bytes of all images together        */
#define BR_SCRATCH_MAX (768 * 1024)     /* PNG inflate                             */
#define BR_TABLE_DEPTH 4
#define BR_COLS_MAX    12
#define BR_HISTORY     24
#define BR_REDIRECTS   5

/* ---- documents (html.c) ---------------------------------------------------- */
enum br_tok_type {
	BT_TEXT, BT_BREAK, BT_BLOCK, BT_HR, BT_IMG, BT_TABLE, BT_ROW, BT_CELL, BT_TABLE_END
};
#define BS_BOLD   0x01
#define BS_UNDER  0x02
#define BS_PRE    0x04
#define BS_SPACE  0x08          /* white space precedes this word */
#define BS_GAP    0x10          /* BT_BLOCK: leave a blank half line */
#define BR_COLOR_NONE 0xFF000000u

struct br_tok {
	u8 type, style;
	u8 size;                /* 0 body text, 1 small heading, 2 large heading */
	u8 align;               /* 0 left, 1 centre, 2 right */
	u8 indent;              /* list / quote depth */
	u8 aux;                 /* BT_CELL: columns spanned; BT_TABLE: border */
	u16 link;               /* 1 + index into links, 0 none */
	u32 off;                /* BT_TEXT: offset in text; BT_IMG: image index */
	u16 len;
	u32 color;              /* BR_COLOR_NONE: page default */
};

struct br_image {
	u32 src, alt;           /* NUL-terminated strings in text[] */
	u16 w, h;               /* decoded size; 0 until loaded */
	u32 pix;                /* offset into the pixel pool */
	u8 failed;
};

struct br_doc {
	struct br_tok *tok;
	char *text;
	u32 ntok, ntext;
	u32 links[BR_LINKS_MAX];        /* offsets of NUL-terminated hrefs */
	u32 nlinks;
	struct br_image img[BR_IMAGES_MAX];
	u32 nimg;
	char title[80];
	u32 bg, fg, linkc;              /* BR_COLOR_NONE: default */
	bool truncated;
};

/* Parse `len` bytes of HTML (latin1: the server said so) into d (tok and text
 * already point at BR_TOKS_MAX tokens and BR_TEXT_MAX bytes). */
void br_parse_html(struct br_doc *d, const u8 *s, size_t len, bool latin1);
/* The same for a plain text file: one preformatted block. */
void br_parse_text(struct br_doc *d, const u8 *s, size_t len, bool latin1);

/* ---- layout (layout.c) ------------------------------------------------------ */
enum br_box_kind { BB_TEXT, BB_FILL, BB_IMG };
struct br_box {
	int x, y;
	u16 w, h;
	u8 kind, scale, style, img;
	u32 color, off;
	u16 len, link;
};

struct br_layout {
	struct br_box *box;
	u32 nbox;
	int width, height;
	bool truncated;
};

/* Lay the document out `width` pixels wide with body text at `scale` (1 or 2). */
void br_layout(struct br_layout *l, const struct br_doc *d, int width, int scale);

/* ---- URLs, HTTP, DNS (http.c) ------------------------------------------------ */
enum br_scheme { BR_HTTP, BR_HTTPS, BR_FILE, BR_ABOUT, BR_OTHER };
struct br_url {
	enum br_scheme scheme;
	char host[128];
	u16 port;
	char path[BR_URL_MAX];          /* starts with '/', query kept, no fragment */
};

/* Parse `in`, relative to `base` (may be NULL). 0, or -MERR_INVAL / -MERR_RANGE. */
int br_url_parse(struct br_url *u, const struct br_url *base, const char *in);
/* The canonical spelling ("http://host/path"). */
void br_url_format(const struct br_url *u, char *out, size_t cap);

struct br_resp {
	u8 state;
	int status;
	bool chunked, have_len, done, truncated, latin1;
	const char *error;              /* set: the response is unusable */
	u64 left;                       /* bytes of the body / current chunk */
	char ctype[48];
	char location[BR_URL_MAX];
	char line[1024];
	u32 linelen, header_bytes;
	u8 *body;
	u32 cap, len;
};

void br_resp_init(struct br_resp *r, u8 *body, u32 cap);
void br_resp_feed(struct br_resp *r, const u8 *data, size_t n);
void br_resp_eof(struct br_resp *r);
int  br_http_request(const struct br_url *u, char *out, size_t cap);    /* length */

/* A/IN query; returns its length or -1. Reply: 0 and *ip, or -1. */
int br_dns_query(u8 *out, size_t cap, u16 id, const char *name);
int br_dns_reply(const u8 *r, size_t len, u16 id, u32 *ip);
bool br_parse_ip(const char *s, u32 *ip);

/* ---- one HTTP GET over the stack (fetch.c) ------------------------------------ */
struct br_net {
	struct nstack *ns;                      /* NULL: no networking */
	void *ctx;
	void (*lock)(void *ctx);                /* around every stack call */
	void (*unlock)(void *ctx);
	void (*start)(void *ctx);               /* bring the adapter up, without waiting */
	/*
	 * One TLS connection, which verifies the certificate against `host` and
	 * sends `request`. NULL: no TLS here. secure_open returns why it cannot,
	 * or NULL; secure_read returns bytes of webtls.h frames, -MERR_AGAIN, or
	 * 0 when there will be no more. Not under lock().
	 */
	const char *(*secure_open)(void *ctx, u32 ip, u16 port, const char *host, const char *request);
	long (*secure_read)(void *ctx, u8 *buf, size_t cap);
	void (*secure_close)(void *ctx);
};

enum br_fetch_state { BF_IDLE, BF_NET, BF_DNS, BF_CONNECT, BF_SEND, BF_RECV, BF_SECURE, BF_DONE, BF_ERROR };
struct br_fetch {
	const struct br_net *net;
	enum br_fetch_state state;
	struct br_url url;                      /* after redirects */
	struct br_resp resp;
	struct nsock *sock;
	u32 ip;
	u16 dns_id;
	u64 start, deadline, retry;
	int redirects;
	char req[BR_URL_MAX + 320];
	u32 req_len, req_sent;
	const char *error;
	u8 in[2048];                            /* receive buffer (small stacks) */
	bool secure;                            /* a secure_open() to close      */
	u8 head[3];                             /* the webtls.h frame being read */
	u32 nhead, left, nmsg;
	char msg[120];                          /* the helper's error text       */
};

void br_fetch_start(struct br_fetch *f, const struct br_net *net, const struct br_url *u,
		    u8 *buf, u32 cap, u64 now);
enum br_fetch_state br_fetch_pump(struct br_fetch *f, u64 now);  /* never blocks */
void br_fetch_cancel(struct br_fetch *f);

/* ---- the window (browser.c) --------------------------------------------------- */
struct br_canvas {
	void *ctx;
	void (*fill)(void *ctx, int x, int y, int w, int h, u32 rgb);
	void (*text)(void *ctx, int x, int y, const char *s, u32 rgb, int scale);
	void (*image)(void *ctx, int x, int y, int w, int h, const u8 *rgb, int iw, int ih);
};

struct br_host {
	struct br_net net;
	void *ctx;
	/* Copy up to cap bytes of a local file; *len is its full size. */
	bool (*read_file)(void *ctx, const char *path, u8 *buf, size_t cap, size_t *len);
	void (*log)(void *ctx, const char *msg);        /* may be NULL */
};

struct browser;
#define BR_ARENA_SIZE (BR_BODY_MAX + BR_TEXT_MAX + BR_TOKS_MAX * sizeof(struct br_tok) + \
		       BR_BOXES_MAX * sizeof(struct br_box) + BR_PIXELS_MAX + \
		       BR_SCRATCH_MAX + 64 * 1024)

/* mem: BR_ARENA_SIZE bytes, 16-aligned. */
struct browser *br_init(void *mem, size_t size, const struct br_host *host, int scale);
void br_close(struct browser *b);                       /* drop connections */
void br_go(struct browser *b, const char *address);     /* a new history entry */
void br_back(struct browser *b);
void br_forward(struct browser *b);
void br_reload(struct browser *b);
/* Advance loading; true if the window needs repainting. */
bool br_pump(struct browser *b, u64 now);
void br_paint(struct browser *b, const struct br_canvas *c, int x, int y, int w, int h);
/* Coordinates relative to the window content. True: repaint. */
bool br_click(struct browser *b, int x, int y);
bool br_key(struct browser *b, int key);        /* ASCII or UI_KEY_* */
const char *br_title(const struct browser *b);
const char *br_url(const struct browser *b);
bool br_loading(const struct browser *b);
const struct br_doc *br_document(const struct browser *b);
const struct br_layout *br_page_layout(const struct browser *b);
int  br_scroll(const struct browser *b);
/* Centre of the first visible link, relative to the window content. */
bool br_first_link(const struct browser *b, int *x, int *y);

#endif /* MERGEDOS_BROWSER_H */
