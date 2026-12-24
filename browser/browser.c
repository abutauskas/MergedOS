/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The one window: back, forward, reload, home, an address bar, the page with
 * a scroll bar and a status line. Loading is driven by br_pump().
 */
#include "browser/browser.h"
#include "filetype/filetype.h"
#include "ui/ui.h"

#define COL_BAR    0xC9D3CD
#define COL_EDGE   0x5B6B64
#define COL_INK    0x14201C
#define COL_OFF    0x8A9892
#define COL_PAGE   0xFFFDF7
#define COL_LINK   0x0B57A4

enum { BTN_BACK, BTN_FORWARD, BTN_RELOAD, BTN_HOME, BTN_COUNT };

struct entry {
	char url[BR_URL_MAX];
	int scroll;
};

struct browser {
	struct br_host host;
	int scale;
	u8 *body, *pixels, *scratch;
	struct br_doc doc;
	struct br_layout lay;
	struct br_fetch fetch;
	struct br_url base;             /* of the page shown */
	struct entry hist[BR_HISTORY];
	int nhist, pos;
	char addr[BR_URL_MAX];          /* address bar text */
	bool editing, fresh;
	char status[96];
	enum { LOAD_NONE, LOAD_PAGE, LOAD_IMAGE } loading;
	u32 image;                      /* next image to load */
	u32 pix_used;
	bool refused_images;             /* http images on an https page */
	int scroll, width, height;      /* window content size at the last paint */
	bool dirty, want_scroll;
	int pending_scroll;
	u64 now;
};

static const char home_page[] =
	"<title>Pocket Web</title><h1 align=center>Pocket Web</h1>"
	"<p align=center>A small browser for small machines.</p><hr>"
	"<p>Click the address bar (or press <b>g</b>), type an address and press Enter:</p>"
	"<ul><li><tt>http://</tt> and <tt>https://</tt> addresses<li>a file path, such as <tt>/home/samples/sample.png</tt></ul>"
	"<p>Keys: arrows and space scroll, <b>b</b> pages up, Backspace goes back, <b>r</b> reloads.</p>"
	"<p><font color=gray>There is no JavaScript and there are no style sheets.</font></p>";

static void say(struct browser *b, const char *msg)
{
	if (b->host.log)
		b->host.log(b->host.ctx, msg);
}

struct browser *br_init(void *mem, size_t size, const struct br_host *host, int scale)
{
	u8 *p = mem;
	struct browser *b = mem;

	if (size < BR_ARENA_SIZE || sizeof(*b) > 64 * 1024)
		return NULL;
	memset(b, 0, sizeof(*b));
	p += 64 * 1024;
	b->doc.tok = (struct br_tok *)(void *)p;
	p += BR_TOKS_MAX * sizeof(struct br_tok);
	b->lay.box = (struct br_box *)(void *)p;
	p += BR_BOXES_MAX * sizeof(struct br_box);
	b->doc.text = (char *)p;
	p += BR_TEXT_MAX;
	b->body = p;
	p += BR_BODY_MAX;
	b->pixels = p;
	p += BR_PIXELS_MAX;
	b->scratch = p;
	b->host = *host;
	b->scale = scale < 1 ? 1 : scale > 2 ? 2 : scale;
	b->pos = -1;
	b->width = 640;
	b->height = 480;
	b->doc.bg = b->doc.fg = b->doc.linkc = BR_COLOR_NONE;
	b->dirty = true;
	return b;
}

void br_close(struct browser *b)
{
	br_fetch_cancel(&b->fetch);
	b->loading = LOAD_NONE;
}

/* ---- loading ------------------------------------------------------------------ */

static int bar_h(const struct browser *b)
{
	return 12 * b->scale + 10;
}

static int status_h(const struct browser *b)
{
	return 10 * b->scale;
}

static int scrollbar_w(const struct browser *b)
{
	return 8 * b->scale + 2;
}

static int view_h(const struct browser *b)
{
	return MOS_MAX(1, b->height - bar_h(b) - status_h(b));
}

