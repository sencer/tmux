/* $OpenBSD$ */

/*
 * Copyright 2026 Google LLC
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>

#include <ctype.h>
#include <limits.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"

/*
 * Window overlay showing jump hints for matching text in visible panes.
 *
 * Each covered pane is copied into a snapshot when the overlay is opened. The
 * visible text of the snapshot is matched against regular expressions and OSC
 * 8 hyperlinks, hints are assigned and the result is drawn into a second
 * screen which screen-redraw.c draws instead of the pane. The overlay is
 * closed when a key picks a match, it is cancelled or the layout changes.
 */

enum thumbs_position {
	THUMBS_LEFT,
	THUMBS_RIGHT
};

/* Pattern flags. */
#define THUMBS_URL 0x1		/* trim trailing punctuation */
#define THUMBS_HEX 0x2		/* must contain both a digit and a letter */
#define THUMBS_CAPTURES 0x4	/* use capture groups rather than whole match */
#define THUMBS_IPV6 0x8		/* must look like an IPv6 address */

struct thumbs_builtin {
	const char	*kind;
	const char	*pattern;
	const char	*need1;	/* skip unless this appears in the text */
	const char	*need2;
	int		 flags;
};
static const struct thumbs_builtin thumbs_builtins[] = {
	{ "url", "\\[[^]]*\\]\\(([^)]+)\\)", "](", NULL, THUMBS_CAPTURES },
	{ "url", "(https?://|git@|git://|ssh://|ftp://|file:///)[^ <>\"'`]+",
	  "://", "git@", THUMBS_URL },
	{ "path", "diff --git a/([^ ]+) b/([^ ]+)", "diff --git a/", NULL,
	  THUMBS_CAPTURES },
	{ "path", "--- a/([^ ]+)", "--- a/", NULL, THUMBS_CAPTURES },
	{ "path", "\\+\\+\\+ b/([^ ]+)", "+++ b/", NULL, THUMBS_CAPTURES },
	{ "hash", "sha256:([0-9a-f]{64})", "sha256:", NULL, THUMBS_CAPTURES },
	{ "path", "[A-Za-z0-9._@$~-]*(/[A-Za-z0-9._@$-]+)+", "/", NULL, 0 },
	{ "colour", "#[0-9a-fA-F]{6}", "#", NULL, 0 },
	{ "uuid",
	  "[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}",
	  "-", NULL, 0 },
	{ "hash", "Qm[0-9a-zA-Z]{44}", "Qm", NULL, 0 },
	{ "hash", "[0-9a-f]{7,64}", NULL, NULL, THUMBS_HEX },
	{ "ip", "[0-9]{1,3}(\\.[0-9]{1,3}){3}", ".", NULL, 0 },
	{ "ip", "[0-9a-fA-F]*:[0-9a-fA-F:]*:[0-9a-fA-F]+(%[A-Za-z0-9_]+)?", ":",
	  NULL, THUMBS_IPV6 },
	{ "address", "0x[0-9a-fA-F]+", "0x", NULL, 0 },
	{ "number", "[0-9]{4,}", NULL, NULL, 0 },
};

struct thumbs_pattern {
	regex_t		 re;
	char		*kind;
	const char	*need1;
	const char	*need2;
	int		 flags;
	u_int		 priority;
};

struct thumbs_cell_pos {
	u_int	x;
	u_int	y;
};

struct thumbs_link {
	size_t	 start;
	size_t	 end;
	char	*uri;
};

#define THUMBS_MAX_SPANS 9
struct thumbs_span {
	size_t	start;
	size_t	end;
};

struct thumbs_raw_match {
	size_t			 start;
	size_t			 end;
	u_int			 priority;
	int			 flags;
	const char		*kind;
	struct thumbs_span	 spans[THUMBS_MAX_SPANS];
	u_int			 nspans;
	char			*uri;
};

struct thumbs_match {
	u_int			 pane_idx;
	u_int			 pane_id;
	struct thumbs_cell_pos	*cells;
	u_int			 ncells;
	u_int			 start_x;
	u_int			 start_y;
	u_int			 first_row_width;
	char			*text;
	char			*kind;
	char			*hint;
	int			 chosen;
};

struct thumbs_chosen {
	char	*text;
	char	*kind;
	u_int	 pane_id;
};

struct thumbs_text {
	const char		*text;
	u_int			 match;
	RB_ENTRY(thumbs_text)	 entry;
};
RB_HEAD(thumbs_texts, thumbs_text);

struct thumbs_pane {
	u_int		 pane_id;
	int		 xoff;
	int		 yoff;
	u_int		 sx;
	u_int		 sy;
	struct screen	 snap;
	struct screen	 out;
};

struct thumbs_data {
	struct window		*w;
	struct cmd_find_state	 fs;
	u_int			 target_id;

	struct thumbs_pane	*panes;
	u_int			 npanes;
	u_int			 visible;

	struct thumbs_match	*matches;
	u_int			 nmatches;
	u_int			 matches_size;

	u_int			*order;
	u_int			 selected;

	struct thumbs_chosen	*chosen;
	u_int			 nchosen;
	u_int			 chosen_size;

	char			 typed[32];
	size_t			 typed_len;

	int			 multi;
	int			 mouse_down;
	int			 position;

	struct grid_cell	 hint_gc;
	struct grid_cell	 match_gc;
	struct grid_cell	 select_gc;
	struct grid_cell	 multi_gc;
	struct grid_cell	 dim_gc;
	struct grid_cell	 alternate_gc;

	struct args_command_state *cmd;
	struct args_command_state *upcase_cmd;
	struct args_command_state *multi_cmd;
};

static int
thumbs_text_cmp(struct thumbs_text *a, struct thumbs_text *b)
{
	return (strcmp(a->text, b->text));
}
RB_GENERATE_STATIC(thumbs_texts, thumbs_text, entry, thumbs_text_cmp);

static int
thumbs_is_word(int c)
{
	return (isalnum((u_char)c) || c == '_');
}

/* Check a match does not start or end in the middle of a word. */
static int
thumbs_word_bounded(const char *buf, size_t len, size_t start, size_t end)
{
	if (start > 0 && thumbs_is_word(buf[start]) &&
	    thumbs_is_word(buf[start - 1]))
		return (0);
	if (end < len && thumbs_is_word(buf[end - 1]) &&
	    thumbs_is_word(buf[end]))
		return (0);
	return (1);
}

/* Check a hex string has both digits and letters. */
static int
thumbs_check_hex(const char *s, size_t len)
{
	size_t	i;
	int	digit = 0, letter = 0;

	for (i = 0; i < len; i++) {
		if (isdigit((u_char)s[i]))
			digit = 1;
		else
			letter = 1;
	}
	return (digit && letter);
}

/*
 * Check an IPv6 address is not the end of a word (like std::max) or a time
 * (like 12:34:56): it must contain :: or a hex letter or at least three colons.
 */
static int
thumbs_check_ipv6(const char *buf, size_t start, size_t end)
{
	size_t	i;
	u_int	colons = 0;
	int	letter = 0;

	if (start > 0 && thumbs_is_word(buf[start - 1]))
		return (0);
	for (i = start; i < end && buf[i] != '%'; i++) {
		if (buf[i] == ':') {
			if (i > start && buf[i - 1] == ':')
				return (1);
			colons++;
		} else if (!isdigit((u_char)buf[i]))
			letter = 1;
	}
	return (letter || colons >= 3);
}

