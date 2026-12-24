/* SPDX-License-Identifier: BSD-2-Clause */
/* URLs, HTTP/1.1 responses and the little of DNS a browser needs. */
#include "browser/browser.h"

/* ---- URLs -------------------------------------------------------------------- */

static bool host_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}

/* Append `in` to the path, escaping what may not appear in a request line. */
static int path_add(char *path, const char *in, size_t n)
{
	size_t len = strlen(path);

	for (size_t i = 0; i < n; i++) {
		const u8 c = (u8)in[i];

		if (c <= 0x20 || c >= 0x7F) {
			if (len + 3 >= BR_URL_MAX)
				return -MERR_RANGE;
			path[len++] = '%';
			path[len++] = "0123456789ABCDEF"[c >> 4];
			path[len++] = "0123456789ABCDEF"[c & 15];
		} else {
			if (len + 1 >= BR_URL_MAX)
				return -MERR_RANGE;
			path[len++] = (char)c;
		}
	}
	path[len] = '\0';
	return 0;
}

/* Remove "." and ".." segments in place (the query is left alone). */
static void normalise(char *p)
{
	size_t in = 0, out = 0;

	while (p[in] && p[in] != '?') {
		size_t e = in + 1;

		while (p[e] && p[e] != '/' && p[e] != '?')
			e++;
		if (e - in == 2 && p[in + 1] == '.') {
			if (p[e] != '/')
				p[out++] = '/';
		} else if (e - in == 3 && p[in + 1] == '.' && p[in + 2] == '.') {
			while (out && p[--out] != '/')
				;
			if (p[e] != '/')
				p[out++] = '/';
		} else {
			memmove(p + out, p + in, e - in);
			out += e - in;
		}
		in = e;
	}
	if (!out)
		p[out++] = '/';
	memmove(p + out, p + in, strlen(p + in) + 1);
}

