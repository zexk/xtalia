#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <X11/keysym.h>
#include <glib-unix.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <mpd/client.h>

#include "xtalia.h"

#define MAXQ 1024
#define MAXR 200
#define SEEK_S 5
#define VOL_STEP 5

struct track {
	char uri[256];
	char label[224]; /* "artist - title", or the file name without tags */
	unsigned dur;
	unsigned id;
};

static struct mpd_connection *conn;
static guint watch_id, retry_id;
static struct status st = {"", COL_FG2};

static enum mpd_state state;
static unsigned elapsed_ms, total_s;
static gint64 elapsed_at; /* monotonic time of elapsed_ms */
static int volume = -1, random_on, repeat_on, single_on, consume_on, cur_pos = -1;
static char artist[128], title[160], album[160];
static cairo_surface_t *art; /* cover of the current track, ART px square */
static char art_uri[256];
#define ART (4 * LINE - PAD)

static struct track queue[MAXQ], results[MAXR];
static int nqueue, nresults;
static int qsel, qscroll, rsel, rscroll, pending_d;
static int row_y[MAXQ];

/* search: '/' opens it, typing filters, Enter browses results, Esc goes back */
static int searching, typing;
static char query[64];
static int qlen;

static void connect_mpd(void);

static gboolean retry_cb(gpointer u)
{
	(void)u;
	connect_mpd();
	return G_SOURCE_REMOVE;
}

static void fill(struct track *t, const struct mpd_song *s)
{
	const char *a = mpd_song_get_tag(s, MPD_TAG_ARTIST, 0);
	const char *ti = mpd_song_get_tag(s, MPD_TAG_TITLE, 0);
	const char *uri = mpd_song_get_uri(s);
	g_strlcpy(t->uri, uri, sizeof t->uri);
	if (ti)
		snprintf(t->label, sizeof t->label, "%s%s%s", a ? a : "", a ? " - " : "", ti);
	else
		g_strlcpy(t->label, strrchr(uri, '/') ? strrchr(uri, '/') + 1 : uri, sizeof t->label);
	t->dur = mpd_song_get_duration(s);
	t->id = mpd_song_get_id(s);
}

static void tag(char *dst, size_t n, const struct mpd_song *s, enum mpd_tag_type t)
{
	const char *v = mpd_song_get_tag(s, t, 0);
	g_strlcpy(dst, v ? v : "", n);
}

/* Returns 0 and tears the connection down if mpd went away. */
static int check(void)
{
	if (!conn)
		return 0;
	enum mpd_error e = mpd_connection_get_error(conn);
	if (e == MPD_ERROR_SUCCESS)
		return 1;
	status_set(&st, COL_ERROR, "mpd: %s", mpd_connection_get_error_message(conn));
	if (e == MPD_ERROR_SERVER && mpd_connection_clear_error(conn))
		return 1;
	if (watch_id)
		g_source_remove(watch_id);
	watch_id = 0;
	mpd_connection_free(conn);
	conn = NULL;
	if (!retry_id)
		retry_id = g_timeout_add_seconds(3, retry_cb, NULL);
	return 0;
}

static cairo_surface_t *to_surface(GdkPixbuf *pb)
{
	int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
	int ch = gdk_pixbuf_get_n_channels(pb), rs = gdk_pixbuf_get_rowstride(pb);
	const guchar *px = gdk_pixbuf_read_pixels(pb);
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	unsigned char *d = cairo_image_surface_get_data(s);
	int ds = cairo_image_surface_get_stride(s);
	cairo_surface_flush(s);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			const guchar *p = px + y * rs + x * ch;
			unsigned a = ch == 4 ? p[3] : 255; /* cairo wants premultiplied */
			((uint32_t *)(d + y * ds))[x] = a << 24 | (p[0] * a / 255) << 16 |
							 (p[1] * a / 255) << 8 | (p[2] * a / 255);
		}
	cairo_surface_mark_dirty(s);
	return s;
}

/* Scaled covers, keyed by track, its mtime and the size: re-embedding art
 * changes the mtime, so a stale cover is never shown. Tracks without art are
 * not cached and ask mpd again, which fails fast. */
