#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/wait.h>

#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xinerama.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>

#include "bus.h"

/* xtalia grab: the screen is copied once and shown frozen in a window over
 * every monitor. Hover picks the window under the pointer, a drag picks a
 * region, Space the monitor; a key then says what to do with the pick.
 * a turns the pick into a canvas: marks drawn on it go out with copy and save. */

#define NOTIFY "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"
#define ZOOM 10 /* magnifier: CELLS x CELLS screen pixels, ZOOM px each */
#define CELLS 11
#define DRAG 4  /* px of movement before a press counts as a drag */

struct rect {
	int x, y, w, h;
};

static Display *dpy;
static Window root, win;
static int sw, sh;
static XImage *img;
static cairo_surface_t *shot_img; /* client copy: pixels for crops and the picker */
static cairo_surface_t *shot;     /* server copy: drawn from on every frame */
static cairo_surface_t *back, *front;
static PangoFontDescription *font;
static cairo_font_options_t *fontopts;
static GDBusConnection *bus;

static struct rect wins[512], mons[16];
static int nwins, nmons;
static int px, py;              /* pointer */
static int pressed, dragging, ax, ay;
static int chosen;
static struct rect sel;         /* the pick once chosen */

enum { PEN, ARROW, RECT, MARKER, TEXT, PIXEL };
struct pt {
	double x, y;
};
struct mark {
	int tool, size;
	unsigned col;
	GArray *pts; /* PEN and MARKER: the stroke; others: two corners, TEXT one */
	GString *text;
};
static const unsigned colors[] = {COL_ERROR, COL_WARN, COL_SUCCESS, COL_IRIS,
				  COL_MAUVE, COL_FG0,  COL_BG0};
static GPtrArray *marks;
static struct mark *live, *typing; /* being dragged out; taking keys */
static int annot, tool = ARROW, size = 2, coli;

static int inside(struct rect r, int x, int y)
{
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static struct rect clip_screen(struct rect r)
{
	int x1 = r.x < 0 ? 0 : r.x, y1 = r.y < 0 ? 0 : r.y;
	int x2 = r.x + r.w > sw ? sw : r.x + r.w, y2 = r.y + r.h > sh ? sh : r.y + r.h;
	return (struct rect){x1, y1, x2 > x1 ? x2 - x1 : 0, y2 > y1 ? y2 - y1 : 0};
}

static struct rect monitor_at(int x, int y)
{
	for (int i = 0; i < nmons; i++)
		if (inside(mons[i], x, y))
			return mons[i];
	return (struct rect){0, 0, sw, sh};
}

/* What a key acts on: the pick, else the drag, else what is under the pointer. */
static struct rect target(void)
{
	if (chosen)
		return sel;
	if (dragging) {
		int x = ax < px ? ax : px, y = ay < py ? ay : py;
		return clip_screen((struct rect){x, y, abs(px - ax) + 1, abs(py - ay) + 1});
	}
	for (int i = nwins - 1; i >= 0; i--) /* top of the stack last */
		if (inside(wins[i], px, py))
			return clip_screen(wins[i]);
	return monitor_at(px, py);
}

static unsigned pixel(int x, int y)
{
	unsigned char *row = cairo_image_surface_get_data(shot_img) +
			     y * cairo_image_surface_get_stride(shot_img);
	return ((uint32_t *)row)[x] & 0xffffff;
}

/* Before our window exists: the viewable top-level windows, bottom to top. */
static void collect(void)
{
	Window r, p, *kids;
	unsigned n;
	if (XQueryTree(dpy, root, &r, &p, &kids, &n)) {
		for (unsigned i = 0; i < n && nwins < (int)G_N_ELEMENTS(wins); i++) {
			XWindowAttributes a;
			if (!XGetWindowAttributes(dpy, kids[i], &a) || a.map_state != IsViewable ||
			    a.class != InputOutput)
				continue;
			struct rect w = {a.x, a.y, a.width + 2 * a.border_width,
					 a.height + 2 * a.border_width};
			if (w.w >= sw && w.h >= sh) /* compositor or desktop layers */
				continue;
			wins[nwins++] = w;
		}
		XFree(kids);
	}
	int n2;
	XineramaScreenInfo *s = XineramaQueryScreens(dpy, &n2);
	for (int i = 0; s && i < n2 && nmons < (int)G_N_ELEMENTS(mons); i++)
		mons[nmons++] = (struct rect){s[i].x_org, s[i].y_org, s[i].width, s[i].height};
	XFree(s);
}

static void mark_free(gpointer p)
{
	struct mark *m = p;
	g_array_free(m->pts, TRUE);
	g_string_free(m->text, TRUE);
	g_free(m);
}

static struct mark *mark_new(int x, int y)
{
	struct mark *m = g_new0(struct mark, 1);
	m->tool = tool;
	m->size = size;
	m->col = colors[coli];
	m->pts = g_array_new(FALSE, FALSE, sizeof(struct pt));
	m->text = g_string_new(NULL);
	struct pt p = {x + 0.5, y + 0.5};
	g_array_append_val(m->pts, p);
	if (tool != TEXT)
		g_array_append_val(m->pts, p);
	g_ptr_array_add(marks, m);
	return m;
}

/* A new pick starts a clean canvas. */
static void unchoose(void)
{
	chosen = annot = 0;
	live = typing = NULL;
	g_ptr_array_set_size(marks, 0);
}

static struct rect span(struct pt a, struct pt b)
{
	int x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
	return (struct rect){x, y, abs((int)b.x - (int)a.x), abs((int)b.y - (int)a.y)};
}

/* Mosaic of the frozen screen under r, block px a tile. */
static void pixelate(cairo_t *cr, struct rect r, int block)
{
	if (r.w < 1 || r.h < 1)
		return;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, (r.w + block - 1) / block,
							(r.h + block - 1) / block);
	cairo_t *c = cairo_create(s);
	cairo_scale(c, 1.0 / block, 1.0 / block);
	cairo_set_source_surface(c, shot_img, -r.x, -r.y);
	cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_GOOD);
	cairo_paint(c);
	cairo_destroy(c);
	cairo_save(cr);
	cairo_rectangle(cr, r.x, r.y, r.w, r.h);
	cairo_clip(cr);
	cairo_translate(cr, r.x, r.y);
	cairo_scale(cr, block, block);
	cairo_set_source_surface(cr, s, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_paint(cr);
	cairo_restore(cr);
	cairo_surface_destroy(s);
}