/* Get the unique hint letters from an alphabet. Returns the count. */
static u_int
thumbs_get_letters(const char *s, char *letters, size_t size)
{
	u_int	i, j, n = 0;
	char	c;

	for (i = 0; s[i] != '\0' && n < size; i++) {
		c = tolower((u_char)s[i]);
		if (!isgraph((u_char)c))
			continue;
		for (j = 0; j < n; j++) {
			if (letters[j] == c)
				break;
		}
		if (j == n)
			letters[n++] = c;
	}
	return (n);
}

/*
 * Generate count prefix-free hints. All hints have length len or len - 1,
 * where len is the shortest length with enough hints; as many hints as
 * possible are one letter shorter, and these come first.
 */
static char **
thumbs_generate_hints(const char *letters, u_int n, u_int count)
{
	char	**hints;
	u_int	  len = 1, total = n, keep = 0, i, j, idx, hlen;

	while (total < count) {
		total *= n;
		len++;
	}
	if (len > 1)
		keep = (total - count) / (n - 1);

	hints = xcalloc(count, sizeof *hints);
	for (i = 0; i < count; i++) {
		if (i < keep) {
			idx = i;
			hlen = len - 1;
		} else {
			idx = keep * n + (i - keep);
			hlen = len;
		}
		hints[i] = xmalloc(hlen + 1);
		hints[i][hlen] = '\0';
		for (j = hlen; j > 0; j--) {
			hints[i][j - 1] = letters[idx % n];
			idx /= n;
		}
	}
	return (hints);
}

/* Check if a string ends with an unbalanced closing bracket. */
static int
thumbs_unbalanced(const char *s, size_t len, char open, char close)
{
	size_t	i;
	int	depth = 0;

	if (len == 0 || s[len - 1] != close)
		return (0);
	for (i = 0; i < len - 1; i++) {
		if (s[i] == open)
			depth++;
		else if (s[i] == close)
			depth--;
	}
	return (depth <= 0);
}

/* Trim trailing punctuation and unbalanced closing brackets on URLs. */
static size_t
thumbs_trim_url_len(const char *s, size_t len)
{
	for (;;) {
		while (len > 0 && memchr(".,;:!?", s[len - 1], 6) != NULL)
			len--;
		if (!thumbs_unbalanced(s, len, '(', ')') &&
		    !thumbs_unbalanced(s, len, '[', ']'))
			return (len);
		len--;
	}
}

static int
thumbs_raw_match_cmp(const void *a, const void *b)
{
	const struct thumbs_raw_match	*ma = a, *mb = b;

	if (ma->start != mb->start)
		return (ma->start < mb->start ? -1 : 1);
	if (ma->end != mb->end)
		return (ma->end > mb->end ? -1 : 1);
	if (ma->priority != mb->priority)
		return (ma->priority < mb->priority ? -1 : 1);
	return (0);
}

/* Copy a pane's visible screen into dst, including any selection. */
static void
thumbs_snapshot_screen(struct screen *dst, struct screen *src)
{
	struct screen_write_ctx	 ctx;
	struct grid_cell	 gc, sel;
	u_int			 sx = screen_size_x(src);
	u_int			 sy = screen_size_y(src);
	u_int			 x, y;

	screen_init(dst, sx, sy, 0);
	screen_write_start(&ctx, dst);
	screen_write_fast_copy(&ctx, src, 0, src->grid->hsize, sx, sy);
	screen_write_stop(&ctx);

	if (src->sel != NULL) {
		for (y = 0; y < sy; y++) {
			for (x = 0; x < sx; x++) {
				if (!screen_check_selection(src, x, y))
					continue;
				grid_view_get_cell(src->grid, x, y, &gc);
				if (!screen_select_cell(src, &sel, &gc))
					continue;
				sel.flags &= ~GRID_FLAG_SELECTED;
				grid_view_set_cell(dst->grid, x, y, &sel);
			}
		}
	}
	dst->mode = src->mode & ~MODE_CURSOR;
}

static void
thumbs_append_byte(char **buf, struct thumbs_cell_pos **map, size_t *len,
    size_t *cap, char ch, u_int x, u_int y)
{
	if (*len + 2 > *cap) {
		*cap = (*cap == 0) ? 1024 : *cap * 2;
		*buf = xrealloc(*buf, *cap);
		*map = xreallocarray(*map, *cap, sizeof **map);
	}
	(*buf)[*len] = ch;
	(*map)[*len].x = x;
	(*map)[*len].y = y;
	(*len)++;
	(*buf)[*len] = '\0';
}

/* Finish the current OSC 8 link, if any. */
static void
thumbs_end_link(struct thumbs_link **links, u_int *nlinks, u_int *cap,
    u_int *active_link, size_t start, size_t end, char **uri)
{
	if (*active_link == 0)
		return;
	if (end > start && *uri != NULL) {
		if (*nlinks == *cap) {
			*cap = (*cap == 0) ? 8 : *cap * 2;
			*links = xreallocarray(*links, *cap, sizeof **links);
		}
		(*links)[*nlinks].start = start;
		(*links)[*nlinks].end = end;
		(*links)[*nlinks].uri = *uri;
		(*nlinks)++;
	} else
		free(*uri);
	*uri = NULL;
	*active_link = 0;
}

/*
 * Get the visible text of a pane snapshot with a map from each byte to its
 * cell. Wrapped lines are joined and cells covered by floating panes are
 * skipped. OSC 8 hyperlinks are also collected if wanted.
 */
static void
thumbs_get_text(struct thumbs_pane *tp, struct window_pane *wp, int want_links,
    char **out_buf, struct thumbs_cell_pos **out_map, size_t *out_len,
    struct thumbs_link **out_links, u_int *out_nlinks)
{
	struct screen		*src = wp->screen;
	struct grid		*src_gd = src->grid;
	struct grid		*snap_gd = tp->snap.grid;
	const struct grid_line	*gl;
	struct grid_cell	 gc;
	struct visible_ranges	*vr;
	char			*buf = NULL, *active_uri = NULL;
	u_char			*pos_mask = NULL;
	struct thumbs_cell_pos	*map = NULL;
	struct thumbs_link	*links = NULL;
	size_t			 len = 0, cap = 0, active_start = 0;
	u_int			 nlinks = 0, links_cap = 0, active_link = 0;
	u_int			 y, x, row_end, k, gutter = 0;
	int			 wrapped, prev_vis;
	const char		*uri;

	/* Do not match line numbers or the position indicator in copy mode. */
	if (src != &wp->base) {
		gutter = window_copy_get_line_number_width(wp);
		pos_mask = window_copy_get_position_mask(wp);
	}

