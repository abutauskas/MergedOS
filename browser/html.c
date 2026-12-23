/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * HTML subset to token stream. One forward pass, no tree, no recursion: open
 * elements are a fixed stack of saved styles, scripts and style sheets are
 * skipped, and whatever does not fit sets `truncated`.
 */
#include "browser/browser.h"
#include "ui/ui.h"

#define DEPTH    48
#define WORD_MAX 160
#define ATTR_MAX BR_URL_MAX

struct style {
	u8 style, size, align, indent;
	u16 link;
	u32 color;
};

struct frame {
	u32 tag;                        /* hash of the element name */
	struct style saved;
	u16 counter;                    /* ordered list position */
	u8 ordered;
};

struct parser {
	struct br_doc *d;
	const u8 *s;
	size_t len, pos;
	bool latin1, space, title, full;
	struct style st;
	struct frame stack[DEPTH];
	int depth, tables;
	char word[WORD_MAX + 8];
	int wlen;
};

/* ---- output ------------------------------------------------------------------ */

static u32 add_text(struct parser *p, const char *s, size_t n)
{
	struct br_doc *d = p->d;
	const u32 off = d->ntext;

	if (n + 1 > BR_TEXT_MAX - d->ntext) {
		d->truncated = p->full = true;
		return 0;
	}
	memcpy(d->text + off, s, n);
	d->text[off + n] = '\0';
	d->ntext += (u32)n + 1;
	return off;
}

static struct br_tok *emit(struct parser *p, enum br_tok_type type)
{
	struct br_doc *d = p->d;
	struct br_tok *t;

	if (d->ntok >= BR_TOKS_MAX) {
		d->truncated = p->full = true;
		return NULL;
	}
	t = &d->tok[d->ntok++];
	*t = (struct br_tok){ .type = (u8)type, .style = p->st.style, .size = p->st.size,
			      .align = p->st.align, .indent = p->st.indent, .link = p->st.link,
			      .color = p->st.color };
	return t;
}

static void flush_word(struct parser *p)
{
	struct br_tok *t;
	u32 off;

	if (!p->wlen)
		return;
	off = add_text(p, p->word, (size_t)p->wlen);
	if (!p->full && (t = emit(p, BT_TEXT))) {
		t->off = off;
		t->len = (u16)p->wlen;
		if (p->space)
			t->style |= BS_SPACE;
	}
	p->wlen = 0;
	p->space = false;
}

/* A new line; gap: with blank space before it. Repeated blocks collapse. */
static void block(struct parser *p, bool gap)
{
	struct br_doc *d = p->d;
	struct br_tok *t;

	flush_word(p);
	p->space = false;
	if (d->ntok && d->tok[d->ntok - 1].type == BT_BLOCK) {
		t = &d->tok[d->ntok - 1];
		t->style |= gap ? BS_GAP : 0;
		t->align = p->st.align;
		return;
	}
	if ((t = emit(p, BT_BLOCK)) && gap)
		t->style |= BS_GAP;
}

static void put_cp(struct parser *p, u32 cp)
{
	char enc[4];
	int n;

	/* The 5x7 font has ASCII and Latin-1: spell out the usual extras. */
	switch (cp) {
	case 0x201C: case 0x201D: case 0x201E: cp = '"'; break;
	case 0x2026: put_cp(p, '.'); put_cp(p, '.'); cp = '.'; break;
	case 0x2022: cp = '*'; break;
	case 0x20AC: cp = 'E'; break;
	default: break;
	}
	if (p->title) {
		size_t at = strlen(p->d->title);

		n = utf8_encode(cp < 32 ? ' ' : cp, enc);
		if (at + (size_t)n < sizeof(p->d->title) && (cp > 32 || (at && p->d->title[at - 1] != ' '))) {
			memcpy(p->d->title + at, enc, (size_t)n);
			p->d->title[at + (size_t)n] = '\0';
		}
		return;
	}
	if (p->st.style & BS_PRE) {
		if (cp == '\r')
			return;
		if (cp == '\n') {
			flush_word(p);
			emit(p, BT_BREAK);
			return;
		}
		if (cp == '\t') {
			do
				put_cp(p, ' ');
			while (p->wlen % 8 && p->wlen < WORD_MAX);
			return;
		}
		if (cp < 32)
			return;
	} else if (cp <= 32) {
		flush_word(p);
		p->space = true;
		return;
	}
	n = utf8_encode(cp == 0xA0 ? ' ' : cp, enc);
	memcpy(p->word + p->wlen, enc, (size_t)n);
	p->wlen += n;
	if (p->wlen >= WORD_MAX)
		flush_word(p);
}