static void draw_mark(cairo_t *cr, struct mark *m)
{
	struct pt *p = (struct pt *)m->pts->data;
	int n = m->pts->len;
	double w = 2 * m->size;
	ui_rgb(cr, m->col);
	cairo_set_line_width(cr, w);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (m->tool) {
	case MARKER:
		cairo_set_line_width(cr, 8 * m->size);
		cairo_set_source_rgba(cr, (m->col >> 16 & 0xff) / 255.0, (m->col >> 8 & 0xff) / 255.0,
				      (m->col & 0xff) / 255.0, 0.35);
		/* fall through */
	case PEN:
		cairo_move_to(cr, p[0].x, p[0].y);
		for (int i = 1; i < n; i++)
			cairo_line_to(cr, p[i].x, p[i].y);
		cairo_stroke(cr);
		break;
	case RECT: {
		struct rect r = span(p[0], p[1]);
		cairo_rectangle(cr, r.x + 0.5, r.y + 0.5, r.w, r.h);
		cairo_stroke(cr);
		break;
	}
	case ARROW: {
		double dx = p[1].x - p[0].x, dy = p[1].y - p[0].y, len = hypot(dx, dy);
		if (len < 1)
			break;
		double head = 4 * w + 8, ux = dx / len, uy = dy / len;
		double bx = p[1].x - ux * head, by = p[1].y - uy * head;
		cairo_move_to(cr, p[0].x, p[0].y);
		cairo_line_to(cr, bx + ux * head / 2, by + uy * head / 2);
		cairo_stroke(cr);
		cairo_move_to(cr, p[1].x, p[1].y);
		cairo_line_to(cr, bx - uy * head / 2, by + ux * head / 2);
		cairo_line_to(cr, bx + uy * head / 2, by - ux * head / 2);
		cairo_close_path(cr);
		cairo_fill(cr);
		break;
	}
	case PIXEL:
		pixelate(cr, span(p[0], p[1]), 4 * m->size + 4);
		break;
	case TEXT: {
		PangoLayout *l = pango_cairo_create_layout(cr);
		PangoFontDescription *fd = pango_font_description_copy(font);
		pango_font_description_set_absolute_size(fd, 16 * m->size * PANGO_SCALE);
		pango_layout_set_font_description(l, fd);
		pango_cairo_context_set_font_options(pango_layout_get_context(l), fontopts);
		pango_layout_set_text(l, m->text->str, -1);
		ui_rgb(cr, m->col);
		cairo_move_to(cr, (int)p[0].x, (int)p[0].y);
		pango_cairo_show_layout(cr, l);
		if (m == typing) { /* caret */
			int tw, th;
			pango_layout_get_pixel_size(l, &tw, &th);
			cairo_rectangle(cr, (int)p[0].x + tw + 1, (int)p[0].y, m->size, 16 * m->size);
			cairo_fill(cr);
		}
		pango_font_description_free(fd);
		g_object_unref(l);
		break;
	}
	}
}