	for (y = 0; y < tp->sy; y++) {
		vr = window_visible_ranges(wp, wp->xoff, wp->yoff + (int)y,
		    tp->sx, NULL);
		if (src == &wp->base) {
			gl = grid_peek_line(src_gd, src_gd->hsize + y);
			wrapped = (gl->flags & GRID_LINE_WRAPPED) != 0;
		} else
			wrapped = window_copy_line_wrapped(wp, y);

		if (wrapped)
			row_end = tp->sx;
		else {
			gl = grid_peek_line(snap_gd, y);
			row_end = gl->cellused;
			if (row_end > tp->sx)
				row_end = tp->sx;
			while (row_end > 0) {
				grid_view_get_cell(snap_gd, row_end - 1, y,
				    &gc);
				if ((~gc.flags & GRID_FLAG_CLEARED) &&
				    ((gc.flags & GRID_FLAG_PADDING) ||
				    gc.data.size != 1 ||
				    gc.data.data[0] != ' ' ||
				    gc.link != 0))
					break;
				row_end--;
			}
		}

		prev_vis = 1;
		for (x = gutter; x < row_end; x++) {
			if (!window_position_is_visible(vr,
			    (u_int)(wp->xoff + (int)x)) ||
			    (y == 0 && pos_mask != NULL && pos_mask[x])) {
				thumbs_end_link(&links, &nlinks, &links_cap,
				    &active_link, active_start, len,
				    &active_uri);
				if (prev_vis && len > 0 &&
				    buf[len - 1] != '\n') {
					thumbs_append_byte(&buf, &map, &len,
					    &cap, '\n', x, y);
				}
				prev_vis = 0;
				continue;
			}
			prev_vis = 1;

			grid_view_get_cell(snap_gd, x, y, &gc);
			if (gc.flags & GRID_FLAG_PADDING)
				continue;

			if (want_links && src->hyperlinks != NULL &&
			    gc.link != active_link) {
				thumbs_end_link(&links, &nlinks, &links_cap,
				    &active_link, active_start, len,
				    &active_uri);
				if (gc.link != 0 &&
				    hyperlinks_get(src->hyperlinks, gc.link,
				    &uri, NULL, NULL) &&
				    uri != NULL && *uri != '\0') {
					active_link = gc.link;
					active_start = len;
					active_uri = xstrdup(uri);
				}
			}

			if ((gc.flags & (GRID_FLAG_TAB|GRID_FLAG_CLEARED)) ||
			    gc.data.size == 0) {
				thumbs_append_byte(&buf, &map, &len, &cap, ' ',
				    x, y);
			} else {
				for (k = 0; k < gc.data.size; k++) {
					thumbs_append_byte(&buf, &map, &len,
					    &cap, gc.data.data[k], x, y);
				}
			}
		}

		if (!wrapped || y + 1 == tp->sy) {
			thumbs_end_link(&links, &nlinks, &links_cap,
			    &active_link, active_start, len, &active_uri);
			thumbs_append_byte(&buf, &map, &len, &cap, '\n',
			    row_end, y);
		}
	}

	free(pos_mask);
	free(active_uri);
	*out_buf = buf;
	*out_map = map;
	*out_len = len;
	*out_links = links;
	*out_nlinks = nlinks;
}

static struct thumbs_raw_match *
thumbs_add_raw_match(struct thumbs_raw_match **raw, u_int *nraw, u_int *cap,
    size_t start, size_t end, u_int priority, int flags, const char *kind)
{
	struct thumbs_raw_match	*rm;

	if (*nraw == *cap) {
		*cap = (*cap == 0) ? 64 : *cap * 2;
		*raw = xreallocarray(*raw, *cap, sizeof **raw);
	}
	rm = &(*raw)[(*nraw)++];
	memset(rm, 0, sizeof *rm);
	rm->start = start;
	rm->end = end;
	rm->priority = priority;
	rm->flags = flags;
	rm->kind = kind;
	return (rm);
}

/*
 * Find all matches of a pattern in one line of the text, from line to eol.
 * The line must be terminated.
 */
static void
thumbs_run_pattern_line(struct thumbs_pattern *p, const char *buf,
    size_t len, size_t line, size_t eol, struct thumbs_raw_match **raw,
    u_int *nraw, u_int *cap)
{
	struct thumbs_raw_match	*rm;
	struct thumbs_span	*span;
	regmatch_t		 pm[THUMBS_MAX_SPANS + 1];
	size_t			 off = line, base, start, end, nmatch;
	u_int			 g;
	int			 eflags;

	nmatch = (p->flags & THUMBS_CAPTURES) ? nitems(pm) : 1;
	while (off < eol) {
		/* Only allow ^ to match at the start of the line. */
		eflags = (off == line) ? 0 : REG_NOTBOL;
		if (regexec(&p->re, buf + off, nmatch, pm, eflags) != 0)
			break;
		base = off;
		start = base + pm[0].rm_so;
		end = base + pm[0].rm_eo;
		if (end == start) {
			off = start + 1;
			continue;
		}
		off = end;

		if (!thumbs_word_bounded(buf, len, start, end))
			continue;
		if ((p->flags & THUMBS_HEX) &&
		    !thumbs_check_hex(buf + start, end - start))
			continue;
		if ((p->flags & THUMBS_IPV6) &&
		    !thumbs_check_ipv6(buf, start, end))
			continue;

		rm = thumbs_add_raw_match(raw, nraw, cap, start, end,
		    p->priority, p->flags, p->kind);
		if (p->flags & THUMBS_CAPTURES) {
			for (g = 1; g < nitems(pm) && g <= p->re.re_nsub; g++) {
				if (pm[g].rm_so == -1 ||
				    pm[g].rm_eo <= pm[g].rm_so)
					continue;
				span = &rm->spans[rm->nspans++];
				span->start = base + pm[g].rm_so;
				span->end = base + pm[g].rm_eo;
			}
		}
		if (rm->nspans == 0) {
			rm->spans[0].start = start;
			rm->spans[0].end = end;
			rm->nspans = 1;
		}
	}
}

/*
 * Find all matches of a pattern in the text. Patterns cannot match across
 * lines, so each line is terminated in turn and matched on its own.
 */
static void
thumbs_run_pattern(struct thumbs_pattern *p, char *buf, size_t len,
    struct thumbs_raw_match **raw, u_int *nraw, u_int *cap)
{
	char	*nl;
	size_t	 line, eol;

	for (line = 0; line < len; line = eol + 1) {
		nl = memchr(buf + line, '\n', len - line);
		if (nl == NULL)
			eol = len;
		else {
			eol = nl - buf;
			*nl = '\0';
		}
		if (p->need1 == NULL ||
		    strstr(buf + line, p->need1) != NULL ||
		    (p->need2 != NULL &&
		    strstr(buf + line, p->need2) != NULL)) {
			thumbs_run_pattern_line(p, buf, len, line, eol, raw,
			    nraw, cap);
		}
		if (nl != NULL)
			*nl = '\n';
	}
}