/* ---- characters and entities -------------------------------------------------- */

/* One character at *i: UTF-8, or Latin-1 when declared or not valid UTF-8. */
static u32 decode(const u8 *s, size_t len, size_t *i, bool latin1)
{
	const u8 c = s[*i];
	int extra = c >= 0xF0 && c < 0xF5 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
	char tmp[5] = { 0 };
	const char *q = tmp;
	u32 cp;

	(*i)++;
	if (c < 0x80)
		return c;
	if (latin1 || !extra || c >= 0xF5 || (size_t)extra > len - *i)
		return c;
	for (int k = 0; k < extra; k++)
		if ((s[*i + (size_t)k] & 0xC0) != 0x80)
			return c;
	memcpy(tmp, s + *i - 1, (size_t)extra + 1);
	cp = utf8_next(&q);
	*i += (size_t)extra;
	return cp;
}

/* "&...;" at s[*i] == '&'. Returns the code point ('&' itself if not one). */
static u32 entity(const u8 *s, size_t len, size_t *i)
{
	static const char latin[] =
		"nbsp iexcl cent pound curren yen brvbar sect uml copy ordf laquo not shy reg macr "
		"deg plusmn sup2 sup3 acute micro para middot cedil sup1 ordm raquo frac14 frac12 "
		"frac34 iquest Agrave Aacute Acirc Atilde Auml Aring AElig Ccedil Egrave Eacute Ecirc "
		"Euml Igrave Iacute Icirc Iuml ETH Ntilde Ograve Oacute Ocirc Otilde Ouml times "
		"Oslash Ugrave Uacute Ucirc Uuml Yacute THORN szlig agrave aacute acirc atilde auml "
		"aring aelig ccedil egrave eacute ecirc euml igrave iacute icirc iuml eth ntilde "
		"ograve oacute ocirc otilde ouml divide oslash ugrave uacute ucirc uuml yacute thorn "
		"yuml ";
	static const struct { const char *n; u16 cp; } other[] = {
		{ "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
		{ "ndash", 0x2013 }, { "mdash", 0x2014 }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 },
		{ "ldquo", 0x201C }, { "rdquo", 0x201D }, { "bull", 0x2022 }, { "hellip", 0x2026 },
		{ "trade", 'T' }, { "euro", 0x20AC },
	};
	size_t j = *i + 1;
	char name[10];
	int n = 0;
	u32 cp = 0;

	(*i)++;
	if (j < len && s[j] == '#') {
		const bool hex = j + 1 < len && (s[j + 1] | 32) == 'x';
		int digits = 0;

		for (j += hex ? 2 : 1; j < len; j++, digits++) {
			const u8 c = s[j], l = c | 32;
			int v = c >= '0' && c <= '9' ? c - '0' : hex && l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;

			if (v < 0)
				break;
			if (cp <= 0x10FFFF)
				cp = cp * (hex ? 16 : 10) + (u32)v;
		}
		if (!digits)
			return '&';
		*i = j + (j < len && s[j] == ';');
		return cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000) ? 0xFFFD : cp;
	}
	while (j < len && n < 8 && (((s[j] | 32) >= 'a' && (s[j] | 32) <= 'z') || (s[j] >= '0' && s[j] <= '9')))
		name[n++] = (char)s[j++];
	name[n] = '\0';
	if (j >= len || s[j] != ';' || !n)
		return '&';
	for (size_t k = 0; k < ARRAY_SIZE(other); k++)
		if (!strcmp(name, other[k].n)) {
			*i = j + 1;
			return other[k].cp;
		}
	cp = 160;
	for (const char *q = latin; *q; cp++) {
		const char *e = strchr(q, ' ');

		if ((size_t)(e - q) == (size_t)n && !memcmp(q, name, (size_t)n)) {
			*i = j + 1;
			return cp;
		}
		q = e + 1;
	}
	return '&';
}

