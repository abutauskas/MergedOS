/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Pocket Web: URLs, HTTP and DNS parsing, HTML and layout, and the whole
 * window against a scripted server on the stack's loopback; malformed input
 * under ASan/UBSan.
 */
#include "tests/test.h"
#include "browser/browser.h"
#include "de_selector/de_selector.h"
#include "installer/drbg.h"
#include "ui/ui.h"

static u32 rnd_state = 0x1234567;
static u32 rnd(u32 n)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return (rnd_state >> 8) % n;
}

static void url_is(const char *base, const char *ref, const char *want)
{
	struct br_url b, u;
	char out[BR_URL_MAX + 160];

	CHECK(!base || !br_url_parse(&b, NULL, base));
	if (br_url_parse(&u, base ? &b : NULL, ref))
		mos_strlcpy(out, "(error)", sizeof(out));
	else
		br_url_format(&u, out, sizeof(out));
	CHECK_STR(out, want);
}

static void test_urls(void)
{
	const char *base = "http://example.test:8080/a/b/c.html?x=1";

	url_is(NULL, "HTTP://Example.Test", "http://example.test/");
	url_is(NULL, "http://10.0.2.2:80/x#frag", "http://10.0.2.2/x");
	url_is(NULL, "file:///home/a.html", "file:///home/a.html");
	url_is(base, "d.html", "http://example.test:8080/a/b/d.html");
	url_is(base, "../d", "http://example.test:8080/a/d");
	url_is(base, "../../../..", "http://example.test:8080/");
	url_is(base, "./", "http://example.test:8080/a/b/");
	url_is(base, "/root", "http://example.test:8080/root");
	url_is(base, "//other.test/y", "http://other.test/y");
	url_is(base, "?q=2", "http://example.test:8080/a/b/c.html?q=2");
	url_is(base, "", "http://example.test:8080/a/b/c.html?x=1");
	url_is(base, "https://s.test/", "https://s.test/");
	url_is(base, "a b\r\nHost: evil", "http://example.test:8080/a/b/a%20b%0D%0AHost:%20evil");
	url_is(NULL, "http://a\r\nb/", "(error)");
	url_is(NULL, "http://user@host/", "(error)");
	url_is(NULL, "http://h:999999/", "(error)");
	url_is(NULL, "http:///x", "(error)");
	url_is(base, "javascript:alert(1)", "(error)");
	url_is(base, "mailto:a@b", "(error)");
}

static void feed_resp(struct br_resp *r, u8 *body, u32 cap, const char *s, size_t step)
{
	const size_t n = strlen(s);

	br_resp_init(r, body, cap);
	for (size_t i = 0; i < n; i += step)
		br_resp_feed(r, (const u8 *)s + i, n - i < step ? n - i : step);
}