int br_url_parse(struct br_url *u, const struct br_url *base, const char *in)
{
	struct br_url r;
	size_t n, i = 0;
	bool authority = false;

	memset(&r, 0, sizeof(r));
	while (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\r')
		in++;
	n = strlen(in);
	while (n && (u8)in[n - 1] <= 32)
		n--;
	for (size_t k = 0; k < n; k++)
		if (in[k] == '#') {
			n = k;                  /* fragments are not supported */
			break;
		}
	while (i < n && (((in[i] | 32) >= 'a' && (in[i] | 32) <= 'z') || (i && (in[i] == '+' || in[i] == '-' || (in[i] >= '0' && in[i] <= '9')))))
		i++;
	if (i && i < n && in[i] == ':') {
		if (i == 4 && !mos_strncasecmp(in, "http", 4))
			r.scheme = BR_HTTP;
		else if (i == 5 && !mos_strncasecmp(in, "https", 5))
			r.scheme = BR_HTTPS;
		else if (i == 4 && !mos_strncasecmp(in, "file", 4))
			r.scheme = BR_FILE;
		else if (i == 5 && !mos_strncasecmp(in, "about", 5))
			r.scheme = BR_ABOUT;
		else {
			u->scheme = BR_OTHER;
			return -MERR_INVAL;
		}
		in += i + 1;
		n -= i + 1;
		if (r.scheme == BR_ABOUT) {
			if (path_add(r.path, "/", 1) || path_add(r.path, in, n))
				return -MERR_RANGE;
			*u = r;
			return 0;
		}
		if (n >= 2 && in[0] == '/' && in[1] == '/') {
			authority = true;
			in += 2;
			n -= 2;
		}
	} else {
		if (!base)
			return -MERR_INVAL;
		r = *base;
		if (n >= 2 && in[0] == '/' && in[1] == '/') {
			authority = true;
			in += 2;
			n -= 2;
			memset(r.host, 0, sizeof(r.host));
		}
	}
	if (authority) {
		size_t h = 0, k = 0;
		u32 port = 0;

		r.port = 0;
		while (k < n && in[k] != '/' && in[k] != '?' && in[k] != ':') {
			const char c = (char)mos_tolower(in[k]);

			if (!host_char(c) || h + 1 >= sizeof(r.host))
				return -MERR_INVAL;     /* includes user@host */
			r.host[h++] = c;
			k++;
		}
		r.host[h] = '\0';
		if (k < n && in[k] == ':') {
			for (k++; k < n && in[k] >= '0' && in[k] <= '9'; k++) {
				port = port * 10 + (u32)(in[k] - '0');
				if (port > 65535)
					return -MERR_INVAL;
			}
			if (k < n && in[k] != '/' && in[k] != '?')
				return -MERR_INVAL;
			r.port = (u16)port;
		}
		if (!h && r.scheme != BR_FILE)
			return -MERR_INVAL;
		in += k;
		n -= k;
		r.path[0] = '\0';
		if ((!n || in[0] != '/') && path_add(r.path, "/", 1))
			return -MERR_RANGE;
		if (path_add(r.path, in, n))
			return -MERR_RANGE;
	} else if (n && in[0] == '/') {
		r.path[0] = '\0';
		if (path_add(r.path, in, n))
			return -MERR_RANGE;
	} else if (n) {
		/* Relative: replace the query, or everything after the last slash. */
		char *q = strchr(r.path, '?');

		if (q)
			*q = '\0';
		if (in[0] != '?') {
			char *slash = strrchr(r.path, '/');

			if (slash)
				slash[1] = '\0';
			else
				mos_strlcpy(r.path, "/", sizeof(r.path));
		}
		if (path_add(r.path, in, n))
			return -MERR_RANGE;
	}
	if (!r.port)
		r.port = r.scheme == BR_HTTPS ? 443 : 80;
	if ((r.scheme == BR_HTTP || r.scheme == BR_HTTPS) && !r.host[0])
		return -MERR_INVAL;
	if (!r.path[0])
		mos_strlcpy(r.path, "/", sizeof(r.path));
	normalise(r.path);
	*u = r;
	return 0;
}

void br_url_format(const struct br_url *u, char *out, size_t cap)
{
	const bool web = u->scheme == BR_HTTP || u->scheme == BR_HTTPS;
	const u16 def = u->scheme == BR_HTTPS ? 443 : 80;

	if (u->scheme == BR_ABOUT)
		mos_snprintf(out, cap, "about:%s", u->path + 1);
	else if (web && u->port != def)
		mos_snprintf(out, cap, "%s://%s:%u%s", u->scheme == BR_HTTPS ? "https" : "http",
			     u->host, u->port, u->path);
	else
		mos_snprintf(out, cap, "%s://%s%s", web ? (u->scheme == BR_HTTPS ? "https" : "http") : "file",
			     web ? u->host : "", u->path);
}

/* ---- HTTP -------------------------------------------------------------------- */

int br_http_request(const struct br_url *u, char *out, size_t cap)
{
	char port[8] = "";
	int n;

	if (u->port != (u->scheme == BR_HTTPS ? 443 : 80))
		mos_snprintf(port, sizeof(port), ":%u", u->port);
	n = mos_snprintf(out, cap,
			 "GET %s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: PocketWeb/1\r\n"
			 "Accept: text/html, text/plain, image/png, image/bmp\r\n"
			 "Accept-Encoding: identity\r\nConnection: close\r\n\r\n", u->path, u->host, port);
	return n > 0 && (size_t)n < cap ? n : -1;
}

enum { R_STATUS, R_HEADER, R_BODY, R_CHUNK_SIZE, R_CHUNK_DATA, R_CHUNK_END, R_TRAILER };

void br_resp_init(struct br_resp *r, u8 *body, u32 cap)
{
	memset(r, 0, sizeof(*r));
	r->body = body;
	r->cap = cap;
}

static void fail(struct br_resp *r, const char *why)
{
	r->error = why;
	r->done = true;
}

static void header(struct br_resp *r, char *line)
{
	char *v = strchr(line, ':');

	if (!v)
		return;
	*v++ = '\0';
	while (*v == ' ' || *v == '\t')
		v++;
	for (size_t n = strlen(v); n && (v[n - 1] == ' ' || v[n - 1] == '\t'); n--)
		v[n - 1] = '\0';
	if (!mos_strcasecmp(line, "content-length")) {
		u64 n = 0;

		if (!*v)
			fail(r, "bad Content-Length");
		for (; *v; v++) {
			if (*v < '0' || *v > '9' || n > (1ull << 40)) {
				fail(r, "bad Content-Length");
				return;
			}
			n = n * 10 + (u64)(*v - '0');
		}
		r->have_len = true;
		r->left = n;
	} else if (!mos_strcasecmp(line, "transfer-encoding")) {
		if (!mos_strcasecmp(v, "chunked"))
			r->chunked = true;
		else if (mos_strcasecmp(v, "identity"))
			fail(r, "unsupported transfer encoding");
	} else if (!mos_strcasecmp(line, "content-encoding")) {
		if (mos_strcasecmp(v, "identity") && *v)
			fail(r, "the server compressed the page, which is not supported");
	} else if (!mos_strcasecmp(line, "content-type")) {
		size_t i = 0;

		while (v[i] && v[i] != ';' && v[i] != ' ' && i < sizeof(r->ctype) - 1) {
			r->ctype[i] = (char)mos_tolower(v[i]);
			i++;
		}
		r->ctype[i] = '\0';
		for (char *q = v; *q; q++)
			*q = (char)mos_tolower(*q);
		r->latin1 = strstr(v, "8859-1") || strstr(v, "1252");
	} else if (!mos_strcasecmp(line, "location")) {
		mos_strlcpy(r->location, v, sizeof(r->location));
	}
}

static u32 keep(struct br_resp *r, const u8 *data, u64 n)
{
	const u32 room = r->cap - r->len, m = n < room ? (u32)n : room;

	memcpy(r->body + r->len, data, m);
	r->len += m;
	if (m < n) {
		r->truncated = true;
		r->done = true;
	}
	return m;
}

static void line_done(struct br_resp *r)
{
	char *l = r->line;

	switch (r->state) {
	case R_STATUS:
		if (mos_strncasecmp(l, "HTTP/1.", 7) || l[8] != ' ' || l[9] < '1' || l[9] > '5' ||
		    l[10] < '0' || l[10] > '9' || l[11] < '0' || l[11] > '9') {
			fail(r, "not an HTTP response");
			return;
		}
		r->status = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
		r->state = R_HEADER;
		break;
	case R_HEADER:
		if (*l) {
			header(r, l);
		} else if (r->status < 200) {
			r->state = R_STATUS;            /* 100 Continue and friends */
		} else if (r->status == 204 || r->status == 304) {
			r->done = true;
		} else if (r->chunked) {
			r->state = R_CHUNK_SIZE;
		} else {
			r->state = R_BODY;
			r->done = r->done || (r->have_len && !r->left);
		}
		break;
	case R_CHUNK_SIZE: {
		u64 n = 0;
		int digits = 0;

		for (; *l; l++, digits++) {
			const char c = (char)(*l | 32);
			int v = *l >= '0' && *l <= '9' ? *l - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;

			if (v < 0)
				break;
			if (digits >= 12) {
				fail(r, "bad chunk size");
				return;
			}
			n = n * 16 + (u64)v;
		}
		if (!digits || (*l && *l != ';' && *l != ' ')) {
			fail(r, "bad chunk size");
			return;
		}
		r->left = n;
		r->state = n ? R_CHUNK_DATA : R_TRAILER;
		break;
	}
	case R_CHUNK_END:
		if (*l)
			fail(r, "bad chunk");
		r->state = R_CHUNK_SIZE;
		break;
	case R_TRAILER:
		if (!*l)
			r->done = true;
		break;
	}
}

void br_resp_feed(struct br_resp *r, const u8 *data, size_t n)
{
	size_t i = 0;

	while (i < n && !r->done) {
		if (r->state == R_BODY) {
			const u64 m = r->have_len && r->left < n - i ? r->left : n - i;

			i += keep(r, data + i, m);
			if (r->have_len) {
				r->left -= m;
				if (!r->left)
					r->done = true;
			}
		} else if (r->state == R_CHUNK_DATA) {
			const u64 m = r->left < n - i ? r->left : n - i;

			i += keep(r, data + i, m);
			r->left -= m;
			if (!r->left && !r->done)
				r->state = R_CHUNK_END;
		} else {
			const u8 c = data[i++];

			if (++r->header_bytes > 32 * 1024 && r->state <= R_HEADER) {
				fail(r, "response headers too long");
			} else if (c == '\n') {
				if (r->linelen && r->line[r->linelen - 1] == '\r')
					r->linelen--;
				r->line[r->linelen] = '\0';
				r->linelen = 0;
				line_done(r);
			} else if (r->linelen < sizeof(r->line) - 1) {
				r->line[r->linelen++] = (char)c;    /* over-long lines are cut */
			}
		}
	}
}

/* The server closed the connection. */
void br_resp_eof(struct br_resp *r)
{
	if (r->done)
		return;
	if (r->state < R_BODY)
		fail(r, "the server closed the connection without an answer");
	else if (r->state != R_BODY || r->have_len)
		r->truncated = r->done = true;
	else
		r->done = true;
}

/* ---- DNS --------------------------------------------------------------------- */

bool br_parse_ip(const char *s, u32 *ip)
{
	u32 v = 0;

	for (int part = 0; part < 4; part++) {
		u32 n = 0;
		int digits = 0;

		while (*s >= '0' && *s <= '9' && digits < 3) {
			n = n * 10 + (u32)(*s++ - '0');
			digits++;
		}
		if (!digits || n > 255 || *s != (part < 3 ? '.' : '\0'))
			return false;
		s += part < 3;
		v = v << 8 | n;
	}
	*ip = v;
	return true;
}

int br_dns_query(u8 *out, size_t cap, u16 id, const char *name)
{
	size_t n = 12;

	if (cap < 12 + strlen(name) + 2 + 4)
		return -1;
	memset(out, 0, 12);
	net_put16(out, id);
	out[2] = 1;                             /* recursion desired */
	net_put16(out + 4, 1);
	while (*name) {
		const char *dot = strchr(name, '.');
		const size_t l = dot ? (size_t)(dot - name) : strlen(name);

		if (!l || l > 63)
			return -1;
		out[n++] = (u8)l;
		memcpy(out + n, name, l);
		n += l;
		name += l + (dot != NULL);
	}
	out[n++] = 0;
	net_put16(out + n, 1);
	net_put16(out + n + 2, 1);
	return (int)n + 4;
}

/* Offset after the (possibly compressed) name at `at`, or 0. */
static size_t skip_name(const u8 *r, size_t len, size_t at)
{
	while (at < len) {
		if (!r[at])
			return at + 1;
		if ((r[at] & 0xC0) == 0xC0)
			return at + 2 <= len ? at + 2 : 0;
		at += 1u + r[at];
	}
	return 0;
}

int br_dns_reply(const u8 *r, size_t len, u16 id, u32 *ip)
{
	size_t at = 12;
	u32 an;

	if (len < 12 || net_get16(r) != id || !(r[2] & 0x80) || (r[3] & 15))
		return -1;
	for (u32 q = net_get16(r + 4); q; q--)
		if (!(at = skip_name(r, len, at)) || (at += 4) > len)
			return -1;
	for (an = net_get16(r + 6); an; an--) {
		u32 type, rdlen;

		if (!(at = skip_name(r, len, at)) || at + 10 > len)
			return -1;
		type = net_get16(r + at);
		rdlen = net_get16(r + at + 8);
		at += 10;
		if (rdlen > len - at)
			return -1;
		if (type == 1 && rdlen == 4) {
			*ip = net_get32(r + at);
			return 0;
		}
		at += rdlen;                    /* CNAME: the address follows */
	}
	return -1;
}