/* ---- tags --------------------------------------------------------------------- */

struct attrs {
	char href[ATTR_MAX], src[ATTR_MAX], alt[96], color[16], bg[16], text[16], link[16],
	     align[12], span[8], border[8], charset[48];
};

static void attr_store(struct parser *p, struct attrs *a, const char *name, size_t vs, size_t ve)
{
	const struct { const char *name; char *out; size_t cap; } t[] = {
		{ "href", a->href, sizeof(a->href) }, { "src", a->src, sizeof(a->src) },
		{ "alt", a->alt, sizeof(a->alt) }, { "color", a->color, sizeof(a->color) },
		{ "bgcolor", a->bg, sizeof(a->bg) }, { "text", a->text, sizeof(a->text) },
		{ "link", a->link, sizeof(a->link) }, { "align", a->align, sizeof(a->align) },
		{ "colspan", a->span, sizeof(a->span) }, { "border", a->border, sizeof(a->border) },
		{ "charset", a->charset, sizeof(a->charset) }, { "content", a->charset, sizeof(a->charset) },
	};

	for (size_t k = 0; k < ARRAY_SIZE(t); k++) {
		size_t i = vs, n = 0;

		if (strcmp(name, t[k].name))
			continue;
		while (i < ve) {
			char enc[4];
			u32 cp = p->s[i] == '&' ? entity(p->s, ve, &i) : decode(p->s, ve, &i, p->latin1);
			int m = utf8_encode(cp < 32 ? ' ' : cp, enc);

			if (n + (size_t)m >= t[k].cap) {
				if (t[k].out == a->href || t[k].out == a->src)
					n = 0;          /* a cut URL would be another URL */
				break;
			}
			memcpy(t[k].out + n, enc, (size_t)m);
			n += (size_t)m;
		}
		t[k].out[n] = '\0';
	}
}