static void draw_marks(cairo_t *cr)
{
	cairo_save(cr);
	cairo_rectangle(cr, sel.x, sel.y, sel.w, sel.h);
	cairo_clip(cr);
	for (guint i = 0; i < marks->len; i++)
		draw_mark(cr, marks->pdata[i]);
	cairo_restore(cr);
}

/* One row of key hints under the pick; on marks the current tool. */
static void hints(cairo_t *cr, PangoLayout *l, struct rect t)
{
	static const struct {
		const char *key, *what;
		int tool;
	} act_keys[] = {
		{"enter", "copy", -1}, {"s", "save", -1}, {"a", "annotate", -1}, {"r", "record", -1},
		{"t", "text", -1},     {"q", "qr", -1},   {"c", "color", -1},    {"esc", "back", -1},
	}, mark_keys[] = {
		{"p", "pen", PEN},      {"a", "arrow", ARROW}, {"r", "rect", RECT},   {"m", "marker", MARKER},
		{"t", "text", TEXT},    {"x", "pixelate", PIXEL}, {"c", "color", -2}, {"[ ]", "size", -3},
		{"u", "undo", -1},      {"enter", "copy", -1}, {"s", "save", -1},     {"esc", "done", -1},
	};
	int n = annot ? (int)G_N_ELEMENTS(mark_keys) : (int)G_N_ELEMENTS(act_keys);
	struct rect m = monitor_at(t.x, t.y);
	int hy = t.y + t.h + 6;
	if (hy + TAB_FONT_PX + 4 > m.y + m.h)
		hy = t.y + t.h - TAB_FONT_PX - 10;
	int hx = t.x;
	char buf[64];
	for (int i = 0; i < n; i++) {
		const char *key = annot ? mark_keys[i].key : act_keys[i].key;
		const char *what = annot ? mark_keys[i].what : act_keys[i].what;
		int kt = annot ? mark_keys[i].tool : -1;
		if (kt == -3)
			snprintf(buf, sizeof buf, "%s %s %d", key, what, size);
		else
			snprintf(buf, sizeof buf, "%s %s", key, what);
		int w, h;
		pango_layout_set_text(l, buf, -1);
		pango_layout_get_pixel_size(l, &w, &h);
		int extra = kt == -2 ? h + 2 : 0; /* swatch */
		int on = kt == tool && annot;
		ui_rect(cr, hx, hy, w + 12 + extra, h + 4, on ? COL_BG3 : COL_BG0);
		int kw = ui_text(cr, l, hx + 6, hy + 2, 0, COL_IRIS, key);
		int ww = ui_text(cr, l, hx + 6 + kw + TAB_FONT_PX / 2, hy + 2, 0, on ? COL_FG0 : COL_FG2,
				 kt == -3 ? buf + strlen(key) + 1 : what);
		if (kt == -2)
			ui_rect(cr, hx + 6 + kw + TAB_FONT_PX / 2 + ww + 4, hy + 4, h - 4, h - 4,
				colors[coli]);
		hx += w + 12 + extra;
	}
}