static void
thumbs_add_match(struct thumbs_data *data, u_int pane_idx, const char *buf,
    const struct thumbs_cell_pos *map, size_t start, size_t end,
    const struct thumbs_raw_match *rm)
{
	struct thumbs_pane	*tp = &data->panes[pane_idx];
	struct thumbs_match	*m;
	struct thumbs_cell_pos	*cells = NULL;
	struct grid_cell	 gc;
	u_int			 ncells = 0, cells_cap = 0, first_w = 0;
	u_int			 last_x = UINT_MAX, last_y = UINT_MAX, cx, cy;
	size_t			 i;

	if ((rm->flags & THUMBS_URL) && rm->uri == NULL) {
		end = start + thumbs_trim_url_len(buf + start, end - start);
		if (end == start)
			return;
	}

	/* Collect each cell covered by the match once. */
	for (i = start; i < end; i++) {
		cx = map[i].x;
		cy = map[i].y;
		if (cx == last_x && cy == last_y)
			continue;
		last_x = cx;
		last_y = cy;
		if (ncells == cells_cap) {
			cells_cap = cells_cap == 0 ? 16 : cells_cap * 2;
			cells = xreallocarray(cells, cells_cap, sizeof *cells);
		}
		cells[ncells].x = cx;
		cells[ncells].y = cy;
		ncells++;
		if (cy == cells[0].y) {
			grid_view_get_cell(tp->snap.grid, cx, cy, &gc);
			first_w += (gc.data.width > 0 ? gc.data.width : 1);
		}
	}

	if (data->nmatches == data->matches_size) {
		data->matches_size = data->matches_size == 0 ? 16 :
		    data->matches_size * 2;
		data->matches = xreallocarray(data->matches, data->matches_size,
		    sizeof *data->matches);
	}
	m = &data->matches[data->nmatches++];
	memset(m, 0, sizeof *m);
	m->pane_idx = pane_idx;
	m->pane_id = tp->pane_id;
	m->cells = cells;
	m->ncells = ncells;
	m->start_x = cells[0].x;
	m->start_y = cells[0].y;
	m->first_row_width = first_w;
	if (rm->uri != NULL)
		m->text = xstrdup(rm->uri);
	else
		m->text = xstrndup(buf + start, end - start);
	m->kind = xstrdup(rm->kind);
}

/* Find matches in a pane. */
static void
thumbs_scan_pane(struct thumbs_data *data, u_int pane_idx,
    struct window_pane *wp, struct thumbs_pattern *patterns, u_int npatterns,
    int want_links, u_int link_priority)
{
	struct thumbs_pane	*tp = &data->panes[pane_idx];
	struct thumbs_cell_pos	*map;
	struct thumbs_link	*links;
	struct thumbs_raw_match	*raw = NULL, *rm;
	char			*buf;
	size_t			 len, last_end = 0;
	u_int			 nlinks, nraw = 0, raw_cap = 0, i, j;

	thumbs_get_text(tp, wp, want_links, &buf, &map, &len, &links,
	    &nlinks);

	for (i = 0; i < npatterns; i++)
		thumbs_run_pattern(&patterns[i], buf, len, &raw, &nraw,
		    &raw_cap);
	for (i = 0; i < nlinks; i++) {
		rm = thumbs_add_raw_match(&raw, &nraw, &raw_cap,
		    links[i].start, links[i].end, link_priority, 0, "link");
		rm->spans[0].start = links[i].start;
		rm->spans[0].end = links[i].end;
		rm->nspans = 1;
		rm->uri = links[i].uri;
	}
	free(links);

	/* Keep the earliest, longest and highest priority overlapping match. */
	if (nraw > 1)
		qsort(raw, nraw, sizeof *raw, thumbs_raw_match_cmp);
	for (i = 0; i < nraw; i++) {
		rm = &raw[i];
		if (rm->start < last_end)
			continue;
		for (j = 0; j < rm->nspans; j++) {
			thumbs_add_match(data, pane_idx, buf, map,
			    rm->spans[j].start, rm->spans[j].end, rm);
		}
		last_end = rm->end;
	}

	for (i = 0; i < nraw; i++)
		free(raw[i].uri);
	free(raw);
	free(buf);
	free(map);
}

/*
 * Assign hints to matches. Matches in the active pane (pane_idx 0) are
 * assigned first so they get the shortest hints, starting from the bottom of
 * each pane. Identical matches share a hint.
 */
static void
thumbs_assign_hints(struct thumbs_data *data, const char *letters,
    u_int nletters)
{
	struct thumbs_match	*m;
	struct thumbs_texts	 texts;
	struct thumbs_text	*nodes, *tt;
	u_int			 n = data->nmatches, p, i, pos = 0, count = 0;
	char			**hints;

	data->order = xcalloc(n, sizeof *data->order);
	for (p = 0; p < data->npanes; p++) {
		for (i = n; i > 0; i--) {
			if (data->matches[i - 1].pane_idx == p)
				data->order[pos++] = i - 1;
		}
	}

	/* Keep the first match with each text in the tree. */
	RB_INIT(&texts);
	nodes = xcalloc(n, sizeof *nodes);
	for (i = 0; i < n; i++) {
		nodes[i].text = data->matches[data->order[i]].text;
		nodes[i].match = data->order[i];
		if (RB_INSERT(thumbs_texts, &texts, &nodes[i]) == NULL)
			count++;
	}

	hints = thumbs_generate_hints(letters, nletters, count);
	count = 0;
	for (i = 0; i < n; i++) {
		m = &data->matches[data->order[i]];
		tt = RB_FIND(thumbs_texts, &texts, &nodes[i]);
		if (tt != &nodes[i])
			m->hint = xstrdup(data->matches[tt->match].hint);
		else
			m->hint = hints[count++];
	}
	free(hints);
	free(nodes);
}

/* Clear any half of a wide character that writing at x to x + w would split. */
static void
thumbs_clear_wide_overlap(struct grid *gd, u_int sx, u_int x, u_int y, u_int w)
{
	struct grid_cell	 gc;
	u_int			 end = x + w;

	if (x > 0 && x < sx) {
		grid_view_get_cell(gd, x, y, &gc);
		if (gc.flags & GRID_FLAG_PADDING) {
			grid_view_get_cell(gd, x - 1, y, &gc);
			utf8_set(&gc.data, ' ');
			gc.flags &= ~GRID_FLAG_PADDING;
			grid_view_set_cell(gd, x - 1, y, &gc);
		}
	}
	if (end < sx) {
		grid_view_get_cell(gd, end, y, &gc);
		if (gc.flags & GRID_FLAG_PADDING) {
			utf8_set(&gc.data, ' ');
			gc.flags &= ~GRID_FLAG_PADDING;
			grid_view_set_cell(gd, end, y, &gc);
		}
	}
}

/* Apply a style to a cell, keeping the cell colours if the style has none. */
static void
thumbs_style_cell(struct grid_cell *gc, const struct grid_cell *style)
{
	if (style->fg != 8)
		gc->fg = style->fg;
	if (style->bg != 8)
		gc->bg = style->bg;
	if (style->us != 8)
		gc->us = style->us;
	gc->attr = (gc->attr & ~GRID_ATTR_DIM) | style->attr;
}

static void
thumbs_draw_match(struct thumbs_data *data, struct thumbs_pane *tp,
    struct thumbs_match *m, const struct grid_cell *style)
{
	struct grid_cell	 gc, pad;
	u_int			 i, cx, cy;

	for (i = 0; i < m->ncells; i++) {
		cx = m->cells[i].x;
		cy = m->cells[i].y;
		grid_view_get_cell(tp->snap.grid, cx, cy, &gc);
		/* Alternate background only; the match style does the rest. */
		if (cy % 2 == 1 && data->alternate_gc.bg != 8)
			gc.bg = data->alternate_gc.bg;
		thumbs_style_cell(&gc, style);
		grid_view_set_cell(tp->out.grid, cx, cy, &gc);
		if (gc.data.width != 2 || cx + 1 >= tp->sx)
			continue;
		grid_view_get_cell(tp->snap.grid, cx + 1, cy, &pad);
		if (~pad.flags & GRID_FLAG_PADDING)
			continue;
		pad.fg = gc.fg;
		pad.bg = gc.bg;
		pad.us = gc.us;
		pad.attr = gc.attr;
		grid_view_set_cell(tp->out.grid, cx + 1, cy, &pad);
	}
}