static bool is_space(u8 c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/* Read attributes up to and including '>'. */
static void read_attrs(struct parser *p, struct attrs *a)
{
	const u8 *s = p->s;
	size_t i = p->pos;

	memset(a, 0, sizeof(*a));
	while (i < p->len && s[i] != '>') {
		char name[12];
		size_t n = 0, vs, ve;

		if (is_space(s[i]) || s[i] == '/' || s[i] == '=') {
			i++;
			continue;
		}
		while (i < p->len && !is_space(s[i]) && s[i] != '=' && s[i] != '>' && s[i] != '/') {
			if (n < sizeof(name) - 1)
				name[n++] = (char)mos_tolower((char)s[i]);
			i++;
		}
		name[n] = '\0';
		while (i < p->len && is_space(s[i]))
			i++;
		if (i >= p->len || s[i] != '=')
			continue;
		i++;
		while (i < p->len && is_space(s[i]))
			i++;
		if (i < p->len && (s[i] == '"' || s[i] == '\'')) {
			const u8 q = s[i++];

			vs = i;
			while (i < p->len && s[i] != q)
				i++;
			ve = i;
			i += i < p->len;
		} else {
			vs = i;
			while (i < p->len && !is_space(s[i]) && s[i] != '>')
				i++;
			ve = i;
		}
		attr_store(p, a, name, vs, ve);
	}
	p->pos = i + (i < p->len);
}

static u32 parse_color(const char *s)
{
	static const struct { const char *n; u32 c; } named[] = {
		{ "black", 0 }, { "white", 0xFFFFFF }, { "red", 0xFF0000 }, { "green", 0x008000 },
		{ "blue", 0x0000FF }, { "yellow", 0xFFFF00 }, { "gray", 0x808080 }, { "grey", 0x808080 },
		{ "silver", 0xC0C0C0 }, { "maroon", 0x800000 }, { "navy", 0x000080 }, { "teal", 0x008080 },
		{ "purple", 0x800080 }, { "olive", 0x808000 }, { "lime", 0x00FF00 }, { "aqua", 0x00FFFF },
		{ "fuchsia", 0xFF00FF }, { "orange", 0xFFA500 },
	};
	u32 v = 0;
	size_t n = 0;

	for (size_t k = 0; k < ARRAY_SIZE(named); k++)
		if (!mos_strcasecmp(s, named[k].n))
			return named[k].c;
	if (*s == '#')
		s++;
	for (; s[n]; n++) {
		const char l = (char)(s[n] | 32);
		int d = s[n] >= '0' && s[n] <= '9' ? s[n] - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;

		if (d < 0 || n >= 6)
			return BR_COLOR_NONE;
		v = v * 16 + (u32)d;
	}
	if (n == 3)
		v = ((v & 0xF00) * 0x1100) | ((v & 0xF0) * 0x110) | ((v & 0xF) * 0x11);
	else if (n != 6)
		return BR_COLOR_NONE;
	return v;
}

static u32 hash(const char *s)
{
	u32 h = 2166136261u;

	while (*s)
		h = (h ^ (u8)*s++) * 16777619u;
	return h;
}

static struct frame *push(struct parser *p, const char *name)
{
	struct frame *f;

	if (p->depth >= DEPTH)
		return NULL;
	f = &p->stack[p->depth++];
	*f = (struct frame){ hash(name), p->st, 0, 0 };
	return f;
}

/* Close the innermost element of that name (and anything left open inside it). */
static void pop(struct parser *p, const char *name)
{
	const u32 h = hash(name);

	for (int i = p->depth - 1; i >= 0; i--)
		if (p->stack[i].tag == h) {
			p->st = p->stack[i].saved;
			p->depth = i;
			return;
		}
}

static bool one_of(const char *name, const char *list)
{
	const size_t n = strlen(name);

	for (const char *q = list; *q;) {
		const char *e = strchr(q, ' ');
		const size_t m = e ? (size_t)(e - q) : strlen(q);

		if (m == n && !memcmp(q, name, n))
			return true;
		q += m + (e != NULL);
	}
	return false;
}

/* <script>, <style> ...: their content is not text. */
static void skip_element(struct parser *p, const char *name)
{
	const size_t n = strlen(name);

	for (; p->pos + n + 2 <= p->len; p->pos++)
		if (p->s[p->pos] == '<' && p->s[p->pos + 1] == '/' &&
		    !mos_strncasecmp((const char *)p->s + p->pos + 2, name, n)) {
			return;
		}
	p->pos = p->len;
}

static void set_align(struct parser *p, const char *align)
{
	if (!mos_strcasecmp(align, "center"))
		p->st.align = 1;
	else if (!mos_strcasecmp(align, "right"))
		p->st.align = 2;
	else if (*align)
		p->st.align = 0;
}

static void list_item(struct parser *p)
{
	char mark[12];
	struct br_tok *t;
	u32 off;
	int n;

	block(p, false);
	mos_strlcpy(mark, "*", sizeof(mark));
	for (int i = p->depth - 1; i >= 0; i--)
		if (p->stack[i].tag == hash("ul") || p->stack[i].tag == hash("ol")) {
			if (p->stack[i].ordered)
				mos_snprintf(mark, sizeof(mark), "%u.", (unsigned)++p->stack[i].counter);
			break;
		}
	n = (int)strlen(mark);
	off = add_text(p, mark, (size_t)n);
	if (!p->full && (t = emit(p, BT_TEXT))) {
		t->off = off;
		t->len = (u16)n;
	}
	p->space = true;
}

static void open_tag(struct parser *p, const char *name, struct attrs *a)
{
	struct br_doc *d = p->d;
	struct br_tok *t;
	struct frame *f;
	const bool heading = name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2];

	if (one_of(name, "br")) {
		flush_word(p);
		p->space = false;
		emit(p, BT_BREAK);
	} else if (one_of(name, "hr")) {
		block(p, false);
		emit(p, BT_HR);
	} else if (one_of(name, "img")) {
		flush_word(p);
		if (d->nimg < BR_IMAGES_MAX && a->src[0]) {
			struct br_image *im = &d->img[d->nimg];

			memset(im, 0, sizeof(*im));
			im->src = add_text(p, a->src, strlen(a->src));
			im->alt = add_text(p, a->alt, strlen(a->alt));
			if (!p->full && (t = emit(p, BT_IMG))) {
				t->off = d->nimg++;
				if (p->space)
					t->style |= BS_SPACE;
			}
			p->space = false;
		} else {
			for (const char *s = a->alt; *s;)
				put_cp(p, utf8_next(&s));
		}
	} else if (one_of(name, "body")) {
		d->bg = parse_color(a->bg);
		d->fg = parse_color(a->text);
		d->linkc = parse_color(a->link);
	} else if (one_of(name, "meta")) {
		if (strstr(a->charset, "8859-1") || strstr(a->charset, "1252"))
			p->latin1 = true;
	} else if (one_of(name, "title")) {
		p->title = true;
	} else if (one_of(name, "table")) {
		block(p, true);
		if (p->tables < BR_TABLE_DEPTH && push(p, name)) {
			p->tables++;
			set_align(p, "left");
			if ((t = emit(p, BT_TABLE)))
				t->aux = a->border[0] && strcmp(a->border, "0");
		}
	} else if (one_of(name, "tr")) {
		if (p->tables) {
			block(p, false);
			emit(p, BT_ROW);
		}
	} else if (one_of(name, "td th")) {
		if (p->tables) {
			int span = 0;

			flush_word(p);
			pop(p, "td");
			pop(p, "th");
			push(p, name);
			set_align(p, "left");
			p->st.style &= (u8)~BS_BOLD;
			if (name[1] == 'h') {
				p->st.style |= BS_BOLD;
				p->st.align = 1;
			}
			set_align(p, a->align);
			for (const char *s = a->span; *s >= '0' && *s <= '9' && span < 100; s++)
				span = span * 10 + *s - '0';
			if ((t = emit(p, BT_CELL)))
				t->aux = (u8)MOS_MAX(1, MOS_MIN(span, BR_COLS_MAX));
			p->space = false;
		}
	} else if (one_of(name, "a")) {
		flush_word(p);
		pop(p, "a");
		if (push(p, name) && a->href[0] && d->nlinks < BR_LINKS_MAX) {
			const u32 off = add_text(p, a->href, strlen(a->href));

			if (!p->full) {
				d->links[d->nlinks] = off;
				p->st.link = (u16)++d->nlinks;
				p->st.style |= BS_UNDER;
			}
		}
	} else if (one_of(name, "b strong u i em font span code tt cite")) {
		flush_word(p);
		if (push(p, name)) {
			if (name[0] == 'b' || name[0] == 's')
				p->st.style |= one_of(name, "span") ? 0 : BS_BOLD;
			if (name[0] == 'u')
				p->st.style |= BS_UNDER;
			if (parse_color(a->color) != BR_COLOR_NONE)
				p->st.color = parse_color(a->color);
		}
	} else if (heading) {
		block(p, true);
		pop(p, "p");
		if (push(p, name)) {
			p->st.size = name[1] == '1' ? 2 : name[1] <= '3' ? 1 : 0;
			p->st.style |= BS_BOLD;
			set_align(p, a->align);
		}
		block(p, false);
	} else if (one_of(name, "p")) {
		block(p, true);
		pop(p, "p");
		if (push(p, name))
			set_align(p, a->align);
		block(p, false);
	} else if (one_of(name, "div center pre blockquote ul ol dd dt address article section header footer nav main form caption dl")) {
		block(p, one_of(name, "pre blockquote dl") ||
			 (one_of(name, "ul ol") && !p->st.indent));
		if ((f = push(p, name))) {
			set_align(p, one_of(name, "center") ? "center" : a->align);
			if (one_of(name, "ul ol blockquote dd") && p->st.indent < 8)
				p->st.indent++;
			f->ordered = one_of(name, "ol");
			if (one_of(name, "pre"))
				p->st.style |= BS_PRE;
		}
		block(p, false);
		/* A newline right after <pre> is not part of the text. */
		if (one_of(name, "pre")) {
			if (p->pos < p->len && p->s[p->pos] == '\r')
				p->pos++;
			if (p->pos < p->len && p->s[p->pos] == '\n')
				p->pos++;
		}
	} else if (one_of(name, "li")) {
		list_item(p);
	}
}

