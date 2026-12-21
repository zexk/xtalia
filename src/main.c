#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xutil.h>
#include <X11/extensions/Xinerama.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <fontconfig/fontconfig.h>
#include <glib-unix.h>

#include "xtalia.h"

#define WIN_W (760 * PX)
#define WIN_H (360 * PX)
#define TAB_PAD 8
#define TAB_H (TAB_FONT_PX + TAB_PAD)

static const struct tab *tabs[] = {
	&audio_tab, &music_tab, &network_tab, &bluetooth_tab, &calendar_tab,
	&notifications_tab, &power_tab, &monitor_tab, &services_tab, &ports_tab, &processes_tab, &system_tab,
};
#define NTABS (int)(sizeof tabs / sizeof *tabs)

static Display *dpy;
static Window win;
static cairo_surface_t *surf;
static PangoFontDescription *font, *tab_font;
static cairo_font_options_t *fontopts;
static GMainLoop *loop;
static struct sockaddr_un addr;
static int cur;
static int tab_x[NTABS + 1];
static guint redraw_id;
int ui_capture;

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xtalia: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

void ui_rgb(cairo_t *cr, unsigned c)
{
	cairo_set_source_rgb(cr, (c >> 16 & 0xff) / 255.0,
			     (c >> 8 & 0xff) / 255.0, (c & 0xff) / 255.0);
}

void ui_rect(cairo_t *cr, int x, int y, int w, int h, unsigned col)
{
	ui_rgb(cr, col);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
}

int ui_follow(int *scroll, int i, int n, int vis)
{
	if (vis < 1)
		vis = 1;
	if (i >= 0 && i < n) {
		if (i < *scroll)
			*scroll = i;
		if (i >= *scroll + vis)
			*scroll = i - vis + 1;
	}
	if (*scroll > n - vis)
		*scroll = n > vis ? n - vis : 0;
	return vis;
}

int ui_text(cairo_t *cr, PangoLayout *l, int x, int y, int w, unsigned col, const char *s)
{
	/* Anchor on the primary font's baseline: a fallback font with other
	 * metrics would otherwise move the line down. */
	static int ref_size = -1, ref;
	const PangoFontDescription *fd = pango_layout_get_font_description(l);
	if (!fd)
		fd = pango_context_get_font_description(pango_layout_get_context(l));
	int size = pango_font_description_get_size(fd);
	if (size != ref_size) {
		pango_layout_set_width(l, -1);
		pango_layout_set_text(l, "M", -1);
		ref = pango_layout_get_baseline(l) / PANGO_SCALE;
		ref_size = size;
	}
	int pw, ph;
	pango_layout_set_width(l, w > 0 ? w * PANGO_SCALE : -1);
	pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	pango_layout_set_text(l, s, -1);
	pango_layout_get_pixel_size(l, &pw, &ph);
	ui_rgb(cr, col);
	cairo_move_to(cr, x, y + ref - pango_layout_get_baseline(l) / PANGO_SCALE);
	pango_cairo_show_layout(cr, l);
	return pw;
}

static int tab_index(const char *name)
{
	for (int i = 0; i < NTABS; i++)
		if (!strcmp(tabs[i]->name, name))
			return i;
	return -1;
}

/* An open instance owns the socket. Returns 1 if one took our message. */
static int send_to_running(const char *msg)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir)
		die("XDG_RUNTIME_DIR not set");
	addr.sun_family = AF_UNIX;
	if (snprintf(addr.sun_path, sizeof addr.sun_path, "%s/xtalia.sock", dir) >=
	    (int)sizeof addr.sun_path)
		die("socket path too long");

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		die("socket: %s", strerror(errno));
	int ok = connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0 &&
		 write(fd, msg, strlen(msg)) >= 0;
	close(fd);
	return ok;
}

static int listen_sock(void)
{
	unlink(addr.sun_path); /* stale socket from a crashed instance */
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 ||
	    listen(fd, 4) < 0)
		die("listen %s: %s", addr.sun_path, strerror(errno));
	return fd;
}