static void label(cairo_t *cr, PangoLayout *l, int x, int y, const char *s, unsigned col)
{
	int w, h;
	pango_layout_set_text(l, s, -1);
	pango_layout_get_pixel_size(l, &w, &h);
	ui_rect(cr, x, y, w + 8, h + 4, COL_BG0);
	ui_text(cr, l, x + 4, y + 2, 0, col, s);
}

static void draw(void)
{
	cairo_t *cr = cairo_create(back);
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, font);
	pango_cairo_context_set_font_options(pango_layout_get_context(l), fontopts);
	struct rect t = target();

	/* ponytail: repaints the whole screen per frame, all server side. Fine
	 * for two 1080p monitors; track dirty rects if it ever lags. */
	cairo_set_source_surface(cr, shot, 0, 0);
	cairo_paint(cr);
	cairo_rectangle(cr, 0, 0, sw, sh);
	cairo_rectangle(cr, t.x, t.y, t.w, t.h);
	cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
	cairo_set_source_rgba(cr, (COL_BG0 >> 16 & 0xff) / 255.0, (COL_BG0 >> 8 & 0xff) / 255.0,
			      (COL_BG0 & 0xff) / 255.0, 0.55);
	cairo_fill(cr);
	cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
	ui_rgb(cr, chosen ? COL_IRIS : COL_MAUVE);
	cairo_set_line_width(cr, 2);
	cairo_rectangle(cr, t.x + 1, t.y + 1, t.w - 2, t.h - 2);
	cairo_stroke(cr);

	char buf[96];
	snprintf(buf, sizeof buf, "%dx%d", t.w, t.h);
	label(cr, l, t.x, t.y >= TAB_FONT_PX + 8 ? t.y - TAB_FONT_PX - 6 : t.y + 4, buf, COL_FG1);

	if (chosen) {
		draw_marks(cr);
		hints(cr, l, t);
	}

	if (annot)
		goto done;
	/* magnifier, kept on the pointer's monitor */
	struct rect m = monitor_at(px, py);
	int mag = CELLS * ZOOM, mx = px + 24, my = py + 24;
	if (mx + mag > m.x + m.w)
		mx = px - 24 - mag;
	if (my + mag + TAB_FONT_PX + 8 > m.y + m.h)
		my = py - 24 - mag - TAB_FONT_PX - 8;
	cairo_save(cr);
	cairo_rectangle(cr, mx, my, mag, mag);
	cairo_clip(cr);
	cairo_translate(cr, mx, my);
	cairo_scale(cr, ZOOM, ZOOM);
	cairo_set_source_surface(cr, shot, -(px - CELLS / 2), -(py - CELLS / 2));
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_paint(cr);
	cairo_restore(cr);
	cairo_set_line_width(cr, 2);
	ui_rgb(cr, COL_LINE);
	cairo_rectangle(cr, mx - 1, my - 1, mag + 2, mag + 2);
	cairo_stroke(cr);
	ui_rgb(cr, COL_FG0);
	cairo_rectangle(cr, mx + CELLS / 2 * ZOOM, my + CELLS / 2 * ZOOM, ZOOM, ZOOM);
	cairo_stroke(cr);
	snprintf(buf, sizeof buf, "#%06x  %d,%d", pixel(px, py), px, py);
	label(cr, l, mx - 1, my + mag + 2, buf, COL_FG1);

done:
	g_object_unref(l);
	cairo_destroy(cr);
	cr = cairo_create(front);
	cairo_set_source_surface(cr, back, 0, 0);
	cairo_paint(cr);
	cairo_destroy(cr);
	XFlush(dpy);
}

static void notify(const char *icon, const char *summary, const char *body)
{
	if (!bus)
		return;
	GVariant *r = bus_call(bus, NOTIFY, NOTIFY_PATH, NOTIFY, "Notify",
			       g_variant_new("(susssasa{sv}i)", "xtalia", 0, icon, summary, body,
					     NULL, NULL, -1),
			       "(u)");
	if (r)
		g_variant_unref(r);
}

/* Runs argv with input on stdin. With capture, returns its stdout, or NULL if it
 * failed. Without, stdout goes nowhere: xclip forks a child that keeps the
 * selection, and a pipe it inherited would never close. */