static void close_tag(struct parser *p, const char *name)
{
	if (one_of(name, "title")) {
		p->title = false;
	} else if (one_of(name, "a b strong u i em font span code tt cite")) {
		flush_word(p);
		pop(p, name);
	} else if (one_of(name, "td th")) {
		flush_word(p);
		pop(p, name);
	} else if (one_of(name, "table")) {
		flush_word(p);
		if (p->tables) {
			p->tables--;
			pop(p, name);
			emit(p, BT_TABLE_END);
			block(p, true);
		}
	} else if (one_of(name, "tr li")) {
		block(p, false);
	} else if ((name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) ||
		   one_of(name, "p pre blockquote ul ol dl div center dd dt address article section header footer nav main form caption")) {
		flush_word(p);
		pop(p, name);
		block(p, name[0] == 'h' || one_of(name, "p pre blockquote dl") ||
			 (one_of(name, "ul ol") && !p->st.indent));
	}
}

/* At '<'. False: it is not markup, only a less-than sign. */
static bool tag(struct parser *p)
{
	const u8 *s = p->s;
	size_t i = p->pos + 1;
	const bool closing = i < p->len && s[i] == '/';
	struct attrs a;
	char name[16];
	size_t n = 0;

	i += closing;
	if (!closing && i + 2 < p->len && s[i] == '!' && s[i + 1] == '-' && s[i + 2] == '-') {
		for (i += 3; i + 2 < p->len && !(s[i] == '-' && s[i + 1] == '-' && s[i + 2] == '>'); i++)
			;
		p->pos = i + 2 < p->len ? i + 3 : p->len;
		return true;
	}
	if (i < p->len && (s[i] == '!' || s[i] == '?')) {
		while (i < p->len && s[i] != '>')
			i++;
		p->pos = i + (i < p->len);
		return true;
	}
	if (i >= p->len || (s[i] | 32) < 'a' || (s[i] | 32) > 'z')
		return false;
	while (i < p->len && !is_space(s[i]) && s[i] != '>' && s[i] != '/') {
		if (n < sizeof(name) - 1)
			name[n++] = (char)mos_tolower((char)s[i]);
		i++;
	}
	name[n] = '\0';
	p->pos = i;
	read_attrs(p, &a);
	if (closing)
		close_tag(p, name);
	else if (one_of(name, "script style template iframe svg"))
		skip_element(p, name);
	else
		open_tag(p, name, &a);
	return true;
}