/* Only the tab on screen is set up before the first draw; init_rest does
 * the others one per idle pass, so the window fills in without waiting on
 * mpd, D-Bus and the rest. */
static int inited[NTABS];

static void ensure_init(int i)
{
	if (inited[i])
		return;
	inited[i] = 1;
	if (tabs[i]->init)
		tabs[i]->init();
}

static gboolean init_rest(gpointer u)
{
	(void)u;
	for (int i = 0; i < NTABS; i++)
		if (!inited[i]) {
			ensure_init(i);
			return G_SOURCE_CONTINUE;
		}
	return G_SOURCE_REMOVE;
}

static void draw(void)
{
	ensure_init(cur);
	cairo_t *cr = cairo_create(surf);
	cairo_push_group(cr);

	ui_rgb(cr, COL_IRIS);
	cairo_paint(cr);
	ui_rect(cr, BORDER, BORDER, WIN_W - 2 * BORDER, WIN_H - 2 * BORDER, COL_BG1);
	ui_rect(cr, BORDER, BORDER, WIN_W - 2 * BORDER, TAB_H, COL_BG2);

	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_cairo_context_set_font_options(pango_layout_get_context(l), fontopts);
	pango_layout_context_changed(l);
	pango_layout_set_font_description(l, tab_font);

	int x = BORDER;
	for (int i = 0; i < NTABS; i++) {
		int w = (int)strlen(tabs[i]->name) * (TAB_FONT_PX / 2) + 2 * TAB_PAD;
		tab_x[i] = x;
		if (i == cur)
			ui_rect(cr, x, BORDER, w, TAB_H, COL_IRIS);
		ui_text(cr, l, x + TAB_PAD, BORDER + (TAB_H - TAB_FONT_PX) / 2, 0,
			i == cur ? COL_BG0 : COL_FG1, tabs[i]->name);
		x += w;
	}
	tab_x[NTABS] = x;
	pango_layout_set_font_description(l, font);

	int bx = BORDER + PAD, by = BORDER + TAB_H + PAD;
	int bw = WIN_W - 2 * (BORDER + PAD), bh = WIN_H - by - BORDER - PAD;
	tabs[cur]->draw(cr, l, bx, by, bw, bh);

	g_object_unref(l);
	cairo_pop_group_to_source(cr);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_flush(surf);
	XFlush(dpy);
}

static gboolean redraw_idle(gpointer u)
{
	(void)u;
	redraw_id = 0;
	draw();
	return G_SOURCE_REMOVE;
}

void redraw(void)
{
	if (!redraw_id)
		redraw_id = g_idle_add(redraw_idle, NULL);
}

void ui_show(const struct tab *t)
{
	for (int i = 0; i < NTABS; i++)
		if (tabs[i] == t)
			cur = i;
	redraw();
}

const struct tab *ui_current(void)
{
	return tabs[cur];
}

void ui_close(void)
{
	XUngrabKeyboard(dpy, CurrentTime);
	XUnmapWindow(dpy, win);
	XSync(dpy, False);
	g_main_loop_quit(loop);
}

void status_set(struct status *st, unsigned col, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(st->msg, sizeof st->msg, fmt, ap);
	va_end(ap);
	st->col = col;
	redraw();
}

static void on_key(XKeyEvent *e)
{
	static int pending_g;
	KeySym ks = XLookupKeysym(e, (e->state & ShiftMask) ? 1 : 0);
	if (IsModifierKey(ks))
		return;
	char text[8];
	int n = XLookupString(e, text, sizeof text - 1, NULL, NULL);
	text[n > 0 ? n : 0] = '\0';
	if (ui_capture) {
		ensure_init(cur);
		tabs[cur]->key(ks, e->state, text);
		return;
	}
	int g = pending_g;
	pending_g = 0;

	if (ks == XK_Escape || ks == XK_q)
		g_main_loop_quit(loop);
	else if (ks == XK_Tab || ks == XK_L)
		cur = (cur + 1) % NTABS;
	else if (ks == XK_ISO_Left_Tab || ks == XK_H)
		cur = (cur + NTABS - 1) % NTABS;
	else if (ks >= XK_1 && ks <= XK_9 && (int)(ks - XK_1) < NTABS)
		cur = ks - XK_1;
	else if (ks == XK_0 && NTABS >= 10) /* 0 is the tenth tab */
		cur = 9;
	else if (ks == XK_g && !g)
		pending_g = 1;
	else if (tabs[cur]->key) {
		/* tabs see gg and G as Home and End */
		ensure_init(cur);
		tabs[cur]->key(ks == XK_g ? XK_Home : ks == XK_G ? XK_End : ks, e->state, text);
		return;
	}
	redraw();
}