static void clamp_scroll(struct browser *b)
{
	b->scroll = MOS_MAX(0, MOS_MIN(b->scroll, b->lay.height - view_h(b)));
}

static void relayout(struct browser *b)
{
	br_layout(&b->lay, &b->doc, MOS_MAX(64, b->width - scrollbar_w(b)), b->scale);
	if (b->want_scroll && b->lay.height - view_h(b) >= b->pending_scroll) {
		b->scroll = b->pending_scroll;
		b->want_scroll = false;
	}
	clamp_scroll(b);
}

static void show_status(struct browser *b, const char *text)
{
	mos_strlcpy(b->status, text, sizeof(b->status));
	b->dirty = true;
}

static void escape(char *out, size_t cap, const char *s)
{
	size_t n = 0;

	for (; *s && n + 8 < cap; s++) {
		const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : NULL;

		if (e) {
			mos_strlcpy(out + n, e, cap - n);
			n += strlen(e);
		} else {
			out[n++] = *s;
		}
	}
	out[n] = '\0';
}

static void show_html(struct browser *b, const char *html, size_t len)
{
	br_parse_html(&b->doc, (const u8 *)html, len, false);
	b->pix_used = 0;
	b->image = 0;
	b->scroll = 0;
	relayout(b);
}

static void show_error(struct browser *b, const char *heading, const char *why)
{
	char url[BR_URL_MAX + 64], html[BR_URL_MAX + 512], line[128];

	escape(url, sizeof(url), br_url(b));
	mos_snprintf(html, sizeof(html),
		     "<title>%s</title><h2>%s</h2><p>%s</p><p><tt>%s</tt></p>"
		     "<hr><p>Press <b>r</b> to try again or Backspace to go back.</p>",
		     heading, heading, why, url);
	show_html(b, html, strlen(html));
	b->loading = LOAD_NONE;
	mos_snprintf(line, sizeof(line), "error: %s", why);
	say(b, line);
	show_status(b, heading);
}

static bool is_image(const u8 *p, size_t n)
{
	return (n >= 8 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)) || (n >= 2 && p[0] == 'B' && p[1] == 'M');
}

static bool looks_html(const u8 *p, size_t n)
{
	size_t i = 0;

	if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3))
		i = 3;
	while (i < n && i < 512 && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n'))
		i++;
	return i < n && p[i] == '<';
}

/* Decode an image into the pool; false if it cannot be shown. */
static bool decode_image(struct browser *b, struct br_image *im, const u8 *data, size_t len)
{
	struct ft_image out;

	if (ft_image_decode(data, len, b->pixels + b->pix_used, BR_PIXELS_MAX - b->pix_used,
			    b->scratch, BR_SCRATCH_MAX, &out) || out.w > 0x7FFF || out.h > 0x7FFF)
		return false;
	im->w = (u16)out.w;
	im->h = (u16)out.h;
	im->pix = b->pix_used;
	b->pix_used += out.w * out.h * 3;
	return true;
}

