/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Tokens to boxes: word wrapping, alignment, list indents and tables. Tables
 * are a fixed stack (the parser never nests deeper than BR_TABLE_DEPTH);
 * column widths follow the amount of text in each column.
 */
#include "browser/browser.h"
#include "ui/ui.h"

struct table {
	int x0, x1;                     /* the surrounding region */
	int col_x[BR_COLS_MAX + 1];
	int ncols, col;
	int row_top, row_bottom;
	int ncell;                      /* cells of the current row */
	u8 cell_a[BR_COLS_MAX], cell_b[BR_COLS_MAX];
	bool border, in_cell;
};

struct lay {
	struct br_layout *l;
	const struct br_doc *d;
	int scale;
	int x0, x1;                     /* current region */
	int x, y, line_h;               /* pen */
	u32 line_first;                 /* first box of the current line */
	int align;
	int gap;                        /* blank space wanted before the next box */
	int top;                        /* region top: no gap there */
	struct table tab[BR_TABLE_DEPTH];
	int depth;
};

static struct br_box *add(struct lay *s, enum br_box_kind kind, int x, int y, int w, int h)
{
	struct br_layout *l = s->l;
	struct br_box *b;

	if (l->nbox >= BR_BOXES_MAX) {
		l->truncated = true;
		return NULL;
	}
	b = &l->box[l->nbox++];
	*b = (struct br_box){ .x = x, .y = y, .w = (u16)MOS_MAX(0, MOS_MIN(w, 0xFFFF)),
			      .h = (u16)MOS_MAX(0, MOS_MIN(h, 0xFFFF)), .kind = (u8)kind };
	return b;
}

static void end_line(struct lay *s)
{
	int shift = 0;

	if (!s->line_h)
		return;
	if (s->align)
		shift = MOS_MAX(0, s->x1 - s->x) / (s->align == 1 ? 2 : 1);
	for (u32 i = s->line_first; i < s->l->nbox; i++) {
		struct br_box *b = &s->l->box[i];

		b->x += shift;
		b->y += s->line_h - b->h;       /* share a baseline */
	}
	s->y += s->line_h;
	s->line_h = 0;
	s->line_first = s->l->nbox;
}

/* Start of a line at the current indent. */
static void begin_line(struct lay *s, const struct br_tok *t)
{
	if (s->line_h)
		return;
	if (s->gap && s->y > s->top)
		s->y += s->gap;
	s->gap = 0;
	s->x = MOS_MIN(s->x0 + t->indent * 4 * UI_GLYPH_W * s->scale, s->x1 - 8 * UI_GLYPH_W * s->scale);
	s->x = MOS_MAX(s->x, s->x0);
	s->align = t->align;
	s->line_first = s->l->nbox;
}

static void text_box(struct lay *s, const struct br_tok *t, u32 off, int len, int w, int scale)
{
	struct br_box *b = add(s, BB_TEXT, s->x, s->y, w, 10 * scale);

	if (!b)
		return;
	b->off = off;
	b->len = (u16)len;
	b->scale = (u8)scale;
	b->style = t->style;
	b->color = t->color;
	b->link = t->link;
}

static void word(struct lay *s, const struct br_tok *t)
{
	const int scale = s->scale + t->size, cw = UI_GLYPH_W * scale, lh = 11 * scale;
	const char *p = s->d->text + t->off, *end = p + t->len;
	int cells = 0;

	for (const char *q = p; q < end; cells++)
		(void)utf8_next(&q);
	if (s->line_h && (t->style & BS_SPACE) && !(t->style & BS_PRE)) {
		if (s->x + cw * (cells + 1) > s->x1)
			end_line(s);
		else {
			struct br_box *prev = s->l->nbox > s->line_first ? &s->l->box[s->l->nbox - 1] : NULL;

			if (prev && t->link && prev->link == t->link)
				prev->w = (u16)(prev->w + cw);  /* one underline, one target */
			s->x += cw;
		}
	} else if (s->line_h && s->x + cw * cells > s->x1 && (t->style & BS_PRE)) {
		end_line(s);
	}
	while (p < end && !s->l->truncated) {
		const char *q = p;
		int fit, n = 0;

		begin_line(s, t);
		fit = MOS_MAX(1, (s->x1 - s->x) / cw);
		while (q < end && n < fit) {
			(void)utf8_next(&q);
			n++;
		}
		if (q > end)
			q = end;
		text_box(s, t, (u32)(p - s->d->text), (int)(q - p), n * cw, scale);
		s->x += n * cw;
		s->line_h = MOS_MAX(s->line_h, lh);
		p = q;
		if (p < end)
			end_line(s);
	}
}