static void on_click(XButtonEvent *e)
{
	if (e->y >= BORDER + TAB_H) {
		ensure_init(cur);
		if (tabs[cur]->click)
			tabs[cur]->click(e->x, e->y, e->button);
		return;
	}
	if (e->button != Button1 || ui_capture) /* a prompt keeps its tab */
		return;
	for (int i = 0; i < NTABS; i++)
		if (e->x >= tab_x[i] && e->x < tab_x[i + 1]) {
			cur = i;
			redraw();
		}
}

static gboolean on_x(gint fd, GIOCondition c, gpointer u)
{
	(void)fd, (void)c, (void)u;
	while (XPending(dpy)) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		if (ev.type == Expose && ev.xexpose.count == 0)
			redraw();
		else if (ev.type == KeyPress)
			on_key(&ev.xkey);
		else if (ev.type == ButtonPress)
			on_click(&ev.xbutton);
	}
	return G_SOURCE_CONTINUE;
}

/* Message is a tab name: switch to it, or close if it is already shown. */
static gboolean on_client(gint lfd, GIOCondition c, gpointer u)
{
	(void)c, (void)u;
	char buf[64];
	int fd = accept(lfd, NULL, NULL);
	if (fd < 0)
		return G_SOURCE_CONTINUE;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	buf[n > 0 ? n : 0] = '\0';

	int i = buf[0] ? tab_index(buf) : cur;
	if (i == cur)
		g_main_loop_quit(loop);
	else if (i >= 0 && !ui_capture) {
		cur = i;
		redraw();
	}
	return G_SOURCE_CONTINUE;
}

/* ponytail: places on the monitor under the pointer; oxwm exposes no focused-monitor hint. */
void ui_place(Display *d, int w, int h, int *x, int *y)
{
	Window r, c;
	int px, py, wx, wy, n;
	unsigned m;
	int mx = 0, my = 0;
	int mw = DisplayWidth(d, DefaultScreen(d));
	int mh = DisplayHeight(d, DefaultScreen(d));

	XQueryPointer(d, DefaultRootWindow(d), &r, &c, &px, &py, &wx, &wy, &m);
	XineramaScreenInfo *s = XineramaQueryScreens(d, &n);
	for (int i = 0; s && i < n; i++)
		if (px >= s[i].x_org && px < s[i].x_org + s[i].width &&
		    py >= s[i].y_org && py < s[i].y_org + s[i].height) {
			mx = s[i].x_org;
			my = s[i].y_org;
			mw = s[i].width;
			mh = s[i].height;
		}
	XFree(s);
	*x = mx + (mw - w) / 2;
	*y = my + (mh - h) / 2;
}

/* The WM may still hold the grab from the keybind that spawned us. */
int ui_grab_input(Display *d, Window w, Cursor pointer)
{
	struct timespec ts = {0, 1000000};
	int kb = 0, ptr = pointer == None;
	for (int i = 0; i < 1000 && !(kb && ptr); i++) {
		if (!kb)
			kb = XGrabKeyboard(d, w, True, GrabModeAsync, GrabModeAsync,
					   CurrentTime) == GrabSuccess;
		if (!ptr)
			ptr = XGrabPointer(d, w, False,
					   ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
					   GrabModeAsync, GrabModeAsync, None, pointer,
					   CurrentTime) == GrabSuccess;
		if (!(kb && ptr))
			nanosleep(&ts, NULL);
	}
	return kb && ptr;
}