/* The page's bytes are here: parse and lay them out. */
static void render(struct browser *b, const u8 *data, size_t len, const char *ctype, bool latin1,
		   bool truncated, int status)
{
	const char *path = b->base.path;
	const size_t pl = strlen(path);
	const bool html_name = (pl > 5 && !mos_strcasecmp(path + pl - 5, ".html")) ||
			       (pl > 4 && !mos_strcasecmp(path + pl - 4, ".htm"));
	char line[96];

	b->pix_used = 0;
	b->image = 0;
	b->refused_images = false;
	if (is_image(data, len)) {
		static const char img[] = "<center><img src=x alt=\"image\"></center>";

		br_parse_html(&b->doc, (const u8 *)img, sizeof(img) - 1, false);
		if (b->doc.nimg && !decode_image(b, &b->doc.img[0], data, len)) {
			show_error(b, "Cannot show this image", "It is damaged or too large.");
			return;
		}
		b->image = b->doc.nimg;         /* already loaded */
	} else if (!strcmp(ctype, "text/html") || !strcmp(ctype, "application/xhtml+xml") ||
		   (!*ctype && (html_name || looks_html(data, len)))) {
		br_parse_html(&b->doc, data, len, latin1);
	} else if (!strncmp(ctype, "text/", 5) || (!*ctype && ft_is_text(data, len))) {
		br_parse_text(&b->doc, data, len, latin1);
	} else {
		show_error(b, "Cannot show this file", "This kind of file is not a page, text or a PNG/BMP image.");
		return;
	}
	b->scroll = 0;
	relayout(b);
	mos_snprintf(line, sizeof(line), "loaded: status %d, %u bytes, %u links, %u images, %u boxes",
		     status, (unsigned)len, b->doc.nlinks, b->doc.nimg, b->lay.nbox);
	say(b, line);
	if (truncated || b->doc.truncated || b->lay.truncated)
		show_status(b, "Page too large: only the beginning is shown.");
	else if (status >= 400)
		show_status(b, "The server answered with an error.");
	else
		show_status(b, "Done.");
	b->loading = b->image < b->doc.nimg ? LOAD_IMAGE : LOAD_NONE;
}

static void set_url(struct browser *b, const struct br_url *u)
{
	b->base = *u;
	if (b->pos >= 0)
		br_url_format(u, b->hist[b->pos].url, BR_URL_MAX);
	if (!b->editing)
		mos_strlcpy(b->addr, b->hist[b->pos].url, sizeof(b->addr));
}

/* Into the body buffer (no transfer is running whenever this is called). */
static bool read_local(struct browser *b, const struct br_url *u, size_t *len)
{
	return b->host.read_file && b->host.read_file(b->host.ctx, u->path, b->body, BR_BODY_MAX, len);
}

/* Load the current history entry. */
static void load(struct browser *b)
{
	struct br_url u;
	size_t len;
	char line[BR_URL_MAX + 16];

	br_fetch_cancel(&b->fetch);
	b->loading = LOAD_NONE;
	b->editing = false;
	b->dirty = true;
	mos_strlcpy(b->addr, br_url(b), sizeof(b->addr));
	mos_snprintf(line, sizeof(line), "open %s", br_url(b));
	say(b, line);
	if (br_url_parse(&u, NULL, br_url(b))) {
		show_error(b, "Bad address", "This address is not understood.");
		return;
	}
	/* A web page's base is set when it arrives: until then the old page's links stand. */
	if (u.scheme != BR_HTTP && u.scheme != BR_HTTPS)
		b->base = u;
	switch (u.scheme) {
	case BR_ABOUT:
		render(b, (const u8 *)home_page, sizeof(home_page) - 1, "text/html", false, false, 200);
		break;
	case BR_FILE:
		if (read_local(b, &u, &len))
			render(b, b->body, MOS_MIN(len, (size_t)BR_BODY_MAX), "", false, len > BR_BODY_MAX, 200);
		else
			show_error(b, "File not found", "There is no such file on this computer.");
		break;
	default:
		br_fetch_start(&b->fetch, &b->host.net, &u, b->body, BR_BODY_MAX, b->now);
		b->loading = LOAD_PAGE;
		show_status(b, "Loading...");
		break;
	}
}

static void push_history(struct browser *b, const char *url)
{
	if (b->pos >= 0)
		b->hist[b->pos].scroll = b->scroll;
	if (b->pos == BR_HISTORY - 1) {
		memmove(b->hist, b->hist + 1, (BR_HISTORY - 1) * sizeof(b->hist[0]));
		b->pos--;
	}
	b->pos++;
	b->nhist = b->pos + 1;
	b->hist[b->pos].scroll = 0;
	mos_strlcpy(b->hist[b->pos].url, url, BR_URL_MAX);
	b->want_scroll = false;
}