static char *art_cache_path(const char *uri, time_t mtime)
{
	char *key = g_strdup_printf("%s\n%lld\n%d", uri, (long long)mtime, ART);
	char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, key, -1);
	char *name = g_strconcat(sum, ".png", NULL);
	char *path = g_build_filename(g_get_user_cache_dir(), "xtalia", "art", name, NULL);
	g_free(key);
	g_free(sum);
	g_free(name);
	return path;
}

/* Cache first, then the embedded picture (beets embedart), then a cover file
 * in the album folder. */
static void fetch_art(const char *uri, time_t mtime)
{
	static unsigned char chunk[64 * 1024];
	if (art)
		cairo_surface_destroy(art);
	art = NULL;
	g_strlcpy(art_uri, uri, sizeof art_uri);
	if (!uri[0])
		return;

	char *cache = art_cache_path(uri, mtime);
	art = cairo_image_surface_create_from_png(cache);
	if (cairo_surface_status(art) == CAIRO_STATUS_SUCCESS) {
		g_free(cache);
		return;
	}
	cairo_surface_destroy(art);
	art = NULL;

	GByteArray *buf = g_byte_array_new();
	for (int embedded = 1; embedded >= 0 && !buf->len; embedded--) {
		int n;
		while ((n = embedded ? mpd_run_readpicture(conn, uri, buf->len, chunk, sizeof chunk)
				     : mpd_run_albumart(conn, uri, buf->len, chunk, sizeof chunk)) > 0 &&
		       buf->len < (16u << 20))
			g_byte_array_append(buf, chunk, (guint)n);
		/* "no picture" is a server error; not worth a status line */
		if (mpd_connection_get_error(conn) == MPD_ERROR_SERVER)
			mpd_connection_clear_error(conn);
	}

	GdkPixbufLoader *ld = gdk_pixbuf_loader_new();
	int ok = buf->len && gdk_pixbuf_loader_write(ld, buf->data, buf->len, NULL);
	ok = gdk_pixbuf_loader_close(ld, NULL) && ok;
	GdkPixbuf *pb = ok ? gdk_pixbuf_loader_get_pixbuf(ld) : NULL;
	if (pb) {
		GdkPixbuf *sc = gdk_pixbuf_scale_simple(pb, ART, ART, GDK_INTERP_BILINEAR);
		art = to_surface(sc);
		g_object_unref(sc);
		char *dir = g_path_get_dirname(cache);
		if (!g_mkdir_with_parents(dir, 0700))
			cairo_surface_write_to_png(art, cache);
		g_free(dir);
	}
	g_object_unref(ld);
	g_byte_array_free(buf, TRUE);
	g_free(cache);
}

static void refresh(void)
{
	struct mpd_status *s = mpd_run_status(conn);
	if (!s) {
		check();
		return;
	}
	state = mpd_status_get_state(s);
	elapsed_ms = mpd_status_get_elapsed_ms(s);
	elapsed_at = g_get_monotonic_time();
	total_s = mpd_status_get_total_time(s);
	volume = mpd_status_get_volume(s);
	random_on = mpd_status_get_random(s);
	repeat_on = mpd_status_get_repeat(s);
	single_on = mpd_status_get_single(s);
	consume_on = mpd_status_get_consume(s);
	cur_pos = mpd_status_get_song_pos(s);
	mpd_status_free(s);

	struct mpd_song *song = mpd_run_current_song(conn);
	artist[0] = title[0] = album[0] = '\0';
	if (song) {
		tag(artist, sizeof artist, song, MPD_TAG_ARTIST);
		tag(album, sizeof album, song, MPD_TAG_ALBUM);
		struct track t;
		fill(&t, song);
		tag(title, sizeof title, song, MPD_TAG_TITLE);
		if (!title[0])
			g_strlcpy(title, t.label, sizeof title);
		if (strcmp(t.uri, art_uri))
			fetch_art(t.uri, mpd_song_get_last_modified(song));
		mpd_song_free(song);
	} else if (art_uri[0]) {
		fetch_art("", 0);
	}
	if (!check())
		return;

	nqueue = 0;
	if (mpd_send_list_queue_meta(conn)) {
		struct mpd_song *q;
		while ((q = mpd_recv_song(conn))) {
			if (nqueue < MAXQ)
				fill(&queue[nqueue++], q);
			mpd_song_free(q);
		}
		mpd_response_finish(conn);
	}
	static int placed;
	if (!placed && cur_pos >= 0) { /* open on the playing track */
		qsel = cur_pos;
		placed = 1;
	}
	check();
	redraw();
}