/*
 * Draw a hint at the start or end of a match. A hint is moved right rather
 * than cover the previous hint on the same line, unless there is no room.
 */
static void
thumbs_draw_hint(struct thumbs_data *data, struct thumbs_pane *tp,
    struct thumbs_match *m, int *last_row, u_int *last_end)
{
	struct grid_cell	 gc;
	size_t			 len, k;
	u_int			 hx, hy = m->start_y, max_x;

	len = strlen(m->hint);
	if (len > tp->sx)
		return;
	max_x = tp->sx - (u_int)len;

	hx = m->start_x;
	if (data->position == THUMBS_RIGHT && m->first_row_width > len)
		hx += m->first_row_width - (u_int)len;
	if (*last_row == (int)hy && hx < *last_end)
		hx = *last_end;
	if (hx > max_x)
		hx = max_x;
	*last_row = (int)hy;
	*last_end = hx + (u_int)len;

	thumbs_clear_wide_overlap(tp->out.grid, tp->sx, hx, hy, (u_int)len);
	for (k = 0; k < len; k++) {
		memcpy(&gc, &data->hint_gc, sizeof gc);
		/* Hint colours are absolute, not from the pane palette. */
		gc.flags |= GRID_FLAG_NOPALETTE;
		utf8_set(&gc.data, m->hint[k]);

		/* Dim the part of the hint that has already been typed. */
		if (k < data->typed_len) {
			gc.attr &= ~GRID_ATTR_BRIGHT;
			gc.attr |= GRID_ATTR_DIM;
		}
		grid_view_set_cell(tp->out.grid, hx + (u_int)k, hy, &gc);
	}
}

static int
thumbs_match_visible(struct thumbs_data *data, const struct thumbs_match *m)
{
	return (strncmp(m->hint, data->typed, data->typed_len) == 0);
}

/* Move selection to the first match in hint order matching the typed prefix. */
static void
thumbs_select_visible(struct thumbs_data *data)
{
	u_int	i;

	if (thumbs_match_visible(data,
	    &data->matches[data->order[data->selected]]))
		return;
	for (i = 0; i < data->nmatches; i++) {
		if (thumbs_match_visible(data,
		    &data->matches[data->order[i]])) {
			data->selected = i;
			return;
		}
	}
}

static void
thumbs_render_pane(struct thumbs_data *data, u_int pane_idx)
{
	struct thumbs_pane	*tp = &data->panes[pane_idx];
	struct thumbs_match	*m;
	const struct grid_cell	*style;
	struct grid_cell	 gc;
	u_int			 x, y, i, last_end = 0;
	int			 last_row = -1, visible;

	for (y = 0; y < tp->sy; y++) {
		for (x = 0; x < tp->sx; x++) {
			grid_view_get_cell(tp->snap.grid, x, y, &gc);
			gc.attr |= data->dim_gc.attr;
			if (data->dim_gc.fg != 8)
				gc.fg = data->dim_gc.fg;
			if (data->dim_gc.bg != 8)
				gc.bg = data->dim_gc.bg;
			if (y % 2 == 1) {
				gc.attr |= data->alternate_gc.attr;
				if (data->alternate_gc.fg != 8)
					gc.fg = data->alternate_gc.fg;
				if (data->alternate_gc.bg != 8)
					gc.bg = data->alternate_gc.bg;
			}
			grid_view_set_cell(tp->out.grid, x, y, &gc);
		}
	}

	for (i = 0; i < data->nmatches; i++) {
		m = &data->matches[i];
		if (m->pane_idx != pane_idx)
			continue;
		visible = thumbs_match_visible(data, m);
		if (m->chosen)
			style = &data->multi_gc;
		else if (visible && i == data->order[data->selected])
			style = &data->select_gc;
		else if (visible)
			style = &data->match_gc;
		else
			continue;
		thumbs_draw_match(data, tp, m, style);
	}

	for (i = 0; i < data->nmatches; i++) {
		m = &data->matches[i];
		if (m->pane_idx != pane_idx || !thumbs_match_visible(data, m))
			continue;
		thumbs_draw_hint(data, tp, m, &last_row, &last_end);
	}
}

static void
thumbs_render_all(struct thumbs_data *data)
{
	struct window_pane	*wp;
	u_int			 i;

	for (i = 0; i < data->npanes; i++) {
		thumbs_render_pane(data, i);
		wp = window_pane_find_by_id(data->panes[i].pane_id);
		if (wp != NULL)
			wp->flags |= PANE_REDRAW;
	}
}

static void
thumbs_free_data(struct thumbs_data *data)
{
	u_int	i;

	for (i = 0; i < data->npanes; i++) {
		screen_free(&data->panes[i].snap);
		screen_free(&data->panes[i].out);
	}
	free(data->panes);

	for (i = 0; i < data->nmatches; i++) {
		free(data->matches[i].cells);
		free(data->matches[i].text);
		free(data->matches[i].kind);
		free(data->matches[i].hint);
	}
	free(data->matches);
	free(data->order);

	for (i = 0; i < data->nchosen; i++) {
		free(data->chosen[i].text);
		free(data->chosen[i].kind);
	}
	free(data->chosen);

	if (data->cmd != NULL)
		args_make_commands_free(data->cmd);
	if (data->upcase_cmd != NULL)
		args_make_commands_free(data->upcase_cmd);
	if (data->multi_cmd != NULL)
		args_make_commands_free(data->multi_cmd);
	free(data);
}

void
thumbs_destroy(struct window *w)
{
	if (w->thumbs == NULL)
		return;
	thumbs_free_data(w->thumbs);
	w->thumbs = NULL;
}

void
thumbs_close(struct window *w)
{
	if (w->thumbs == NULL)
		return;
	thumbs_destroy(w);
	server_redraw_window(w);
}

static u_int
thumbs_count_visible(struct window *w)
{
	struct window_pane	*wp;
	u_int			 n = 0;

	TAILQ_FOREACH(wp, &w->panes, entry) {
		if (window_pane_is_visible(wp))
			n++;
	}
	return (n);
}

/*
 * Close the overlay if a covered pane has gone, moved or changed size, or a
 * pane has appeared or disappeared (such as a floating pane). This is called
 * when the window is redrawn after any layout change, because some (like
 * swap-pane) change pane positions without going through the layout code.
 */
void
thumbs_check(struct window *w)
{
	struct thumbs_data	*data = w->thumbs;
	struct thumbs_pane	*tp;
	struct window_pane	*wp;
	u_int			 i;

	if (data == NULL)
		return;
	if (thumbs_count_visible(w) != data->visible) {
		thumbs_close(w);
		return;
	}
	for (i = 0; i < data->npanes; i++) {
		tp = &data->panes[i];
		TAILQ_FOREACH(wp, &w->panes, entry) {
			if (wp->id == tp->pane_id)
				break;
		}
		if (wp == NULL ||
		    wp->xoff != tp->xoff ||
		    wp->yoff != tp->yoff ||
		    screen_size_x(wp->screen) != tp->sx ||
		    screen_size_y(wp->screen) != tp->sy) {
			thumbs_close(w);
			return;
		}
	}
}