void br_go(struct browser *b, const char *address)
{
	char full[BR_URL_MAX];
	struct br_url u;

	while (*address == ' ')
		address++;
	if (*address == '/')
		mos_snprintf(full, sizeof(full), "file://%s", address);
	else if (br_url_parse(&u, NULL, address) || (u.scheme == BR_OTHER))
		mos_snprintf(full, sizeof(full), "http://%s", address);
	else
		mos_strlcpy(full, address, sizeof(full));
	if (!br_url_parse(&u, NULL, full))
		br_url_format(&u, full, sizeof(full));
	push_history(b, full);
	load(b);
}

static void go_history(struct browser *b, int to)
{
	if (to < 0 || to >= b->nhist)
		return;
	b->hist[b->pos].scroll = b->scroll;
	b->pos = to;
	b->pending_scroll = b->hist[to].scroll;
	b->want_scroll = b->pending_scroll > 0;
	load(b);
}

void br_back(struct browser *b)
{
	go_history(b, b->pos - 1);
}

void br_forward(struct browser *b)
{
	go_history(b, b->pos + 1);
}

void br_reload(struct browser *b)
{
	if (b->pos >= 0)
		go_history(b, b->pos);
}

static void follow(struct browser *b, const char *href)
{
	struct br_url u;
	char full[BR_URL_MAX];

	if (br_url_parse(&u, &b->base, href)) {
		show_status(b, "This link cannot be followed.");
		return;
	}
	/* A page from the network may not reach into local files. */
	if (u.scheme == BR_FILE && b->base.scheme != BR_FILE && b->base.scheme != BR_ABOUT) {
		show_status(b, "Web pages may not open local files.");
		return;
	}
	br_url_format(&u, full, sizeof(full));
	push_history(b, full);
	load(b);
}

/* Fetch the next image of the page, if there is one to start. */
static void next_image(struct browser *b)
{
	while (b->image < b->doc.nimg) {
		struct br_image *im = &b->doc.img[b->image];
		struct br_url u;
		size_t len;

		if (!br_url_parse(&u, &b->base, b->doc.text + im->src)) {
			/* A secure page loads nothing that can be read or changed on the way. */
			if (u.scheme == BR_HTTP && b->base.scheme == BR_HTTPS) {
				b->refused_images = true;
			} else if (u.scheme == BR_HTTP || u.scheme == BR_HTTPS) {
				br_fetch_start(&b->fetch, &b->host.net, &u, b->body, BR_BODY_MAX, b->now);
				return;
			}
			if (u.scheme == BR_FILE && b->base.scheme == BR_FILE && read_local(b, &u, &len) &&
			    len <= BR_BODY_MAX && decode_image(b, im, b->body, len)) {
				b->image++;
				relayout(b);
				b->dirty = true;
				return;                 /* one decode per step */
			}
		}
		im->failed = 1;
		b->image++;
	}
	if (b->refused_images) {
		b->refused_images = false;
		say(b, "unencrypted images on a secure page were not loaded");
		show_status(b, "Unencrypted (http) images were not loaded.");
	}
	b->loading = LOAD_NONE;
	b->dirty = true;
}

bool br_pump(struct browser *b, u64 now)
{
	struct br_fetch *f = &b->fetch;
	bool dirty;

	b->now = now;
	if (b->loading == LOAD_IMAGE && f->state == BF_IDLE) {
		next_image(b);
	} else if (b->loading != LOAD_NONE) {
		const enum br_fetch_state s = br_fetch_pump(f, now);

		if (b->loading == LOAD_PAGE && s >= BF_DONE) {
			const struct br_resp *r = &f->resp;

			set_url(b, &f->url);
			if (s == BF_DONE) {
				render(b, r->body, r->len, r->ctype, r->latin1, r->truncated, r->status);
			} else {
				show_error(b, f->url.scheme == BR_HTTPS ? "Secure connection failed" :
					   "Cannot load the page", f->error);
			}
			br_fetch_cancel(f);
		} else if (b->loading == LOAD_IMAGE && s >= BF_DONE) {
			struct br_image *im = &b->doc.img[b->image];

			if (s != BF_DONE || f->resp.status != 200 || f->resp.truncated ||
			    !decode_image(b, im, f->resp.body, f->resp.len))
				im->failed = 1;
			b->image++;
			br_fetch_cancel(f);
			relayout(b);
			b->dirty = true;
		}
	}
	dirty = b->dirty;
	b->dirty = false;
	return dirty;
}