/* Fallback fonts are not installed system-wide; Pango falls back to them
 * through FONT_FAMILY. Added as a directory so fontconfig caches the scan in
 * ~/.cache/fontconfig instead of reading both files on every start.
 * The CJK font's 12px design is asked for at 16 or 32 px, so scale it back to a
 * whole multiple of 12 or it smears. */
static void load_fonts(void)
{
	FcConfigAppFontAddDir(NULL, (const FcChar8 *)FALLBACK_DIR);
	FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), (const FcChar8 *)
		"<fontconfig><match target=\"font\">"
		"<test name=\"family\"><string>" CJK_FAMILY "</string></test>"
		"<edit name=\"matrix\" mode=\"assign\"><times><name>matrix</name>"
		"<matrix><double>0.75</double><double>0</double>"
		"<double>0</double><double>0.75</double></matrix></times></edit>"
		"</match></fontconfig>", FcFalse);
	font = pango_font_description_from_string(FONT_FAMILY);
	pango_font_description_set_absolute_size(font, FONT_PX * PANGO_SCALE);
	tab_font = pango_font_description_from_string(FONT_FAMILY);
	pango_font_description_set_absolute_size(tab_font, TAB_FONT_PX * PANGO_SCALE);
	/* bitmap font: no smoothing, whole-pixel advances */
	fontopts = cairo_font_options_create();
	cairo_font_options_set_antialias(fontopts, CAIRO_ANTIALIAS_NONE);
	cairo_font_options_set_hint_metrics(fontopts, CAIRO_HINT_METRICS_ON);
}

int main(int argc, char **argv)
{
	const char *arg = argc > 1 ? argv[1] : "";
	int grab = !strcmp(arg, "grab"), launch = !strcmp(arg, "launch");
	if (argc == 2 && (grab || launch)) {
		if (!(dpy = XOpenDisplay(NULL)))
			die("cannot open display");
		load_fonts();
		return grab ? grab_main(dpy, tab_font, fontopts) : launch_main(dpy, font, fontopts);
	}
	if (argc > 2 || (arg[0] && tab_index(arg) < 0)) {
		fputs("usage: xtalia [tab | grab | launch]\ntabs:", stderr);
		for (int i = 0; i < NTABS; i++)
			fprintf(stderr, " %s", tabs[i]->name);
		fputc('\n', stderr);
		return 1;
	}
	if (send_to_running(arg))
		return 0;
	cur = arg[0] ? tab_index(arg) : 0;
	int lfd = listen_sock();

	if (!(dpy = XOpenDisplay(NULL)))
		die("cannot open display");
	int x, y;
	ui_place(dpy, WIN_W, WIN_H, &x, &y);
	XSetWindowAttributes wa = {
		.override_redirect = True,
		.event_mask = ExposureMask | KeyPressMask | ButtonPressMask,
	};
	win = XCreateWindow(dpy, DefaultRootWindow(dpy), x, y, WIN_W, WIN_H, 0,
			    CopyFromParent, InputOutput, CopyFromParent,
			    CWOverrideRedirect | CWEventMask, &wa);
	XClassHint ch = {"xtalia", "xtalia"};
	XSetClassHint(dpy, win, &ch);
	XMapRaised(dpy, win);
	if (!ui_grab_input(dpy, DefaultRootWindow(dpy), None))
		die("cannot grab keyboard");

	surf = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, DefaultScreen(dpy)),
					 WIN_W, WIN_H);
	load_fonts();

	loop = g_main_loop_new(NULL, FALSE);
	ensure_init(cur);
	g_unix_fd_add(ConnectionNumber(dpy), G_IO_IN, on_x, NULL);
	g_unix_fd_add(lfd, G_IO_IN, on_client, NULL);
	on_x(0, 0, NULL); /* events queued during setup round trips */
	/* below redraw's default idle priority: the first frame goes out first */
	g_idle_add_full(G_PRIORITY_LOW, init_rest, NULL, NULL);
	g_main_loop_run(loop);

	close(lfd);
	unlink(addr.sun_path);
	cairo_font_options_destroy(fontopts);
	pango_font_description_free(font);
	pango_font_description_free(tab_font);
	cairo_surface_destroy(surf);
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return 0;
}