static char *run(const char *const *argv, const char *input, int capture)
{
	GError *e = NULL;
	GSubprocessFlags f = (capture ? G_SUBPROCESS_FLAGS_STDOUT_PIPE
				      : G_SUBPROCESS_FLAGS_STDOUT_SILENCE) |
			     G_SUBPROCESS_FLAGS_STDERR_SILENCE |
			     (input ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0);
	GSubprocess *p = g_subprocess_newv(argv, f, &e);
	char *out = NULL;
	if (p && g_subprocess_communicate_utf8(p, input, NULL, capture ? &out : NULL, NULL, &e) &&
	    !g_subprocess_get_successful(p)) {
		g_free(out);
		out = NULL;
	}
	if (e) {
		fprintf(stderr, "xtalia: %s: %s\n", argv[0], e->message);
		g_error_free(e);
	}
	if (p)
		g_object_unref(p);
	return out;
}

static void copy_text(const char *s)
{
	run((const char *const[]){XCLIP, "-selection", "clipboard", NULL}, s, 0);
}

/* The region as a PNG, scale times its size, with the marks if asked. */
static int write_png(struct rect r, int scale, int with_marks, const char *path)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, r.w * scale, r.h * scale);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, scale, scale);
	cairo_translate(cr, -r.x, -r.y);
	cairo_set_source_surface(cr, shot_img, 0, 0);
	cairo_paint(cr);
	if (with_marks && chosen)
		draw_marks(cr);
	cairo_destroy(cr);
	int ok = cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS;
	cairo_surface_destroy(s);
	if (!ok)
		fprintf(stderr, "xtalia: cannot write %s\n", path);
	return ok;
}

static char *user_dir(GUserDirectory d, const char *fallback, const char *sub)
{
	const char *base = g_get_user_special_dir(d);
	char *dir = base ? g_build_filename(base, sub, NULL)
			 : g_build_filename(g_get_home_dir(), fallback, sub, NULL);
	g_mkdir_with_parents(dir, 0755);
	return dir;
}

static char *stamped(GUserDirectory d, const char *fallback, const char *sub, const char *ext)
{
	char *dir = user_dir(d, fallback, sub);
	char name[64];
	time_t now = time(NULL);
	strftime(name, sizeof name - 8, "%Y-%m-%d-%H%M%S", localtime(&now));
	strcat(name, ext);
	char *path = g_build_filename(dir, name, NULL);
	g_free(dir);
	return path;
}

static char *rec_pidfile(void)
{
	return g_build_filename(g_get_user_runtime_dir(), "xtalia-rec.pid", NULL);
}

/* Blocking, unlike bus_set: the unpause must land before this process exits. */
static void set_paused(int on)
{
	GVariant *r = bus ? bus_call(bus, NOTIFY, NOTIFY_PATH, "org.freedesktop.DBus.Properties",
				     "Set",
				     g_variant_new("(ssv)", "org.dunstproject.cmd0", "paused",
						   g_variant_new_boolean(on)),
				     NULL)
			  : NULL;
	if (r)
		g_variant_unref(r);
}

/* gpu-screen-recorder in the foreground: this process stays until a second
 * xtalia grab sends it SIGINT, which every gsr version takes as save and quit. */
static void record(struct rect r)
{
	char geo[64], pidbuf[16], *pidfile = rec_pidfile();
	char *out = stamped(G_USER_DIRECTORY_VIDEOS, "Videos", "clips", ".mp4");
	snprintf(geo, sizeof geo, "%dx%d+%d+%d", r.w & ~1, r.h & ~1, r.x, r.y);
	/* from PATH: its gsr-kms-server wrapper (setcap, on NixOS
	 * programs.gpu-screen-recorder) only talks to the same version */
	const char *argv[] = {"gpu-screen-recorder", "-w", geo, "-f", "60", "-a",
			      "default_output", "-o", out, NULL};
	GPid pid;
	int errfd;
	GString *err = g_string_new(NULL);
	int ok = g_spawn_async_with_pipes(NULL, (char **)argv, NULL,
					  G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_SEARCH_PATH |
						  G_SPAWN_STDOUT_TO_DEV_NULL,
					  NULL, NULL, &pid, NULL, NULL, &errfd, NULL);
	if (ok) {
		snprintf(pidbuf, sizeof pidbuf, "%d", (int)pid);
		g_file_set_contents(pidfile, pidbuf, -1, NULL);
		notify("", "recording", "xtalia grab again to stop");
		set_paused(1);
		char buf[4096];
		ssize_t n;
		while ((n = read(errfd, buf, sizeof buf)) > 0)
			g_string_append_len(err, buf, n);
		close(errfd);
		int status;
		waitpid(pid, &status, 0);
		unlink(pidfile);
		/* unpause even if the recorder died on startup */
		set_paused(0);
		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		     g_file_test(out, G_FILE_TEST_EXISTS);
	}
	if (ok) {
		notify("", "recording saved", out);
	} else {
		/* its last line says why */
		g_strstrip(err->str);
		char *nl = strrchr(err->str, '\n');
		notify("", "recording failed", nl ? nl + 1 : err->str);
		fputs(err->str, stderr);
		fputc('\n', stderr);
	}
	g_string_free(err, TRUE);
	g_free(pidfile);
	g_free(out);
}

