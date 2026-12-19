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
 * region, Space the monitor; a key then says what to do with the pick. */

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
		static const char *keys[][2] = {
			{"enter", "copy"}, {"s", "save"},  {"a", "annotate"}, {"r", "record"},
			{"t", "text"},     {"q", "qr"},    {"c", "color"},    {"esc", "back"},
		};
		int hy = t.y + t.h + 6;
		if (hy + TAB_FONT_PX + 4 > monitor_at(t.x, t.y).y + monitor_at(t.x, t.y).h)
			hy = t.y + t.h - TAB_FONT_PX - 10;
		int hx = t.x;
		for (size_t i = 0; i < G_N_ELEMENTS(keys); i++) {
			int w, h;
			snprintf(buf, sizeof buf, "%s %s", keys[i][0], keys[i][1]);
			pango_layout_set_text(l, buf, -1);
			pango_layout_get_pixel_size(l, &w, &h);
			ui_rect(cr, hx, hy, w + 12, h + 4, COL_BG0);
			int kw = ui_text(cr, l, hx + 6, hy + 2, 0, COL_IRIS, keys[i][0]);
			ui_text(cr, l, hx + 6 + kw + TAB_FONT_PX / 2, hy + 2, 0, COL_FG2, keys[i][1]);
			hx += w + 12;
		}
	}

	/* magnifier, kept on the pointer's monitor */
	struct rect m = monitor_at(px, py);
	int size = CELLS * ZOOM, mx = px + 24, my = py + 24;
	if (mx + size > m.x + m.w)
		mx = px - 24 - size;
	if (my + size + TAB_FONT_PX + 8 > m.y + m.h)
		my = py - 24 - size - TAB_FONT_PX - 8;
	cairo_save(cr);
	cairo_rectangle(cr, mx, my, size, size);
	cairo_clip(cr);
	cairo_translate(cr, mx, my);
	cairo_scale(cr, ZOOM, ZOOM);
	cairo_set_source_surface(cr, shot, -(px - CELLS / 2), -(py - CELLS / 2));
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_paint(cr);
	cairo_restore(cr);
	cairo_set_line_width(cr, 2);
	ui_rgb(cr, COL_LINE);
	cairo_rectangle(cr, mx - 1, my - 1, size + 2, size + 2);
	cairo_stroke(cr);
	ui_rgb(cr, COL_FG0);
	cairo_rectangle(cr, mx + CELLS / 2 * ZOOM, my + CELLS / 2 * ZOOM, ZOOM, ZOOM);
	cairo_stroke(cr);
	snprintf(buf, sizeof buf, "#%06x  %d,%d", pixel(px, py), px, py);
	label(cr, l, mx - 1, my + size + 2, buf, COL_FG1);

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

/* The region as a PNG, scale times its size. */
static int write_png(struct rect r, int scale, const char *path)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, r.w * scale, r.h * scale);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, scale, scale);
	cairo_set_source_surface(cr, shot_img, -r.x, -r.y);
	cairo_paint(cr);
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
	if (ks != XK_Return && ks != XK_KP_Enter && ks != XK_s && ks != XK_a && ks != XK_r &&
	    ks != XK_t && ks != XK_q)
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
	const char *clip = XCLIP " -selection clipboard -t image/png";
	if (ks == XK_s) {
		char *path = stamped(G_USER_DIRECTORY_PICTURES, "Pictures", "screenshots", ".png");
		if (write_png(r, 1, path))
			notify(path, "screenshot saved", path);
		g_free(path);
	} else if (ks == XK_t) {
		/* tesseract reads small screen text better at twice the size */
		char *out = write_png(r, 2, tmp)
			? run((const char *const[]){TESSERACT, tmp, "-", "-l", "eng+jpn", NULL}, NULL, 1)
			: NULL;
		g_strstrip(out ? out : (out = g_strdup("")));
		if (*out)
			copy_text(out);
		notify("", *out ? "text copied" : "no text found", out);
		g_free(out);
	} else if (ks == XK_q) {
		char *out = write_png(r, 1, tmp)
			? run((const char *const[]){ZBARIMG, "--raw", "-q", tmp, NULL}, NULL, 1)
			: NULL;
		if (out)
			copy_text(g_strstrip(out));
		notify("", out ? "code copied" : "no code found", out ? out : "");
		g_free(out);
	} else if (write_png(r, 1, tmp)) {
		run((const char *const[]){XCLIP, "-selection", "clipboard", "-t", "image/png", "-i",
					  tmp, NULL},
		    NULL, 0);
		if (ks == XK_a) {
			char *dir = user_dir(G_USER_DIRECTORY_PICTURES, "Pictures", "screenshots");
			char *pattern = g_build_filename(dir, "%Y-%m-%d-%H%M%S.png", NULL);
			run((const char *const[]){SATTY, "-f", tmp, "--early-exit", "--copy-command",
						  clip, "--output-filename", pattern, NULL},
			    NULL, 0);
			g_free(pattern);
			g_free(dir);
		} else {
			notify(tmp, "screenshot copied", "");
		}
	}
	unlink(tmp);
	g_free(tmp);
	return 1;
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
			if (pressed && !dragging && (abs(px - ax) > DRAG || abs(py - ay) > DRAG))
				dragging = 1;
		} else if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
			pressed = 1;
			chosen = dragging = 0;
			ax = ev.xbutton.x_root;
			ay = ev.xbutton.y_root;
		} else if (ev.type == ButtonRelease && ev.xbutton.button == Button1 && pressed) {
			sel = target(); /* the drag, or a click on a window */
			pressed = dragging = 0;
			chosen = sel.w > 0 && sel.h > 0;
		} else if (ev.type == ButtonPress && ev.xbutton.button == Button3) {
			if (!chosen)
				break;
			chosen = 0;
		} else if (ev.type == KeyPress) {
			KeySym ks = XLookupKeysym(&ev.xkey, 0);
			if (ks == XK_Escape) {
				if (!chosen && !dragging)
					break;
				chosen = pressed = dragging = 0;
			} else if (ks == XK_space) {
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