/* Get the overlay screen for a pane, or NULL if it is not covered. */
struct screen *
thumbs_pane_screen(struct thumbs_data *data, struct window_pane *wp)
{
	u_int	i;

	if (data == NULL)
		return (NULL);
	for (i = 0; i < data->npanes; i++) {
		if (data->panes[i].pane_id == wp->id)
			return (&data->panes[i].out);
	}
	return (NULL);
}

/* Clear a partly typed hint. */
static void
thumbs_clear_typed(struct thumbs_data *data)
{
	data->typed_len = 0;
	data->typed[0] = '\0';
	thumbs_render_all(data);
}

/* Add or remove a match from the multi-selection. */
static void
thumbs_toggle(struct thumbs_data *data, struct thumbs_match *m)
{
	struct thumbs_chosen	*tc;
	u_int			 i;
	int			 chosen;

	for (i = 0; i < data->nchosen; i++) {
		if (strcmp(data->chosen[i].text, m->text) == 0)
			break;
	}
	if (i != data->nchosen) {
		free(data->chosen[i].text);
		free(data->chosen[i].kind);
		memmove(&data->chosen[i], &data->chosen[i + 1],
		    (data->nchosen - i - 1) * sizeof *data->chosen);
		data->nchosen--;
		chosen = 0;
	} else {
		if (data->nchosen == data->chosen_size) {
			data->chosen_size = data->chosen_size == 0 ? 8 :
			    data->chosen_size * 2;
			data->chosen = xreallocarray(data->chosen,
			    data->chosen_size, sizeof *data->chosen);
		}
		tc = &data->chosen[data->nchosen++];
		tc->text = xstrdup(m->text);
		tc->kind = xstrdup(m->kind);
		tc->pane_id = m->pane_id;
		chosen = 1;
	}
	for (i = 0; i < data->nmatches; i++) {
		if (strcmp(data->matches[i].text, m->text) == 0)
			data->matches[i].chosen = chosen;
	}
}

/* Check if a comma-separated list of kinds contains a kind. */
static int
thumbs_kind_in_list(const char *list, size_t len, const char *kind)
{
	const char	*end = list + len, *next;
	size_t		 klen = strlen(kind);

	while (list < end) {
		next = memchr(list, ',', end - list);
		if (next == NULL)
			next = end;
		if ((size_t)(next - list) == klen &&
		    strncmp(list, kind, klen) == 0)
			return (1);
		list = next + 1;
	}
	return (0);
}

/*
 * Find the command for a kind in an array option of kinds=command entries.
 * The first entry listing the kind is used, otherwise the * entry.
 */
static const char *
thumbs_find_action(struct options *oo, const char *name, const char *kind)
{
	struct options_entry		*o;
	struct options_array_item	*a;
	const char			*s, *eq, *fallback = NULL;

	o = options_get(oo, name);
	for (a = options_array_first(o); a != NULL; a = options_array_next(a)) {
		s = options_array_item_value(a)->string;
		if ((eq = strchr(s, '=')) == NULL)
			continue;
		if (eq - s == 1 && *s == '*') {
			if (fallback == NULL)
				fallback = eq + 1;
			continue;
		}
		if (*kind != '\0' && thumbs_kind_in_list(s, eq - s, kind))
			return (eq + 1);
	}
	return (fallback);
}

/* Run the command for a choice. */
static void
thumbs_run(struct client *c, struct thumbs_data *data, const char *text,
    const char *kind, u_int pane_id, int upcase, int multi)
{
	struct options			*oo = data->w->options;
	struct args_command_state	*state;
	struct cmd_find_state		 fs;
	struct cmdq_state		*qstate;
	struct cmd_list			*cmdlist;
	const char			*action = NULL;
	char				*cmd, *error = NULL;
	char				 pane[32], target[32];
	char				*argv[4];

	xsnprintf(pane, sizeof pane, "%%%u", pane_id);
	xsnprintf(target, sizeof target, "%%%u", data->target_id);
	argv[0] = (char *)text;
	argv[1] = (char *)kind;
	argv[2] = pane;
	argv[3] = target;

	if (cmd_find_valid_state(&data->fs))
		cmd_find_copy_state(&fs, &data->fs);
	else
		cmd_find_clear_state(&fs, 0);
	qstate = cmdq_new_state(&fs, NULL, 0);
	cmdq_add_format(qstate, "thumbs_match", "%s", text);
	cmdq_add_format(qstate, "thumbs_kind", "%s", kind);
	cmdq_add_format(qstate, "thumbs_upcase", "%d", upcase);
	cmdq_add_format(qstate, "thumbs_multi", "%d", multi);
	cmdq_add_format(qstate, "thumbs_pane_id", "%s", pane);
	cmdq_add_format(qstate, "thumbs_target_pane_id", "%s", target);

	/* A command given to display-thumbs overrides the options. */
	if (multi && data->multi_cmd != NULL)
		state = data->multi_cmd;
	else if (upcase && data->upcase_cmd != NULL)
		state = data->upcase_cmd;
	else
		state = data->cmd;
	if (state != NULL) {
		cmdlist = args_make_commands(state, nitems(argv), argv, &error);
		if (cmdlist != NULL) {
			cmdq_append(c, cmdq_get_command(cmdlist, qstate));
			cmd_list_free(cmdlist);
		}
		goto out;
	}

	if (multi)
		action = thumbs_find_action(oo, "thumbs-multi-command", kind);
	else if (upcase)
		action = thumbs_find_action(oo, "thumbs-upcase-command", kind);
	if (action == NULL || *action == '\0')
		action = thumbs_find_action(oo, "thumbs-command", kind);
	if (action == NULL || *action == '\0')
		goto out;

	cmd = cmd_template_replace_many(action, nitems(argv), argv);
	cmd_parse_and_append(cmd, NULL, c, qstate, &error);
	free(cmd);

out:
	if (error != NULL) {
		if (c != NULL)
			status_message_set(c, -1, 1, 0, 0, "%s", error);
		free(error);
	}
	cmdq_free_state(qstate);
}

/*
 * Run the command for the matches chosen in multi-selection mode. The kind is
 * only set if all the matches have the same kind.
 */
static void
thumbs_run_multi(struct client *c, struct thumbs_data *data)
{
	const char	*kind;
	char		*text;
	size_t		 size = 0;
	u_int		 i;

	if (data->nchosen == 0)
		return;
	for (i = 0; i < data->nchosen; i++)
		size += strlen(data->chosen[i].text) + 1;
	text = xmalloc(size);
	*text = '\0';

	kind = data->chosen[0].kind;
	for (i = 0; i < data->nchosen; i++) {
		if (i != 0)
			strlcat(text, " ", size);
		strlcat(text, data->chosen[i].text, size);
		if (strcmp(data->chosen[i].kind, kind) != 0)
			kind = "";
	}
	thumbs_run(c, data, text, kind, data->chosen[0].pane_id, 0, 1);
	free(text);
}