/* A recording in progress: stop it, nothing else. */
static int stop_recording(void)
{
	char *pidfile = rec_pidfile(), *s = NULL, *comm = NULL;
	int pid = 0, stopped = 0;
	if (g_file_get_contents(pidfile, &s, NULL, NULL) && (pid = atoi(s)) > 0) {
		char *path = g_strdup_printf("/proc/%d/comm", pid);
		/* a stale file can name a pid the kernel has since reused */
		if (g_file_get_contents(path, &comm, NULL, NULL) &&
		    g_str_has_prefix(comm, "gpu-screen-rec"))
			stopped = kill(pid, SIGINT) == 0;
		g_free(path);
	}
	g_free(comm);
	g_free(s);
	g_free(pidfile);
	return stopped;
}

static void hide(void)
{
	XUngrabPointer(dpy, CurrentTime);
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	XSync(dpy, False);
}

/* Takes the pick off the screen and does what key says. 0 if key means nothing. */
static int act(KeySym ks)
{
	struct rect r = target();
	if (ks == XK_c) {
		char hex[8], *tmp = g_build_filename(g_get_user_runtime_dir(), "xtalia-color.png", NULL);
		unsigned c = pixel(px, py);
		snprintf(hex, sizeof hex, "#%06x", c);
		hide();
		copy_text(hex);
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 64, 64);
		cairo_t *cr = cairo_create(s);
		ui_rgb(cr, c);
		cairo_paint(cr);
		cairo_destroy(cr);
		int ok = cairo_surface_write_to_png(s, tmp) == CAIRO_STATUS_SUCCESS;
		cairo_surface_destroy(s);
		notify(ok ? tmp : "", hex, "color copied");
		unlink(tmp);
		g_free(tmp);
		return 1;
	}
	if (ks != XK_Return && ks != XK_KP_Enter && ks != XK_s && ks != XK_r && ks != XK_t &&
	    ks != XK_q)
		return 0;
	if (r.w < 1 || r.h < 1)
		return 0;
	hide();
	if (ks == XK_r) {
		struct timespec ts = {0, 50000000}; /* let the compositor repaint without us */
		nanosleep(&ts, NULL);
		record(r);
		return 1;
	}

	char *tmp = g_strdup_printf("%s/xtalia-grab-%d.png", g_get_user_runtime_dir(), (int)getpid());
	if (ks == XK_s) {
		char *path = stamped(G_USER_DIRECTORY_PICTURES, "Pictures", "screenshots", ".png");
		if (write_png(r, 1, 1, path))
			notify(path, "screenshot saved", path);
		g_free(path);
	} else if (ks == XK_t) {
		/* tesseract reads small screen text better at twice the size */
		char *out = write_png(r, 2, 0, tmp)
			? run((const char *const[]){TESSERACT, tmp, "-", "-l", "eng+jpn", NULL}, NULL, 1)
			: NULL;
		g_strstrip(out ? out : (out = g_strdup("")));
		if (*out)
			copy_text(out);
		notify("", *out ? "text copied" : "no text found", out);
		g_free(out);
	} else if (ks == XK_q) {
		char *out = write_png(r, 1, 0, tmp)
			? run((const char *const[]){ZBARIMG, "--raw", "-q", tmp, NULL}, NULL, 1)
			: NULL;
		if (out)
			copy_text(g_strstrip(out));
		notify("", out ? "code copied" : "no code found", out ? out : "");
		g_free(out);
	} else if (write_png(r, 1, 1, tmp)) {
		run((const char *const[]){XCLIP, "-selection", "clipboard", "-t", "image/png", "-i",
					  tmp, NULL},
		    NULL, 0);
		notify(tmp, "screenshot copied", "");
	}
	unlink(tmp);
	g_free(tmp);
	return 1;
}