static gboolean on_idle(gint fd, GIOCondition c, gpointer u)
{
	(void)fd, (void)c, (void)u;
	mpd_recv_idle(conn, false);
	if (!check())
		return G_SOURCE_REMOVE;
	refresh();
	if (conn)
		mpd_send_idle(conn);
	return G_SOURCE_CONTINUE;
}

/* Commands go out between idles: leave idle, act, refresh, idle again. */
static int begin(void)
{
	if (!conn)
		return 0;
	mpd_run_noidle(conn);
	return check();
}

static void end(void)
{
	if (!check())
		return;
	refresh();
	if (conn)
		mpd_send_idle(conn);
}

static void connect_mpd(void)
{
	retry_id = 0;
	conn = mpd_connection_new(NULL, 0, 2000); /* MPD_HOST / MPD_PORT, else localhost:6600 */
	if (!conn || mpd_connection_get_error(conn) != MPD_ERROR_SUCCESS) {
		if (conn)
			check();
		return;
	}
	st.msg[0] = '\0';
	refresh();
	if (!conn)
		return;
	mpd_send_idle(conn);
	watch_id = g_unix_fd_add(mpd_connection_get_fd(conn), G_IO_IN, on_idle, NULL);
}

static gboolean tick(gpointer u)
{
	(void)u;
	if (state == MPD_STATE_PLAY && ui_current() == &music_tab)
		redraw();
	return G_SOURCE_CONTINUE;
}

static void music_init(void)
{
	connect_mpd();
	g_timeout_add_seconds(1, tick, NULL);
}

static void run_search(void)
{
	nresults = 0;
	rsel = rscroll = 0;
	if (qlen < 2 || !begin()) {
		redraw();
		return;
	}
	/* every word must match some tag, case-insensitively */
	mpd_search_db_songs(conn, false);
	char *words = g_strdup(query), *save = NULL;
	for (char *w = strtok_r(words, " ", &save); w; w = strtok_r(NULL, " ", &save))
		mpd_search_add_any_tag_constraint(conn, MPD_OPERATOR_DEFAULT, w);
	g_free(words);
	mpd_search_add_window(conn, 0, MAXR);
	if (mpd_search_commit(conn)) {
		struct mpd_song *s;
		while ((s = mpd_recv_song(conn))) {
			if (nresults < MAXR)
				fill(&results[nresults++], s);
			mpd_song_free(s);
		}
		mpd_response_finish(conn);
	}
	end();
}

static void fmt_time(char *buf, size_t n, unsigned s)
{
	if (s >= 3600)
		snprintf(buf, n, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
	else
		snprintf(buf, n, "%u:%02u", s / 60, s % 60);
}

static void draw_list(cairo_t *cr, PangoLayout *l, int x, int y, int w, int bottom,
		      struct track *v, int n, int sel, int *scroll, int mark)
{
	int vis = ui_follow(scroll, sel, n, (bottom - y) / LINE);
	int dur_x = x + w - 8 * CHAR_W;
	for (int i = 0; i < n; i++)
		row_y[i] = -1;
	for (int i = *scroll; i < n && i < *scroll + vis; i++) {
		char buf[16];
		row_y[i] = y;
		if (i == sel)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		if (i == mark)
			ui_text(cr, l, x, y + 2 * PX, 0, COL_IRIS, "*");
		ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, dur_x - x - 3 * CHAR_W,
			i == mark ? COL_FG0 : COL_FG1, v[i].label);
		fmt_time(buf, sizeof buf, v[i].dur);
		ui_text(cr, l, x + w - (int)strlen(buf) * CHAR_W, y + 2 * PX, 0, COL_FG2, buf);
		y += LINE;
	}
}