static void image(struct lay *s, const struct br_tok *t)
{
	const struct br_image *im = &s->d->img[t->off];
	const int cw = UI_GLYPH_W * s->scale, avail = MOS_MAX(16, s->x1 - s->x0);
	struct br_box *b;
	int w, h;

	if (im->w) {
		w = im->w * s->scale;           /* match the text size */
		h = im->h * s->scale;
		if (w > avail) {
			h = MOS_MAX(1, h * avail / w);
			w = avail;
		}
	} else {
		const char *alt = s->d->text + im->alt;

		w = MOS_MIN(avail, (MOS_MIN(ui_text_cells(alt), 40) + 2) * cw);
		h = 12 * s->scale;
	}
	if (s->line_h && s->x + w > s->x1)
		end_line(s);
	begin_line(s, t);
	if (s->x + w > s->x1)
		s->x = MOS_MAX(s->x0, s->x1 - w);
	b = add(s, BB_IMG, s->x, s->y, w, h);
	if (b) {
		b->img = (u8)t->off;
		b->link = t->link;
		b->scale = (u8)s->scale;
	}
	s->x += w;
	s->line_h = MOS_MAX(s->line_h, h);
}

/* ---- tables ------------------------------------------------------------------- */

static void end_cell(struct lay *s, struct table *t)
{
	if (!t->in_cell)
		return;
	end_line(s);
	t->row_bottom = MOS_MAX(t->row_bottom, s->y + 2 * s->scale);
	t->in_cell = false;
}

static void end_row(struct lay *s, struct table *t)
{
	end_cell(s, t);
	if (!t->ncell)
		return;
	for (int i = 0; t->border && i < t->ncell; i++) {
		const int a = t->col_x[t->cell_a[i]], b = t->col_x[t->cell_b[i]];
		const int h = t->row_bottom - t->row_top;
		struct br_box *r[4] = {
			add(s, BB_FILL, a, t->row_top, b - a, 1),
			add(s, BB_FILL, a, t->row_bottom, b - a + 1, 1),
			add(s, BB_FILL, a, t->row_top, 1, h),
			add(s, BB_FILL, b, t->row_top, 1, h),
		};

		for (int k = 0; k < 4; k++)
			if (r[k])
				r[k]->color = 0x808080;
	}
	t->row_top = t->row_bottom;
	t->ncell = 0;
	t->col = 0;
}

static void open_cell(struct lay *s, struct table *t, int span)
{
	const int pad = 3 * s->scale;
	int a, b;

	end_cell(s, t);
	if (t->col >= t->ncols || t->ncell >= BR_COLS_MAX)
		end_row(s, t);                  /* more cells than columns: wrap */
	a = t->col;
	b = MOS_MIN(t->ncols, a + MOS_MAX(1, span));
	t->col = b;
	t->cell_a[t->ncell] = (u8)a;
	t->cell_b[t->ncell++] = (u8)b;
	s->x0 = t->col_x[a] + pad;
	s->x1 = MOS_MAX(s->x0 + UI_GLYPH_W * s->scale, t->col_x[b] - pad);
	s->y = s->top = t->row_top + 2 * s->scale;
	s->gap = 0;
	s->line_first = s->l->nbox;
	t->in_cell = true;
}