static void test_http(void)
{
	static struct br_resp r;
	u8 body[64];
	const char *chunked = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Type: Text/HTML; charset=ISO-8859-1\r\n"
			      "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6;x=1\r\n world\r\n0\r\nX: y\r\n\r\n";

	for (size_t step = 1; step < 20; step += 3) {
		feed_resp(&r, body, sizeof(body), chunked, step);
		CHECK(r.done && !r.error && !r.truncated && r.latin1);
		CHECK_EQ(r.status, 200);
		CHECK_EQ(r.len, 11);
		CHECK(!memcmp(body, "hello world", 11));
		CHECK_STR(r.ctype, "text/html");
	}
	feed_resp(&r, body, sizeof(body), "HTTP/1.0 404 Not Found\r\nContent-Length: 4\r\n\r\nnopeEXTRA", 7);
	CHECK(r.done && r.status == 404 && r.len == 4 && !r.truncated);
	feed_resp(&r, body, 3, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n0123456789", 100);
	CHECK(r.done && r.truncated && r.len == 3);
	feed_resp(&r, body, sizeof(body), "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n012", 100);
	br_resp_eof(&r);
	CHECK(r.done && r.truncated && !r.error);
	feed_resp(&r, body, sizeof(body), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 100);
	CHECK(r.done && r.error);
	feed_resp(&r, body, sizeof(body), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\n", 100);
	CHECK(r.done && r.error);
	feed_resp(&r, body, sizeof(body), "SSH-2.0-x\r\n", 100);
	CHECK(r.done && r.error);
	feed_resp(&r, body, sizeof(body), "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\n\r\n", 100);
	CHECK(r.done && r.error);
	feed_resp(&r, body, sizeof(body), "HTTP/1.1 200", 100);
	br_resp_eof(&r);
	CHECK(r.error);
	for (int it = 0; it < 4000; it++) {
		u8 junk[300];
		size_t n = 0;
		const char *seed = rnd(2) ? chunked : "HTTP/1.1 302 F\r\nLocation: /x\r\nContent-Length: 99999999999999999999\r\n\r\n";

		mos_strlcpy((char *)junk, seed, sizeof(junk));
		n = strlen((char *)junk);
		for (int k = 1 + (int)rnd(8); k; k--)
			junk[rnd((u32)n)] = (u8)rnd(256);
		br_resp_init(&r, body, sizeof(body));
		br_resp_feed(&r, junk, n);
		br_resp_eof(&r);
		CHECK(r.done && r.len <= sizeof(body));
	}
}

static void test_dns(void)
{
	u8 q[128], a[256];
	u32 ip = 0;
	int n = br_dns_query(q, sizeof(q), 0x1234, "www.example.test");

	CHECK_EQ(n, 34);
	CHECK(br_dns_query(q, sizeof(q), 1, "a..b") < 0);
	n = br_dns_query(q, sizeof(q), 0x1234, "www.example.test");
	memcpy(a, q, (size_t)n);
	a[2] = 0x81;
	a[3] = 0x80;
	a[7] = 1;
	memcpy(a + n, "\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04\x0a\x00\x02\x02", 16);
	CHECK(!br_dns_reply(a, (size_t)n + 16, 0x1234, &ip));
	CHECK_EQ(ip, IP4(10, 0, 2, 2));
	CHECK(br_dns_reply(a, (size_t)n + 16, 0x9999, &ip));
	CHECK(br_dns_reply(a, (size_t)n + 15, 0x1234, &ip));
	for (int it = 0; it < 4000; it++) {
		u8 j[64];
		const size_t len = rnd(sizeof(j));

		for (size_t i = 0; i < len; i++)
			j[i] = (u8)(rnd(3) ? rnd(256) : 0xC0);
		if (len > 3) {
			j[0] = 0x12;
			j[1] = 0x34;
			j[2] = 0x81;
			j[3] = 0x80;
		}
		(void)br_dns_reply(j, len, 0x1234, &ip);
	}
	CHECK(br_parse_ip("192.168.0.1", &ip) && ip == IP4(192, 168, 0, 1));
	CHECK(!br_parse_ip("256.1.1.1", &ip) && !br_parse_ip("1.2.3", &ip) && !br_parse_ip("a.b.c.d", &ip));
}

static const char sample[] =
	"<!DOCTYPE html><html><head><title>A &amp; B</title><style>p{x:y}</style>"
	"<script>if (a<b) document.write('<p>NO</p>')</script></head>"
	"<body bgcolor=\"#eee\" text=navy><!-- <p>NO</p> --><h1>Head &eacute;&#233;&#x41;</h1>"
	"<p align=center>Some <b>bold</b>, <a href='next.html'>a link</a> and <font color=red>red</font>.</p>"
	"<ul><li>one<li>two<ol><li>nested</ol></ul><pre>\n  a  b\n\tc</pre><hr>"
	"<table border=1><tr><th>k<th>value<tr><td>a</td><td>a rather longer piece of text that wraps</td></tr>"
	"<tr><td colspan=2><table><tr><td>inner</td></tr></table></td></tr></table>"
	"<img src=x.png alt=\"a picture\"> 1 < 2 &unknown; &#0;</body></html>";

static struct br_doc doc;
static struct br_layout lay;

static void doc_init(void)
{
	if (!doc.tok) {
		doc.tok = malloc(BR_TOKS_MAX * sizeof(*doc.tok));
		doc.text = malloc(BR_TEXT_MAX);
		lay.box = malloc(BR_BOXES_MAX * sizeof(*lay.box));
	}
}

static const struct br_box *find_box(const char *word)
{
	for (u32 i = 0; i < lay.nbox; i++)
		if (lay.box[i].kind == BB_TEXT && lay.box[i].len == strlen(word) &&
		    !memcmp(doc.text + lay.box[i].off, word, lay.box[i].len))
			return &lay.box[i];
	return NULL;
}

static void check_invariants(int width)
{
	CHECK(doc.ntok <= BR_TOKS_MAX && doc.ntext <= BR_TEXT_MAX && lay.nbox <= BR_BOXES_MAX);
	for (u32 i = 0; i < lay.nbox; i++) {
		const struct br_box *b = &lay.box[i];

		if (b->kind == BB_TEXT && (b->off + b->len > doc.ntext || b->link > doc.nlinks)) {
			CHECK(!"box outside the document");
			break;
		}
		if (width && (b->x < 0 || b->x + b->w > width + 1 || b->y < 0 || b->y > lay.height)) {
			CHECK(!"box outside the page");
			break;
		}
	}
}

static void test_html(void)
{
	const struct br_box *a, *b;

	doc_init();
	br_parse_html(&doc, (const u8 *)sample, strlen(sample), false);
	CHECK_STR(doc.title, "A & B");
	CHECK_EQ(doc.bg, 0xEEEEEE);
	CHECK_EQ(doc.fg, 0x000080);
	CHECK_EQ(doc.nlinks, 1);
	CHECK_STR(doc.text + doc.links[0], "next.html");
	CHECK_EQ(doc.nimg, 1);
	CHECK(!doc.truncated);
	br_layout(&lay, &doc, 700, 2);
	check_invariants(700);
	CHECK(!find_box("NO"));
	CHECK(find_box("\xc3\xa9\xc3\xa9" "A"));
	a = find_box("Head");
	b = find_box("bold");
	CHECK(a && b && a->scale == 4 && b->scale == 2 && (b->style & BS_BOLD) && b->y > a->y);
	a = find_box("link");
	CHECK(a && a->link == 1 && (a->style & BS_UNDER));
	CHECK(find_box("red") && find_box("red")->color == 0xFF0000);
	CHECK(find_box("*") && find_box("1.") && find_box("nested"));
	CHECK(find_box("nested")->x > find_box("two")->x);
	CHECK(find_box("  a  b"));                   /* pre keeps the spaces */
	a = find_box("k");
	b = find_box("value");
	CHECK(a && b && a->y == b->y && a->x < b->x);
	CHECK(find_box("inner") && find_box("&unknown;"));
	/* Latin-1: by declaration, and a stray byte in UTF-8 text. */
	br_parse_html(&doc, (const u8 *)"caf\xe9 x", 6, false);
	br_layout(&lay, &doc, 300, 1);
	CHECK(find_box("caf\xc3\xa9"));
	br_parse_text(&doc, (const u8 *)"<b>not markup</b>\nsecond", strlen("<b>not markup</b>\nsecond"), false);
	br_layout(&lay, &doc, 600, 2);
	CHECK(find_box("<b>not") || find_box("<b>not markup</b>"));
	/* A word longer than the line is split, never pushed out of the page. */
	{
		static char big[4000];

		memset(big, 'w', sizeof(big) - 1);
		br_parse_html(&doc, (const u8 *)big, sizeof(big) - 1, false);
		br_layout(&lay, &doc, 320, 2);
		CHECK(lay.nbox > 100);
		check_invariants(320);
	}
}

static void fuzz_one(const u8 *p, size_t n)
{
	const int w = 40 + (int)rnd(900);

	br_parse_html(&doc, p, n, rnd(2));
	br_layout(&lay, &doc, w, 1 + (int)rnd(2));
	check_invariants(0);
}

static void test_fuzz(void)
{
	static const char *const bits[] = { "<", ">", "</", "table", "tr", "td", "a href=", "\"", "'", "&#", "&amp;",
					    "pre", "ul", "li", " ", "x", "\xff", "\xc3", "<!--", "-->", "script", "img src=",
					    "colspan=99999999999 ", "h1", "p", "div", "=", "/" };
	static u8 buf[16384];
	const size_t slen = strlen(sample);

	doc_init();
	for (int it = 0; it < 1500; it++) {
		size_t n = 0;

		if (it & 1) {
			memcpy(buf, sample, slen);
			n = slen;
			for (int k = 1 + (int)rnd(30); k; k--)
				buf[rnd((u32)n)] = (u8)rnd(256);
			n = 1 + rnd((u32)n);
		} else {
			while (n < 2000) {
				const char *s = bits[rnd(ARRAY_SIZE(bits))];

				memcpy(buf + n, s, strlen(s));
				n += strlen(s);
			}
		}
		/* An exact-size heap copy: any over-read is caught. */
		u8 *copy = malloc(n);

		memcpy(copy, buf, n);
		fuzz_one(copy, n);
		free(copy);
	}
	/* Deep nesting and very many elements hit the limits, not the stack. */
	for (int kind = 0; kind < 4; kind++) {
		static const char *const rep[] = { "<div><ul>", "<table><tr><td>", "<a href=x>y </a>", "w<br>" };
		const size_t l = strlen(rep[kind]), total = 600 * 1024;
		char *big = malloc(total);

		for (size_t i = 0; i + l <= total; i += l)
			memcpy(big + i, rep[kind], l);
		br_parse_html(&doc, (u8 *)big, total / l * l, false);
		br_layout(&lay, &doc, 800, 2);
		check_invariants(0);
		CHECK(kind == 0 || doc.truncated || lay.truncated || kind == 1);
		free(big);
	}
}

/* ---- the window against a scripted server on loopback ----------------------- */

static struct nstack ns;
static struct nsock *lsock, *conn[8];
static char req[8][600];
static size_t reqlen[8], sent[8];
static char reply[8][4096];
static size_t replylen[8];
static u64 now_ms;
static int requests;
/* 2 x 2 RGB */
static const u8 png[] = {
	137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 2, 0, 0, 0, 2, 8, 2, 0, 0, 0, 253, 212, 154, 115, 0, 0, 0, 19, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 192, 0, 194, 12, 255, 27, 26, 26, 0, 28, 244, 4, 126, 41, 128, 64, 216, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130
};

static void serve_path(int i, const char *path)
{
	char *out = reply[i];
	const size_t cap = sizeof(reply[i]);

	if (!strcmp(path, "/start")) {
		snprintf(out, cap, "HTTP/1.1 302 Found\r\nLocation: /page\r\nContent-Length: 0\r\n\r\n");
	} else if (!strcmp(path, "/loop")) {
		snprintf(out, cap, "HTTP/1.1 302 Found\r\nLocation: /loop\r\n\r\n");
	} else if (!strcmp(path, "/page")) {
		const char *html = "<title>Served</title><a href=two>go on</a> <img src=/p.png alt=pic>"
				   "<p><a href=file:///etc/x>local</a> <a href=https://s.test/>secure</a>";

		snprintf(out, cap, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nTransfer-Encoding: chunked\r\n\r\n"
			 "%zx\r\n%s\r\n0\r\n\r\n", strlen(html), html);
	} else if (!strcmp(path, "/two")) {
		snprintf(out, cap, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nplain second page");
	} else if (!strcmp(path, "/p.png")) {
		const int h = snprintf(out, cap, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(png));

		CHECK((size_t)h + sizeof(png) <= cap);
		memcpy(out + h, png, sizeof(png));
		replylen[i] = (size_t)h + sizeof(png);
		return;
	} else {
		snprintf(out, cap, "HTTP/1.1 404 Not Found\r\nContent-Length: 14\r\n\r\n<p>missing</p>");
	}
	replylen[i] = strlen(out);
}

static void serve(void)
{
	struct nsock *c = ns_accept(lsock);

	for (int i = 0; c && i < 8; i++)
		if (!conn[i]) {
			conn[i] = c;
			reqlen[i] = sent[i] = replylen[i] = 0;
			c = NULL;
		}
	for (int i = 0; i < 8; i++) {
		long n;

		if (!conn[i])
			continue;
		if (!replylen[i]) {
			n = ns_recv(conn[i], req[i] + reqlen[i], (u32)(sizeof(req[i]) - 1 - reqlen[i]), false);
			if (n > 0)
				reqlen[i] += (size_t)n;
			req[i][reqlen[i]] = '\0';
			if (strstr(req[i], "\r\n\r\n")) {
				char path[256] = "";

				requests++;
				CHECK(strstr(req[i], "Host: 127.0.0.1:8000") != NULL);
				(void)sscanf(req[i], "GET %255s", path);
				serve_path(i, path);
			} else if (n == 0) {
				ns_sock_close(conn[i]);
				conn[i] = NULL;
			}
			continue;
		}
		n = ns_send(conn[i], reply[i] + sent[i], (u32)(replylen[i] - sent[i]));
		if (n > 0)
			sent[i] += (size_t)n;
		if (sent[i] == replylen[i] || (n < 0 && n != -MERR_AGAIN)) {
			ns_sock_close(conn[i]);
			conn[i] = NULL;
		}
	}
}

static void run_until_idle(struct browser *b)
{
	for (int i = 0; i < 4000; i++) {
		now_ms += 10;
		ns.now = now_ms;
		ns_pump(&ns, now_ms);
		serve();
		(void)br_pump(b, now_ms);
		if (!br_loading(b))
			return;
	}
	CHECK(!"page never finished loading");
}

static bool read_file(void *ctx, const char *path, u8 *buf, size_t cap, size_t *len)
{
	static const char page[] = "<title>Local</title><a href=other.html>next</a>";

	(void)ctx;
	if (strcmp(path, "/home/a.html"))
		return false;
	*len = sizeof(page) - 1;
	memcpy(buf, page, *len < cap ? *len : cap);
	return true;
}

static int texts, images;
static int clip_w, clip_h;

static void cv_fill(void *ctx, int x, int y, int w, int h, u32 rgb)
{
	(void)ctx;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)rgb;
}

static void cv_text(void *ctx, int x, int y, const char *s, u32 rgb, int scale)
{
	(void)ctx;
	(void)rgb;
	(void)scale;
	(void)s;
	texts += x < clip_w && y < clip_h;
}

static void cv_image(void *ctx, int x, int y, int w, int h, const u8 *rgb, int iw, int ih)
{
	u32 sum = 0;

	(void)ctx;
	(void)x;
	(void)y;
	for (size_t i = 0; i < (size_t)iw * (size_t)ih * 3; i++)
		sum += rgb[i];          /* ASan checks the whole picture is there */
	images += w > 0 && h > 0 && sum;
}

static const struct br_canvas canvas = { NULL, cv_fill, cv_text, cv_image };

static void paint(struct browser *b)
{
	clip_w = 640;
	clip_h = 400;
	texts = images = 0;
	br_paint(b, &canvas, 0, 0, 640, 400);
}

static void click_link(struct browser *b, const char *word)
{
	const struct br_layout *l = br_page_layout(b);
	const struct br_doc *d = br_document(b);

	for (u32 i = 0; i < l->nbox; i++)
		if (l->box[i].kind == BB_TEXT && !strncmp(d->text + l->box[i].off, word, strlen(word))) {
			CHECK(br_click(b, l->box[i].x + 2, l->box[i].y - br_scroll(b) + 22 + 2));
			return;
		}
	CHECK(!"no such link");
}

static void test_window(void)
{
	static struct br_host host;
	struct browser *b;
	void *mem = aligned_alloc(16, BR_ARENA_SIZE);

	ns_init(&ns, NULL);
	lsock = ns_sock_new(&ns, NS_STREAM);
	CHECK(lsock && !ns_bind(lsock, IP4(127, 0, 0, 1), 8000) && !ns_listen(lsock, 8));
	host.net.ns = &ns;
	host.read_file = read_file;
	b = br_init(mem, BR_ARENA_SIZE, &host, 1);
	CHECK(b != NULL);
	br_go(b, "about:home");
	CHECK_STR(br_title(b), "Pocket Web");
	paint(b);
	CHECK(texts > 10);

	br_go(b, "127.0.0.1:8000/start");
	CHECK(br_loading(b));
	run_until_idle(b);
	CHECK_STR(br_url(b), "http://127.0.0.1:8000/page");     /* the redirect's target */
	CHECK_STR(br_title(b), "Served");
	paint(b);
	CHECK_EQ(br_document(b)->img[0].w, 2);
	CHECK_EQ(images, 1);
	click_link(b, "local");                                  /* refused: web to file */
	CHECK_STR(br_url(b), "http://127.0.0.1:8000/page");
	click_link(b, "secure");                                 /* this host has no TLS */
	run_until_idle(b);
	CHECK_STR(br_title(b), "Secure connection failed");
	br_back(b);
	run_until_idle(b);
	click_link(b, "go");
	run_until_idle(b);
	CHECK_STR(br_url(b), "http://127.0.0.1:8000/two");
	br_back(b);
	run_until_idle(b);
	CHECK_STR(br_title(b), "Served");
	br_forward(b);
	run_until_idle(b);
	CHECK_STR(br_url(b), "http://127.0.0.1:8000/two");
	br_go(b, "http://127.0.0.1:8000/nothing");
	run_until_idle(b);
	CHECK(br_document(b)->ntok > 0);
	br_go(b, "http://127.0.0.1:8000/loop");
	run_until_idle(b);
	CHECK_STR(br_title(b), "Cannot load the page");
	br_go(b, "http://127.0.0.1:1/");                         /* nobody listens */
	run_until_idle(b);
	CHECK_STR(br_title(b), "Cannot load the page");
	br_go(b, "http://name.test/");                           /* no adapter, no resolver */
	run_until_idle(b);
	CHECK_STR(br_title(b), "Cannot load the page");
	br_go(b, "/home/a.html");
	CHECK_STR(br_title(b), "Local");
	br_go(b, "/no/such/file");
	CHECK_STR(br_title(b), "File not found");
	/* The address bar, typed. */
	paint(b);
	CHECK(br_key(b, 'g'));
	for (const char *s = "/home/a.html\n"; *s; s++)
		CHECK(br_key(b, *s));
	CHECK_STR(br_url(b), "file:///home/a.html");
	/* History is bounded; hostile clicks and keys are harmless. */
	for (int i = 0; i < 60; i++)
		br_go(b, "about:home");
	for (int i = 0; i < 60; i++)
		br_back(b);
	for (int i = 0; i < 3000; i++) {
		now_ms += 10;
		ns.now = now_ms;
		if (rnd(2))
			(void)br_click(b, (int)rnd(700) - 30, (int)rnd(450) - 30);
		else
			(void)br_key(b, rnd(8) ? (int)rnd(128) : UI_KEY_UP + (int)rnd(4));
		(void)br_pump(b, now_ms);
		if (!(i % 100))
			br_paint(b, &canvas, 0, 0, 20 + (int)rnd(800), 20 + (int)rnd(600));
	}
	br_close(b);
	for (int i = 0; i < 8; i++)
		if (conn[i])
			ns_sock_close(conn[i]);
	ns_destroy(&ns);
	free(mem);
}

/* ---- https: the browser's side of the TLS helper (webtls.h frames) ----------- */

static u8 tls_out[2048];
static size_t tls_len, tls_off;
static char tls_log[1024];
static int tls_open_now;

static void tls_frame(int type, const char *data)
{
	const size_t n = strlen(data);

	tls_out[tls_len++] = (u8)type;
	tls_out[tls_len++] = (u8)n;
	tls_out[tls_len++] = (u8)(n >> 8);
	memcpy(tls_out + tls_len, data, n);
	tls_len += n;
}

static const char *tls_open(void *ctx, u32 ip, u16 port, const char *host, const char *request)
{
	char path[64] = "", line[160];

	(void)ctx;
	CHECK_EQ(ip, IP4(127, 0, 0, 1));
	CHECK_STR(host, "127.0.0.1");
	CHECK(strstr(request, port == 443 ? "Host: 127.0.0.1\r\n" : "Host: 127.0.0.1:8443\r\n") != NULL);
	CHECK(!tls_open_now++);
	(void)sscanf(request, "GET %63s", path);
	snprintf(line, sizeof(line), "[%u%s]", port, path);
	strncat(tls_log, line, sizeof(tls_log) - strlen(tls_log) - 1);
	tls_len = tls_off = 0;
	if (!strcmp(path, "/")) {
		tls_frame('D', "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n<title>Sealed</title>");
		tls_frame('D', "<img src=/a.png><img src=http://127.0.0.1:8000/p.png><a href=/x>x</a>");
		tls_frame('C', "");
	} else if (!strcmp(path, "/moved")) {
		tls_frame('D', "HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1/\r\n\r\n");
	} else if (!strcmp(path, "/down")) {
		tls_frame('D', "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:8000/two\r\n\r\n");
	} else if (!strcmp(path, "/bad")) {
		tls_frame('E', "the site's certificate has <expired>");
	} else if (!strcmp(path, "/cut")) {
		tls_frame('D', "HTTP/1.1 200 OK\r\n\r\nhalf a pa");     /* no 'C' */
	} else {
		tls_frame('D', "HTTP/1.1 404 No\r\nContent-Length: 0\r\n\r\n");
	}
	return NULL;
}

static long tls_read(void *ctx, u8 *buf, size_t cap)
{
	const size_t n = MOS_MIN(MOS_MIN(cap, (size_t)(1 + rnd(9))), tls_len - tls_off);

	(void)ctx;
	memcpy(buf, tls_out + tls_off, n);
	tls_off += n;
	return (long)n;
}

static void tls_close(void *ctx)
{
	(void)ctx;
	tls_open_now--;
}

static void test_https(void)
{
	static struct br_host host;
	struct browser *b;
	void *mem = aligned_alloc(16, BR_ARENA_SIZE);
	const int before = requests;

	ns_init(&ns, NULL);
	host.net.ns = &ns;
	host.net.secure_open = tls_open;
	host.net.secure_read = tls_read;
	host.net.secure_close = tls_close;
	b = br_init(mem, BR_ARENA_SIZE, &host, 1);
	br_go(b, "https://127.0.0.1/moved");
	run_until_idle(b);
	CHECK_STR(br_url(b), "https://127.0.0.1/");
	CHECK_STR(br_title(b), "Sealed");
	/* The https image was asked for over TLS; the http one not at all. */
	CHECK_STR(tls_log, "[443/moved][443/][443/a.png]");
	CHECK(br_document(b)->img[1].failed);
	br_go(b, "https://127.0.0.1:8443/down");
	run_until_idle(b);
	CHECK_STR(br_title(b), "Secure connection failed");
	br_go(b, "https://127.0.0.1/bad");
	run_until_idle(b);
	CHECK_STR(br_title(b), "Secure connection failed");
	br_go(b, "https://127.0.0.1/cut");
	run_until_idle(b);
	CHECK_STR(br_title(b), "Secure connection failed");
	CHECK_EQ(requests, before);                             /* nothing went out in the clear */
	CHECK_EQ(tls_open_now, 0);
	br_close(b);
	ns_destroy(&ns);
	free(mem);
}

/* HMAC_DRBG against Mbed TLS 3.6.8 with the same inputs. */
static void test_drbg(void)
{
	static const u8 want[40] = {
		0xa2,0x19,0x2a,0xb2,0x83,0x67,0xfb,0x97,0xd8,0xe0,0xe4,0xf6,0x45,0x4f,0x77,0x06,0x9d,0xd4,0x12,0x36,
		0xe4,0x9c,0xf4,0x79,0x94,0x44,0x30,0x45,0x18,0x43,0x08,0x1f,0xc6,0xf3,0xf0,0xef,0x25,0x6b,0xa3,0xf1,
	};
	struct hmac_drbg d;
	u8 seed[48], out[64];

	for (int i = 0; i < 48; i++)
		seed[i] = (u8)i;
	hmac_drbg_init(&d, seed, sizeof(seed));
	hmac_drbg_generate(&d, out, 64, "add", 3);
	hmac_drbg_reseed(&d, seed, 8);
	hmac_drbg_generate(&d, out, 40, NULL, 0);
	CHECK(!memcmp(out, want, sizeof(want)));
}

void test_browser(void)
{
	CHECK_STR(de_default_browser(63), "pocketweb");
	CHECK_STR(de_default_browser(2048), "firefox");
	test_urls();
	test_http();
	test_dns();
	test_html();
	test_fuzz();
	test_window();
	test_https();
	test_drbg();
	free(doc.tok);
	free(doc.text);
	free(lay.box);
}