static void music_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	char buf[320], a[16], b[16];
	if (!conn) {
		ui_text(cr, l, x, y + 2 * PX, w, COL_ERROR, st.msg[0] ? st.msg : "mpd: not connected");
		return;
	}

	/* now playing, with the cover to its left when there is one */
	int nx = x, nw = w;
	if (art) {
		cairo_set_source_surface(cr, art, x, y + PAD / 2);
		cairo_rectangle(cr, x, y + PAD / 2, ART, ART);
		cairo_fill(cr);
		nx = x + ART + 2 * PAD;
		nw = x + w - nx;
	}
	unsigned el = elapsed_ms / 1000;
	if (state == MPD_STATE_PLAY)
		el = (unsigned)((elapsed_ms + (g_get_monotonic_time() - elapsed_at) / 1000) / 1000);
	if (total_s && el > total_s)
		el = total_s;
	const char *sname = state == MPD_STATE_PLAY ? "playing" : state == MPD_STATE_PAUSE ? "paused" : "stopped";
	ui_text(cr, l, nx, y + 2 * PX, 0, state == MPD_STATE_PLAY ? COL_IRIS : COL_FG2, sname);
	fmt_time(a, sizeof a, el);
	fmt_time(b, sizeof b, total_s);
	snprintf(buf, sizeof buf, "%s / %s", a, b);
	int tw = (int)strlen(buf) * CHAR_W;
	if (state != MPD_STATE_STOP)
		ui_text(cr, l, x + w - tw, y + 2 * PX, 0, COL_FG1, buf);
	snprintf(buf, sizeof buf, "%s%s%s", artist, artist[0] ? " - " : "", title);
	ui_text(cr, l, nx + 9 * CHAR_W, y + 2 * PX, nw - 9 * CHAR_W - tw - 2 * CHAR_W, COL_FG0,
		state == MPD_STATE_STOP ? "" : buf);
	y += LINE;
	ui_text(cr, l, nx + 9 * CHAR_W, y + 2 * PX, nw - 9 * CHAR_W, COL_FG2,
		state == MPD_STATE_STOP ? "" : album);
	y += LINE;
	ui_rect(cr, nx, y + LINE / 2 - 2 * PX, nw, 4 * PX, COL_BG3);
	if (total_s)
		ui_rect(cr, nx, y + LINE / 2 - 2 * PX, (int)((double)nw * el / total_s), 4 * PX, COL_IRIS);
	y += LINE;

	int fx = nx;
	const struct {
		const char *name;
		int on;
	} flags[] = {{"random", random_on}, {"repeat", repeat_on}, {"single", single_on}, {"consume", consume_on}};
	if (volume >= 0) {
		snprintf(buf, sizeof buf, "vol %d%%", volume);
		fx += ui_text(cr, l, fx, y + 2 * PX, 0, COL_FG1, buf) + 3 * CHAR_W;
	}
	for (size_t i = 0; i < G_N_ELEMENTS(flags); i++)
		fx += ui_text(cr, l, fx, y + 2 * PX, 0, flags[i].on ? COL_IRIS : COL_FG3, flags[i].name) +
		      3 * CHAR_W;
	y += LINE + LINE / 2;

	if (searching) {
		snprintf(buf, sizeof buf, "/%s%s", query, typing ? "_" : "");
		ui_text(cr, l, x, y + 2 * PX, w, typing ? COL_IRIS : COL_FG1, buf);
		y += LINE;
		if (!nresults)
			ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, 0, COL_FG3,
				qlen < 2 ? "type to search the library" : "no matches");
		draw_list(cr, l, x, y, w, bottom, results, nresults, typing ? -1 : rsel, &rscroll, -1);
	} else {
		snprintf(buf, sizeof buf, "queue  %d", nqueue);
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, buf);
		y += LINE;
		if (!nqueue)
			ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, 0, COL_FG3, "empty, / to search");
		draw_list(cr, l, x, y, w, bottom, queue, nqueue, qsel, &qscroll, cur_pos);
	}
	if (st.msg[0])
		ui_text(cr, l, x, bottom + 2 * PX, w, st.col, st.msg);
}

static void leave_search(void)
{
	searching = typing = ui_capture = 0;
	redraw();
}