/* Keys while a text mark takes input. */
static void type_key(XKeyEvent *e)
{
	char buf[8];
	KeySym ks;
	XLookupString(e, buf, sizeof buf, &ks, NULL);
	if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_Escape) {
		if (!typing->text->len)
			g_ptr_array_remove(marks, typing);
		typing = NULL;
	} else if (ks == XK_BackSpace) {
		if (typing->text->len) {
			char *prev = g_utf8_find_prev_char(typing->text->str,
							   typing->text->str + typing->text->len);
			g_string_truncate(typing->text, prev ? prev - typing->text->str : 0);
		}
	} else {
		/* ponytail: keysym to Unicode covers Latin-1 and Unicode keysyms; no input
		 * method, so no kana or kanji typed in */
		gunichar c = ks >= 0x20 && ks <= 0xff ? (gunichar)ks
			     : (ks & 0xff000000) == 0x01000000 ? (gunichar)(ks & 0xffffff) : 0;
		if (c && g_unichar_isprint(c))
			g_string_append_unichar(typing->text, c);
	}
}

/* Keys on the canvas. 1 if grab is done. */
static int mark_key(KeySym ks, unsigned state)
{
	static const KeySym tools[] = {[PEN] = XK_p,    [ARROW] = XK_a, [RECT] = XK_r,
				       [MARKER] = XK_m, [TEXT] = XK_t,  [PIXEL] = XK_x};
	for (int i = 0; i < (int)G_N_ELEMENTS(tools); i++)
		if (ks == tools[i])
			tool = i;
	if (ks == XK_c)
		coli = (coli + 1) % G_N_ELEMENTS(colors);
	else if (ks == XK_bracketleft && size > 1)
		size--;
	else if (ks == XK_bracketright && size < 5)
		size++;
	else if ((ks == XK_u || (ks == XK_z && state & ControlMask)) && marks->len)
		g_ptr_array_set_size(marks, marks->len - 1);
	else if (ks == XK_Escape)
		annot = 0;
	else if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_s)
		return act(ks);
	return 0;
}

static int capture(void)
{
	img = XGetImage(dpy, root, 0, 0, sw, sh, AllPlanes, ZPixmap);
	if (!img || img->bits_per_pixel != 32 || img->red_mask != 0xff0000 ||
	    img->green_mask != 0xff00 || img->blue_mask != 0xff) {
		fputs("xtalia: grab needs a 24-bit TrueColor screen\n", stderr);
		return 0;
	}
	shot_img = cairo_image_surface_create_for_data((unsigned char *)img->data,
						       CAIRO_FORMAT_RGB24, sw, sh,
						       img->bytes_per_line);
	int depth = DefaultDepth(dpy, DefaultScreen(dpy));
	Visual *vis = DefaultVisual(dpy, DefaultScreen(dpy));
	Pixmap pm = XCreatePixmap(dpy, root, sw, sh, depth);
	XPutImage(dpy, pm, DefaultGC(dpy, DefaultScreen(dpy)), img, 0, 0, 0, 0, sw, sh);
	shot = cairo_xlib_surface_create(dpy, pm, vis, sw, sh);
	back = cairo_xlib_surface_create(dpy, XCreatePixmap(dpy, root, sw, sh, depth), vis, sw, sh);
	return 1;
}