static void start(struct parser *p, struct br_doc *d, const u8 *s, size_t len, bool latin1)
{
	struct br_tok *tok = d->tok;
	char *text = d->text;

	memset(d, 0, sizeof(*d));
	d->tok = tok;
	d->text = text;
	d->bg = d->fg = d->linkc = BR_COLOR_NONE;
	d->ntext = 1;
	d->text[0] = '\0';
	memset(p, 0, sizeof(*p));
	p->d = d;
	p->s = s;
	p->len = len;
	p->latin1 = latin1;
	p->st.color = BR_COLOR_NONE;
	if (len >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3))
		p->pos = 3;
}

static void finish(struct parser *p)
{
	flush_word(p);
	while (p->tables) {
		p->tables--;
		emit(p, BT_TABLE_END);
	}
}

void br_parse_html(struct br_doc *d, const u8 *s, size_t len, bool latin1)
{
	struct parser p;

	start(&p, d, s, len, latin1);
	while (p.pos < len && !p.full) {
		if (s[p.pos] == '<' && tag(&p))
			continue;
		put_cp(&p, s[p.pos] == '&' ? entity(s, len, &p.pos) : decode(s, len, &p.pos, p.latin1));
	}
	finish(&p);
}

void br_parse_text(struct br_doc *d, const u8 *s, size_t len, bool latin1)
{
	struct parser p;

	start(&p, d, s, len, latin1);
	p.st.style = BS_PRE;
	while (p.pos < len && !p.full)
		put_cp(&p, decode(s, len, &p.pos, p.latin1));
	finish(&p);
}