static void search_key(KeySym ks, const char *text)
{
	if (typing) {
		if (ks == XK_Escape)
			leave_search();
		else if (ks == XK_Return) {
			typing = 0;
			redraw();
		} else if (ks == XK_BackSpace) {
			if (qlen)
				query[--qlen] = '\0';
			run_search();
		} else if (text[0] >= ' ' && !text[1] && qlen + 1 < (int)sizeof query) {
			query[qlen++] = text[0];
			query[qlen] = '\0';
			run_search();
		}
		return;
	}
	struct track *t = rsel < nresults ? &results[rsel] : NULL;
	switch (ks) {
	case XK_Escape: case XK_q: leave_search(); return;
	case XK_slash: typing = 1; break;
	case XK_j: case XK_Down: if (rsel + 1 < nresults) rsel++; break;
	case XK_k: case XK_Up: if (rsel > 0) rsel--; break;
	case XK_g: case XK_Home: rsel = 0; break; /* gg arrives as g while capturing */
	case XK_G: case XK_End: rsel = nresults ? nresults - 1 : 0; break;
	case XK_Return: case XK_a:
		if (t && begin()) {
			int id = mpd_run_add_id(conn, t->uri);
			if (ks == XK_Return && id >= 0)
				mpd_run_play_id(conn, (unsigned)id);
			status_set(&st, COL_FG2, "%s %s", ks == XK_Return ? "playing" : "added", t->label);
			end();
		}
		return;
	default: return;
	}
	redraw();
}

static void music_key(KeySym ks, unsigned state_mask, const char *text)
{
	(void)state_mask;
	if (searching) {
		search_key(ks, text);
		return;
	}
	int d = pending_d;
	pending_d = 0;
	switch (ks) {
	case XK_j: case XK_Down: if (qsel + 1 < nqueue) qsel++; redraw(); return;
	case XK_k: case XK_Up: if (qsel > 0) qsel--; redraw(); return;
	case XK_Home: qsel = 0; redraw(); return;
	case XK_End: qsel = nqueue ? nqueue - 1 : 0; redraw(); return;
	case XK_slash:
		searching = typing = ui_capture = 1;
		run_search();
		return;
	case XK_d:
		if (!d) {
			pending_d = 1;
			return;
		}
		break;
	case XK_Return: case XK_space: case XK_less: case XK_greater: case XK_h: case XK_l:
	case XK_plus: case XK_equal: case XK_minus: case XK_r: case XK_R: case XK_s: case XK_c:
	case XK_D:
		break;
	default: return;
	}
	if (!begin())
		return;
	switch (ks) {
	case XK_Return: if (qsel < nqueue) mpd_run_play_pos(conn, (unsigned)qsel); break;
	case XK_space: mpd_run_toggle_pause(conn); break;
	case XK_less: mpd_run_previous(conn); break;
	case XK_greater: mpd_run_next(conn); break;
	case XK_h: mpd_run_seek_current(conn, -SEEK_S, true); break;
	case XK_l: mpd_run_seek_current(conn, SEEK_S, true); break;
	case XK_plus: case XK_equal: mpd_run_change_volume(conn, VOL_STEP); break;
	case XK_minus: mpd_run_change_volume(conn, -VOL_STEP); break;
	case XK_r: mpd_run_random(conn, !random_on); break;
	case XK_R: mpd_run_repeat(conn, !repeat_on); break;
	case XK_s: mpd_run_single(conn, !single_on); break;
	case XK_c: mpd_run_consume(conn, !consume_on); break;
	case XK_d: if (qsel < nqueue) mpd_run_delete(conn, (unsigned)qsel); break;
	case XK_D: mpd_run_clear(conn); break;
	}
	end();
}

static void music_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1)
		return;
	int n = searching ? nresults : nqueue;
	for (int i = 0; i < n; i++)
		if (row_y[i] >= 0 && y >= row_y[i] && y < row_y[i] + LINE) {
			if (searching) {
				rsel = i;
				typing = 0;
			} else {
				qsel = i;
			}
			redraw();
			return;
		}
}

const struct tab music_tab = {"music", music_init, music_draw, music_key, music_click};