int grab_main(Display *d, PangoFontDescription *f, cairo_font_options_t *fo)
{
	dpy = d;
	font = f;
	fontopts = fo;
	root = DefaultRootWindow(dpy);
	sw = DisplayWidth(dpy, DefaultScreen(dpy));
	sh = DisplayHeight(dpy, DefaultScreen(dpy));
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	marks = g_ptr_array_new_with_free_func(mark_free);

	if (stop_recording())
		return 0;
	collect();
	if (!capture())
		return 1;

	XSetWindowAttributes wa = {
		.override_redirect = True,
		.event_mask = ExposureMask | KeyPressMask,
	};
	win = XCreateWindow(dpy, root, 0, 0, sw, sh, 0, CopyFromParent, InputOutput,
			    CopyFromParent, CWOverrideRedirect | CWEventMask, &wa);
	XClassHint ch = {"xtalia-grab", "xtalia"};
	XSetClassHint(dpy, win, &ch);
	front = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, DefaultScreen(dpy)), sw, sh);
	Window r, c;
	int wx, wy;
	unsigned m;
	XQueryPointer(dpy, root, &r, &c, &px, &py, &wx, &wy, &m);
	draw();
	XMapRaised(dpy, win);
	Cursor cur = XCreateFontCursor(dpy, XC_crosshair);
	if (!ui_grab_input(dpy, win, cur)) {
		fputs("xtalia: cannot grab input\n", stderr);
		return 1;
	}

	for (;;) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		if (ev.type == MotionNotify) {
			while (XCheckTypedEvent(dpy, MotionNotify, &ev))
				; /* only the latest position matters */
			px = ev.xmotion.x_root;
			py = ev.xmotion.y_root;
			if (live) {
				struct pt p = {px + 0.5, py + 0.5};
				if (live->tool == PEN || live->tool == MARKER)
					g_array_append_val(live->pts, p);
				else
					g_array_index(live->pts, struct pt, 1) = p;
			}
			if (pressed && !dragging && (abs(px - ax) > DRAG || abs(py - ay) > DRAG))
				dragging = 1;
		} else if (ev.type == ButtonPress && ev.xbutton.button == Button1 && annot) {
			typing = NULL;
			struct mark *m = mark_new(ev.xbutton.x_root, ev.xbutton.y_root);
			if (m->tool == TEXT)
				typing = m;
			else
				live = m;
		} else if (ev.type == ButtonRelease && ev.xbutton.button == Button1 && live) {
			live = NULL;
		} else if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
			pressed = 1;
			unchoose();
			dragging = 0;
			ax = ev.xbutton.x_root;
			ay = ev.xbutton.y_root;
		} else if (ev.type == ButtonRelease && ev.xbutton.button == Button1 && pressed) {
			sel = target(); /* the drag, or a click on a window */
			pressed = dragging = 0;
			chosen = sel.w > 0 && sel.h > 0;
		} else if (ev.type == ButtonPress && ev.xbutton.button == Button3) {
			if (annot)
				annot = 0;
			else if (!chosen)
				break;
			else
				unchoose();
		} else if (ev.type == KeyPress && typing) {
			type_key(&ev.xkey);
		} else if (ev.type == KeyPress && annot) {
			if (mark_key(XLookupKeysym(&ev.xkey, 0), ev.xkey.state))
				return 0;
		} else if (ev.type == KeyPress) {
			KeySym ks = XLookupKeysym(&ev.xkey, 0);
			if (ks == XK_Escape) {
				if (!chosen && !dragging)
					break;
				unchoose();
				pressed = dragging = 0;
			} else if (ks == XK_a) {
				struct rect t = target();
				if (t.w > 0 && t.h > 0) {
					sel = t;
					chosen = annot = 1;
					pressed = dragging = 0;
				}
			} else if (ks == XK_space) {
				unchoose();
				sel = monitor_at(px, py);
				chosen = 1;
			} else if (ks == XK_h || ks == XK_j || ks == XK_k || ks == XK_l) {
				/* nudge the pointer a pixel for the picker */
				px += ks == XK_l ? 1 : ks == XK_h ? -1 : 0;
				py += ks == XK_j ? 1 : ks == XK_k ? -1 : 0;
				px = px < 0 ? 0 : px >= sw ? sw - 1 : px;
				py = py < 0 ? 0 : py >= sh ? sh - 1 : py;
				XWarpPointer(dpy, None, root, 0, 0, 0, 0, px, py);
			} else if (act(ks)) {
				return 0;
			}
		}
		if (!XPending(dpy))
			draw();
	}
	hide();
	return 0;
}