/* ---- painting ------------------------------------------------------------------ */

const char *br_title(const struct browser *b)
{
	return b->doc.title[0] ? b->doc.title : NULL;
}

const char *br_url(const struct browser *b)
{
	return b->pos >= 0 ? b->hist[b->pos].url : "";
}

bool br_loading(const struct browser *b)
{
	return b->loading != LOAD_NONE;
}

const struct br_doc *br_document(const struct browser *b)
{
	return &b->doc;
}

const struct br_layout *br_page_layout(const struct browser *b)
{
	return &b->lay;
}

int br_scroll(const struct browser *b)
{
	return b->scroll;
}

bool br_first_link(const struct browser *b, int *x, int *y)
{
	for (u32 i = 0; i < b->lay.nbox; i++) {
		const struct br_box *bx = &b->lay.box[i];
		const int top = bx->y - b->scroll;

		if (bx->link && top >= 0 && top + bx->h <= view_h(b)) {
			*x = bx->x + bx->w / 2;
			*y = bar_h(b) + top + bx->h / 2;
			return true;
		}
	}
	return false;
}

static int button_x(const struct browser *b, int i)
{
	return 4 + i * (12 * b->scale + 12);
}

static void text_clipped(const struct br_canvas *c, int x, int y, const char *s, int cells,
			 u32 rgb, int scale, bool tail)
{
	char buf[240];
	int n = ui_text_cells(s), len = 0;

	for (; tail && n > cells; n--)
		(void)utf8_next(&s);
	for (int i = 0; *s && i < cells && len < (int)sizeof(buf) - 5; i++) {
		const char *q = s;

		(void)utf8_next(&s);
		memcpy(buf + len, q, (size_t)(s - q));
		len += (int)(s - q);
	}
	buf[len] = '\0';
	if (len)
		c->text(c->ctx, x, y, buf, rgb, scale);
}

static void paint_page(struct browser *b, const struct br_canvas *c, int x, int y, int w)
{
	const u32 fg = b->doc.fg != BR_COLOR_NONE ? b->doc.fg : COL_INK;
	const u32 bg = b->doc.bg != BR_COLOR_NONE ? b->doc.bg : COL_PAGE;
	const u32 link = b->doc.linkc != BR_COLOR_NONE ? b->doc.linkc : COL_LINK;
	const int vh = view_h(b);

	c->fill(c->ctx, x, y, w, vh, bg);
	for (u32 i = 0; i < b->lay.nbox; i++) {
		const struct br_box *bx = &b->lay.box[i];
		const int top = bx->y - b->scroll, px = x + bx->x, py = y + top;

		if (top + bx->h < 0 || top >= vh)
			continue;
		if (bx->kind == BB_FILL) {
			c->fill(c->ctx, px, py, bx->w, bx->h, bx->color);
		} else if (bx->kind == BB_TEXT) {
			const u32 rgb = bx->link ? link : bx->color != BR_COLOR_NONE ? bx->color : fg;
			char s[176];
			const int n = MOS_MIN(bx->len, (int)sizeof(s) - 1);

			memcpy(s, b->doc.text + bx->off, (size_t)n);
			s[n] = '\0';
			c->text(c->ctx, px, py + bx->scale, s, rgb, bx->scale);
			if (bx->style & BS_BOLD)
				c->text(c->ctx, px + 1, py + bx->scale, s, rgb, bx->scale);
			if (bx->style & BS_UNDER)
				c->fill(c->ctx, px, py + 9 * bx->scale, bx->w, bx->scale, rgb);
		} else {
			const struct br_image *im = &b->doc.img[bx->img];

			if (im->w) {
				c->image(c->ctx, px, py, bx->w, bx->h, b->pixels + im->pix, im->w, im->h);
			} else {
				c->fill(c->ctx, px, py, bx->w, bx->h, 0xE4E8E6);
				text_clipped(c, px + UI_GLYPH_W * bx->scale, py + 2 * bx->scale,
					     b->doc.text[im->alt] ? b->doc.text + im->alt :
					     im->failed ? "no image" : "image",
					     bx->w / (UI_GLYPH_W * bx->scale) - 2, COL_OFF, bx->scale, false);
			}
			if (bx->link)
				c->fill(c->ctx, px, py + bx->h - bx->scale, bx->w, bx->scale, link);
		}
	}
}