/* Find the match under the mouse, ignoring cells covered by other panes. */
static struct thumbs_match *
thumbs_match_at(struct thumbs_data *data, u_int wx, u_int wy)
{
	struct thumbs_pane	*tp;
	struct thumbs_match	*m;
	struct window_pane	*wp;
	struct visible_ranges	*vr;
	u_int			 i, j, p, px, py;

	for (p = 0; p < data->npanes; p++) {
		tp = &data->panes[p];
		if ((int)wx < tp->xoff || (int)wx >= tp->xoff + (int)tp->sx)
			continue;
		if ((int)wy < tp->yoff || (int)wy >= tp->yoff + (int)tp->sy)
			continue;
		wp = window_pane_find_by_id(tp->pane_id);
		if (wp == NULL)
			continue;
		vr = window_visible_ranges(wp, wp->xoff, (int)wy, tp->sx, NULL);
		if (!window_position_is_visible(vr, wx))
			continue;

		px = wx - tp->xoff;
		py = wy - tp->yoff;
		for (i = 0; i < data->nmatches; i++) {
			m = &data->matches[i];
			if (m->pane_idx != p)
				continue;
			for (j = 0; j < m->ncells; j++) {
				if (m->cells[j].x == px && m->cells[j].y == py)
					return (m);
			}
		}
	}
	return (NULL);
}

/* Choose a match; returns 1 if the overlay should be closed. */
static int
thumbs_choose(struct client *c, struct thumbs_data *data,
    struct thumbs_match *m, int upcase)
{
	if (!data->multi) {
		thumbs_run(c, data, m->text, m->kind, m->pane_id, upcase, 0);
		return (1);
	}
	thumbs_toggle(data, m);
	thumbs_clear_typed(data);
	return (0);
}

/* Handle a key; returns 1 if the overlay should be closed. */
int
thumbs_key(struct client *c, struct thumbs_data *data, struct key_event *event)
{
	struct mouse_event	*m = &event->m;
	struct thumbs_match	*hit = NULL, *match;
	key_code		 key = (event->key & ~KEYC_MASK_FLAGS);
	key_code		 mods = (key & KEYC_MASK_MODIFIERS);
	char			 ch, lower;
	int			 prefix = 0;
	u_int			 i;

	/* Pasted text is not typed hints. */
	if (event->key & KEYC_PASTE)
		return (0);

	if (KEYC_IS_MOUSE(key)) {
		if (MOUSE_WHEEL(m->b) || MOUSE_DRAG(m->b))
			return (0);
		if (!MOUSE_RELEASE(m->b)) {
			if (MOUSE_BUTTONS(m->b) == MOUSE_BUTTON_1)
				data->mouse_down = 1;
			return (0);
		}
		if (!data->mouse_down)
			return (0);
		data->mouse_down = 0;
		if (m->x == UINT_MAX || m->y == UINT_MAX)
			return (0);
		hit = thumbs_match_at(data, m->x, m->y);
		if (hit == NULL)
			return (0);
		return (thumbs_choose(c, data, hit,
		    (m->b & MOUSE_MASK_SHIFT) != 0));
	}

	switch (key) {
	case '\033':
	case '['|KEYC_CTRL:
		if (!data->multi || data->typed_len == 0)
			return (1);
		thumbs_clear_typed(data);
		return (0);
	case 'c'|KEYC_CTRL:
	case 'g'|KEYC_CTRL:
		return (1);
	case KEYC_UP:
	case KEYC_LEFT:
	case '\t':
		for (i = data->selected + 1; i < data->nmatches; i++) {
			if (thumbs_match_visible(data,
			    &data->matches[data->order[i]])) {
				data->selected = i;
				break;
			}
		}
		thumbs_render_all(data);
		return (0);
	case KEYC_DOWN:
	case KEYC_RIGHT:
	case KEYC_BTAB:
		for (i = data->selected; i > 0; i--) {
			if (thumbs_match_visible(data,
			    &data->matches[data->order[i - 1]])) {
				data->selected = i - 1;
				break;
			}
		}
		thumbs_render_all(data);
		return (0);
	case KEYC_BSPACE:
	case 'h'|KEYC_CTRL:
		if (data->typed_len > 0) {
			data->typed[--data->typed_len] = '\0';
			thumbs_render_all(data);
		}
		return (0);
	case '\r':
	case '\n':
		match = &data->matches[data->order[data->selected]];
		if (!thumbs_match_visible(data, match))
			return (0);
		return (thumbs_choose(c, data, match, 0));
	case ' ':
		if (data->multi) {
			thumbs_run_multi(c, data);
			return (1);
		}
		data->multi = 1;
		thumbs_render_all(data);
		return (0);
	}

	if ((mods != 0 && mods != KEYC_SHIFT) ||
	    (key & KEYC_MASK_KEY) < 0x21 || (key & KEYC_MASK_KEY) > 0x7e)
		return (0);
	ch = (char)(key & KEYC_MASK_KEY);
	if (mods == KEYC_SHIFT)
		ch = toupper((u_char)ch);
	lower = tolower((u_char)ch);

	if (data->typed_len + 1 >= sizeof data->typed)
		return (0);
	data->typed[data->typed_len++] = lower;
	data->typed[data->typed_len] = '\0';

	/* Identical matches share a hint, so use the first in hint order. */
	for (i = 0; i < data->nmatches; i++) {
		match = &data->matches[data->order[i]];
		if (strcmp(match->hint, data->typed) == 0) {
			hit = match;
			break;
		}
		if (strncmp(match->hint, data->typed, data->typed_len) == 0)
			prefix = 1;
	}
	if (hit != NULL)
		return (thumbs_choose(c, data, hit, ch != lower));
	if (!prefix) {
		/* An unknown key closes, except in multi-selection mode. */
		if (!data->multi)
			return (1);
		data->typed[--data->typed_len] = '\0';
		return (0);
	}
	thumbs_select_visible(data);
	thumbs_render_all(data);
	return (0);
}

static int
thumbs_add_pattern(struct thumbs_pattern **patterns, u_int *npatterns,
    const char *kind, const char *s, const char *need1, const char *need2,
    int flags, u_int priority, char **cause)
{
	struct thumbs_pattern	*p;
	char			 error[256];
	int			 retval;

	p = &(*patterns)[*npatterns];
	retval = regcomp(&p->re, s, REG_EXTENDED);
	if (retval != 0) {
		regerror(retval, &p->re, error, sizeof error);
		xasprintf(cause, "bad pattern: %s: %s", s, error);
		return (-1);
	}
	p->kind = xstrdup(kind);
	p->need1 = need1;
	p->need2 = need2;
	p->flags = flags;
	p->priority = priority;
	(*npatterns)++;
	return (0);
}

static void
thumbs_free_patterns(struct thumbs_pattern *patterns, u_int npatterns)
{
	u_int	i;

	for (i = 0; i < npatterns; i++) {
		regfree(&patterns[i].re);
		free(patterns[i].kind);
	}
	free(patterns);
}