/* Count the columns and weigh them by their longest cell. */
static void open_table(struct lay *s, u32 at)
{
	const struct br_doc *d = s->d;
	struct table *t = &s->tab[s->depth++];
	int weight[BR_COLS_MAX] = { 0 };
	int col = 0, cur = -1, span = 1, chars = 0, depth = 0, total = 0, width, x;

	memset(t, 0, sizeof(*t));
	t->border = d->tok[at].aux;
	t->ncols = 1;
	for (u32 i = at + 1; i <= d->ntok; i++) {
		const struct br_tok *k = i < d->ntok ? &d->tok[i] : NULL;
		const bool end = !k || (!depth && (k->type == BT_TABLE_END || k->type == BT_ROW ||
						   k->type == BT_CELL));

		if (end) {
			if (cur >= 0 && span == 1)
				weight[cur] = MOS_MAX(weight[cur], MOS_MIN(chars, 40));
			cur = -1;
			chars = 0;
		}
		if (!k || (!depth && k->type == BT_TABLE_END))
			break;
		if (k->type == BT_TABLE)
			depth++;
		else if (k->type == BT_TABLE_END)
			depth--;
		if (depth)
			continue;
		if (k->type == BT_ROW) {
			col = 0;
		} else if (k->type == BT_CELL) {
			cur = MOS_MIN(col, BR_COLS_MAX - 1);
			span = k->aux;
			col = MOS_MIN(col + span, BR_COLS_MAX);
			t->ncols = MOS_MAX(t->ncols, col);
		} else if (k->type == BT_TEXT) {
			chars += k->len + 1;
		} else if (k->type == BT_IMG) {
			chars += 12;
		}
	}
	end_line(s);
	if (s->y > s->top)
		s->y += 4 * s->scale;
	t->x0 = s->x0;
	t->x1 = s->x1;
	for (int i = 0; i < t->ncols; i++) {
		weight[i] = MOS_MAX(weight[i], 3);
		total += weight[i];
	}
	/* No wider than the text needs, at most the region. */
	width = MOS_MIN(s->x1 - s->x0, (total + 2 * t->ncols) * UI_GLYPH_W * s->scale);
	x = s->x0;
	if (d->tok[at].align == 1)
		x += (s->x1 - s->x0 - width) / 2;
	for (int i = 0, sum = 0; i <= t->ncols; i++) {
		t->col_x[i] = x + (int)((long)width * sum / total);
		if (i < t->ncols)
			sum += weight[i];
	}
	t->row_top = t->row_bottom = s->y;
	s->gap = 0;
}

static void close_table(struct lay *s)
{
	struct table *t = &s->tab[--s->depth];

	end_row(s, t);
	s->x0 = t->x0;
	s->x1 = t->x1;
	s->y = t->row_bottom + 4 * s->scale;
	s->line_first = s->l->nbox;
}

void br_layout(struct br_layout *l, const struct br_doc *d, int width, int scale)
{
	struct lay s;
	const int margin = 4 * scale;

	memset(&s, 0, sizeof(s));
	l->nbox = 0;
	l->truncated = false;
	l->width = width;
	s.l = l;
	s.d = d;
	s.scale = scale;
	s.x0 = margin;
	s.x1 = MOS_MAX(margin + 8 * UI_GLYPH_W * scale, width - margin);
	s.y = s.top = margin;
	for (u32 i = 0; i < d->ntok && !l->truncated; i++) {
		const struct br_tok *t = &d->tok[i];
		struct table *tb = s.depth ? &s.tab[s.depth - 1] : NULL;

		/* Content in a table but outside any cell gets one. */
		if (tb && !tb->in_cell && (t->type == BT_TEXT || t->type == BT_IMG || t->type == BT_HR ||
					   t->type == BT_TABLE))
			open_cell(&s, tb, 1);
		switch (t->type) {
		case BT_TEXT:
			word(&s, t);
			break;
		case BT_IMG:
			if (t->off < d->nimg)
				image(&s, t);
			break;
		case BT_BREAK:
			if (s.line_h)
				end_line(&s);
			else
				s.y += 11 * (scale + t->size);
			break;
		case BT_BLOCK:
			end_line(&s);
			if (t->style & BS_GAP)
				s.gap = 6 * scale;
			break;
		case BT_HR: {
			struct br_box *b;

			end_line(&s);
			b = add(&s, BB_FILL, s.x0, s.y + 3 * scale, s.x1 - s.x0, scale);
			if (b)
				b->color = 0x808080;
			s.y += 7 * scale;
			s.line_first = l->nbox;
			break;
		}
		case BT_TABLE:
			if (s.depth < BR_TABLE_DEPTH)
				open_table(&s, i);
			break;
		case BT_ROW:
			if (tb) {
				end_row(&s, tb);
				s.y = tb->row_top;
			}
			break;
		case BT_CELL:
			if (tb)
				open_cell(&s, tb, t->aux);
			break;
		case BT_TABLE_END:
			if (tb)
				close_table(&s);
			break;
		}
	}
	while (s.depth)
		close_table(&s);
	end_line(&s);
	l->height = s.y + margin;
}