void br_paint(struct browser *b, const struct br_canvas *c, int x, int y, int w, int h)
{
	static const char *const labels[BTN_COUNT] = { "<", ">", "R", "H" };
	const int s = b->scale, bh = bar_h(b), bw = 12 * s + 8, sw = scrollbar_w(b);
	int ax, aw, vh;

	if (w != b->width || h != b->height) {
		b->width = w;
		b->height = h;
		relayout(b);
	}
	vh = view_h(b);
	paint_page(b, c, x, y + bh, w - sw);
	/* Scroll bar: the thumb shows how much of the page is visible. */
	c->fill(c->ctx, x + w - sw, y + bh, sw, vh, 0xDDE3E0);
	if (b->lay.height > vh) {
		const int th = MOS_MAX(12, (int)((long)vh * vh / b->lay.height));
		const int ty = (int)((long)(vh - th) * b->scroll / (b->lay.height - vh));

		c->fill(c->ctx, x + w - sw + 2, y + bh + ty, sw - 4, th, COL_EDGE);
	}
	/* Toolbar and status line, painted last: they cover lines scrolled half out. */
	c->fill(c->ctx, x, y, w, bh, COL_BAR);
	c->fill(c->ctx, x, y + bh - 1, w, 1, COL_EDGE);
	for (int i = 0; i < BTN_COUNT; i++) {
		const bool on = i == BTN_BACK ? b->pos > 0 : i == BTN_FORWARD ? b->pos + 1 < b->nhist : true;
		const int bx = x + button_x(b, i);

		c->fill(c->ctx, bx, y + 3, bw, bh - 7, COL_EDGE);
		c->fill(c->ctx, bx + 1, y + 4, bw - 2, bh - 9, 0xF1F4F2);
		c->text(c->ctx, bx + (bw - 5 * s) / 2, y + (bh - 7 * s) / 2, labels[i],
			on ? COL_INK : COL_OFF, s);
	}
	ax = x + button_x(b, BTN_COUNT) + 2;
	aw = MOS_MAX(16, x + w - 4 - ax);
	c->fill(c->ctx, ax, y + 3, aw, bh - 7, b->editing ? COL_LINK : COL_EDGE);
	c->fill(c->ctx, ax + 1, y + 4, aw - 2, bh - 9, b->editing && b->fresh ? 0xCFE0F5 : 0xFFFFFF);
	text_clipped(c, ax + 4, y + (bh - 7 * s) / 2, b->addr, (aw - 10) / (UI_GLYPH_W * s), COL_INK, s,
		     b->editing);
	if (b->editing) {
		const int cells = MOS_MIN(ui_text_cells(b->addr), (aw - 10) / (UI_GLYPH_W * s));

		c->fill(c->ctx, ax + 4 + cells * UI_GLYPH_W * s, y + 6, 2, bh - 13, COL_INK);
	}
	c->fill(c->ctx, x, y + bh + vh, w, h - bh - vh, COL_BAR);
	text_clipped(c, x + 4, y + bh + vh + s + 1, b->status, (w - 8) / (UI_GLYPH_W * s), COL_INK, s, false);
}

/* ---- input ---------------------------------------------------------------------- */