/* Add a name=regex pattern from the thumbs-patterns option. */
static int
thumbs_add_named_pattern(struct thumbs_pattern **patterns, u_int *npatterns,
    const char *s, u_int priority, char **cause)
{
	const char	*eq;
	char		*kind;
	size_t		 i;
	int		 retval;

	eq = strchr(s, '=');
	if (eq == NULL || eq == s) {
		xasprintf(cause, "bad pattern (need name=regexp): %s", s);
		return (-1);
	}
	for (i = 0; s + i != eq; i++) {
		if (!isalnum((u_char)s[i]) && s[i] != '_' && s[i] != '-') {
			xasprintf(cause, "bad pattern name: %.*s",
			    (int)(eq - s), s);
			return (-1);
		}
	}
	kind = xstrndup(s, eq - s);
	retval = thumbs_add_pattern(patterns, npatterns, kind, eq + 1, NULL,
	    NULL, 0, priority, cause);
	free(kind);
	return (retval);
}

/*
 * Compile the patterns: custom patterns from the thumbs-patterns option and
 * -x first, then the built-in patterns. OSC 8 links are given the priority
 * between the two, which is returned in link_priority.
 */
static int
thumbs_get_patterns(struct options *oo, struct thumbs_options *opts,
    struct thumbs_pattern **patterns, u_int *npatterns, u_int *link_priority,
    char **cause)
{
	const struct thumbs_builtin	*tb;
	struct options_entry		*o;
	struct options_array_item	*a;
	const char			*s;
	u_int				 i, n = 0;

	o = options_get(oo, "thumbs-patterns");
	for (a = options_array_first(o); a != NULL; a = options_array_next(a))
		n++;
	*patterns = xcalloc(n + opts->nextra_patterns + nitems(thumbs_builtins),
	    sizeof **patterns);
	*npatterns = 0;

	n = 0;
	for (a = options_array_first(o); a != NULL; a = options_array_next(a)) {
		s = options_array_item_value(a)->string;
		if (*s == '\0')
			continue;
		if (thumbs_add_named_pattern(patterns, npatterns, s, n++,
		    cause) != 0)
			goto fail;
	}
	for (i = 0; i < opts->nextra_patterns; i++) {
		if (thumbs_add_pattern(patterns, npatterns, "custom",
		    opts->extra_patterns[i], NULL, NULL, 0, n++, cause) != 0)
			goto fail;
	}
	*link_priority = n++;

	if (opts->no_default_patterns)
		return (0);
	for (i = 0; i < nitems(thumbs_builtins); i++) {
		tb = &thumbs_builtins[i];
		if (thumbs_add_pattern(patterns, npatterns, tb->kind,
		    tb->pattern, tb->need1, tb->need2, tb->flags, n++,
		    cause) != 0)
			goto fail;
	}
	return (0);

fail:
	thumbs_free_patterns(*patterns, *npatterns);
	return (-1);
}

static void
thumbs_add_pane(struct thumbs_data *data, struct window_pane *wp)
{
	struct thumbs_pane	*tp;

	tp = &data->panes[data->npanes++];
	memset(tp, 0, sizeof *tp);
	tp->pane_id = wp->id;
	tp->xoff = wp->xoff;
	tp->yoff = wp->yoff;
	tp->sx = screen_size_x(wp->screen);
	tp->sy = screen_size_y(wp->screen);
	thumbs_snapshot_screen(&tp->snap, wp->screen);
	screen_init(&tp->out, tp->sx, tp->sy, 0);
	tp->out.mode &= ~MODE_CURSOR;
}

/*
 * Open the overlay, or close it if it is already open. Takes ownership of the
 * commands in opts. Returns -1 and sets cause on error.
 */
int
thumbs_display(struct client *c, struct cmd_find_state *fs,
    struct thumbs_options *opts, char **cause)
{
	struct window		*w = fs->w;
	struct window_pane	*active_wp = fs->wp, *wp;
	struct options		*oo = w->options;
	struct format_tree	*ft;
	struct thumbs_data	*data;
	struct thumbs_pattern	*patterns;
	const char		*alphabet;
	char			 letters[128];
	u_int			 nletters, npatterns, link_priority, i;
	int			 osc8;

	if (w->thumbs != NULL) {
		if (opts->cmd != NULL)
			args_make_commands_free(opts->cmd);
		if (opts->upcase_cmd != NULL)
			args_make_commands_free(opts->upcase_cmd);
		if (opts->multi_cmd != NULL)
			args_make_commands_free(opts->multi_cmd);
		thumbs_close(w);
		return (0);
	}

	data = xcalloc(1, sizeof *data);
	data->cmd = opts->cmd;
	data->upcase_cmd = opts->upcase_cmd;
	data->multi_cmd = opts->multi_cmd;
	data->w = w;
	cmd_find_copy_state(&data->fs, fs);
	data->target_id = active_wp->id;

	data->multi = opts->multi;
	osc8 = !opts->no_osc8 && !opts->no_default_patterns;

	if (opts->position == NULL)
		data->position = options_get_number(oo, "thumbs-position");
	else if (strcmp(opts->position, "left") == 0)
		data->position = THUMBS_LEFT;
	else if (strcmp(opts->position, "right") == 0)
		data->position = THUMBS_RIGHT;
	else {
		xasprintf(cause, "unknown position: %s", opts->position);
		goto fail;
	}

	if ((alphabet = opts->alphabet) == NULL)
		alphabet = options_get_string(oo, "thumbs-alphabet");
	nletters = thumbs_get_letters(alphabet, letters, sizeof letters);
	if (nletters < 2) {
		xasprintf(cause, "alphabet too short: %s", alphabet);
		goto fail;
	}

	ft = format_create_defaults(NULL, c, fs->s, fs->wl, active_wp);
	style_apply(&data->hint_gc, oo, "thumbs-hint-style", ft);
	style_apply(&data->match_gc, oo, "thumbs-match-style", ft);
	style_apply(&data->select_gc, oo, "thumbs-select-style", ft);
	style_apply(&data->multi_gc, oo, "thumbs-multi-style", ft);
	style_apply(&data->dim_gc, oo, "thumbs-dim-style", ft);
	style_apply(&data->alternate_gc, oo, "thumbs-alternate-style", ft);
	format_free(ft);

	if (thumbs_get_patterns(oo, opts, &patterns, &npatterns,
	    &link_priority, cause) != 0)
		goto fail;

	/* Copy and scan each pane, the active pane first. */
	data->panes = xcalloc(window_count_panes(w, 1), sizeof *data->panes);
	if (window_pane_is_visible(active_wp))
		thumbs_add_pane(data, active_wp);
	if (!opts->active_only) {
		TAILQ_FOREACH(wp, &w->panes, entry) {
			if (wp != active_wp && window_pane_is_visible(wp))
				thumbs_add_pane(data, wp);
		}
	}
	for (i = 0; i < data->npanes; i++) {
		wp = window_pane_find_by_id(data->panes[i].pane_id);
		thumbs_scan_pane(data, i, wp, patterns, npatterns, osc8,
		    link_priority);
	}
	thumbs_free_patterns(patterns, npatterns);

	if (data->nmatches == 0) {
		thumbs_free_data(data);
		return (0);
	}
	thumbs_assign_hints(data, letters, nletters);

	data->visible = thumbs_count_visible(w);
	w->thumbs = data;
	thumbs_render_all(data);
	server_redraw_window(w);
	return (0);

fail:
	thumbs_free_data(data);
	return (-1);
}