static bool scroll_by(struct browser *b, int dy)
{
	const int old = b->scroll;

	b->scroll += dy;
	b->want_scroll = false;
	clamp_scroll(b);
	return b->scroll != old;
}

static void edit(struct browser *b)
{
	b->editing = b->fresh = true;
}

bool br_click(struct browser *b, int x, int y)
{
	const int bh = bar_h(b), vh = view_h(b);

	if (y < 0 || x < 0 || x >= b->width || y >= b->height)
		return false;
	if (y < bh) {
		for (int i = 0; i < BTN_COUNT; i++)
			if (x >= button_x(b, i) && x < button_x(b, i) + 12 * b->scale + 8) {
				b->editing = false;
				if (i == BTN_BACK)
					br_back(b);
				else if (i == BTN_FORWARD)
					br_forward(b);
				else if (i == BTN_RELOAD)
					br_reload(b);
				else
					br_go(b, "about:home");
				return true;
			}
		if (x >= button_x(b, BTN_COUNT))
			edit(b);
		return true;
	}
	if (b->editing) {
		b->editing = false;
		mos_strlcpy(b->addr, br_url(b), sizeof(b->addr));
	}
	if (y >= bh + vh)
		return true;
	if (x >= b->width - scrollbar_w(b)) {
		/* Above the thumb pages up, below it pages down. */
		const int th = b->lay.height > vh ? MOS_MAX(12, (int)((long)vh * vh / b->lay.height)) : vh;
		const int ty = b->lay.height > vh ? (int)((long)(vh - th) * b->scroll / (b->lay.height - vh)) : 0;

		scroll_by(b, y - bh < ty ? -(vh - 24) : y - bh > ty + th ? vh - 24 : 0);
		return true;
	}
	for (u32 i = 0; i < b->lay.nbox; i++) {
		const struct br_box *bx = &b->lay.box[i];
		const int top = bx->y - b->scroll + bh;

		if (bx->link && bx->link <= b->doc.nlinks && x >= bx->x && x < bx->x + bx->w && y >= top &&
		    y < top + bx->h) {
			char href[BR_URL_MAX];

			mos_strlcpy(href, b->doc.text + b->doc.links[bx->link - 1], sizeof(href));
			follow(b, href);
			return true;
		}
	}
	return true;
}

bool br_key(struct browser *b, int key)
{
	const int line = 11 * b->scale * 3, page = view_h(b) - 24;

	if (b->editing) {
		size_t n = strlen(b->addr);

		if (key == '\r' || key == '\n') {
			char go[BR_URL_MAX];

			mos_strlcpy(go, b->addr, sizeof(go));
			b->editing = false;
			if (go[0])
				br_go(b, go);
		} else if (key == 27) {
			b->editing = false;
			mos_strlcpy(b->addr, br_url(b), sizeof(b->addr));
		} else if (key == '\b' || key == 127) {
			if (b->fresh)
				n = 0;
			while (n && ((u8)b->addr[--n] & 0xC0) == 0x80)
				;
			b->addr[n] = '\0';
			b->fresh = false;
		} else if (key > 32 && key < 127) {
			if (b->fresh)
				n = 0;
			if (n + 1 < sizeof(b->addr)) {
				b->addr[n] = (char)key;
				b->addr[n + 1] = '\0';
			}
			b->fresh = false;
		} else {
			b->fresh = false;
		}
		return true;
	}
	switch (key) {
	case UI_KEY_UP:    return scroll_by(b, -line);
	case UI_KEY_DOWN:  return scroll_by(b, line);
	case ' ':          return scroll_by(b, page);
	case 'b':          return scroll_by(b, -page);
	case '\b': case 127: br_back(b); return true;
	case UI_KEY_LEFT:  br_back(b); return true;
	case UI_KEY_RIGHT: br_forward(b); return true;
	case 'r':          br_reload(b); return true;
	case 'g':          edit(b); return true;
	default:           return false;
	}
}
