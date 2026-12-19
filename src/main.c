#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xinerama.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <pango/pangocairo.h>

#define WIN_W 760
#define WIN_H 480
#define MARGIN_X 12 /* oxwm outer gap */
#define MARGIN_Y 30 /* clears the oxwm bar, same as dunst's offset */
#define BORDER 3    /* dunst frame_width, oxwm border width */
#define PAD 8
#define TAB_H (FONT_PX + PAD)

static const char *tabs[] = {
	"audio", "network", "bluetooth", "calendar",
	"notifications", "power", "monitor", "system",
};
#define NTABS (int)(sizeof tabs / sizeof *tabs)

static Display *dpy;
static Window win;
static cairo_surface_t *surf;
static PangoFontDescription *font;
static cairo_font_options_t *fontopts;
static struct sockaddr_un addr;
static int cur;
static int tab_x[NTABS + 1];
static int running = 1;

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

static void rgb(cairo_t *cr, unsigned c)
{
	cairo_set_source_rgb(cr, (c >> 16 & 0xff) / 255.0,
			     (c >> 8 & 0xff) / 255.0, (c & 0xff) / 255.0);
}

static int tab_index(const char *name)
{
	for (int i = 0; i < NTABS; i++)
		if (!strcmp(tabs[i], name))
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

static void draw(void)
{
	cairo_t *cr = cairo_create(surf);
	cairo_push_group(cr);

	rgb(cr, COL_IRIS);
	cairo_paint(cr);
	rgb(cr, COL_BG1);
	cairo_rectangle(cr, BORDER, BORDER, WIN_W - 2 * BORDER, WIN_H - 2 * BORDER);
	cairo_fill(cr);
	rgb(cr, COL_BG2);
	cairo_rectangle(cr, BORDER, BORDER, WIN_W - 2 * BORDER, TAB_H);
	cairo_fill(cr);

	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_cairo_context_set_font_options(pango_layout_get_context(l), fontopts);
	pango_layout_context_changed(l);
	pango_layout_set_font_description(l, font);

	int x = BORDER;
	for (int i = 0; i < NTABS; i++) {
		int w, h;
		pango_layout_set_text(l, tabs[i], -1);
		pango_layout_get_pixel_size(l, &w, &h);
		tab_x[i] = x;
		if (i == cur) {
			rgb(cr, COL_IRIS);
			cairo_rectangle(cr, x, BORDER, w + 2 * PAD, TAB_H);
			cairo_fill(cr);
		}
		rgb(cr, i == cur ? COL_BG0 : COL_FG1);
		cairo_move_to(cr, x + PAD, BORDER + (TAB_H - h) / 2);
		pango_cairo_show_layout(cr, l);
		x += w + 2 * PAD;
	}
	tab_x[NTABS] = x;

	pango_layout_set_text(l, "not implemented", -1);
	rgb(cr, COL_FG2);
	cairo_move_to(cr, BORDER + PAD, BORDER + TAB_H + PAD);
	pango_cairo_show_layout(cr, l);

	g_object_unref(l);
	cairo_pop_group_to_source(cr);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_flush(surf);
	XFlush(dpy);
}

/* Message is a tab name: switch to it, or close if it is already shown. */
static void on_client(int lfd)
{
	char buf[64];
	int fd = accept(lfd, NULL, NULL);
	if (fd < 0)
		return;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	buf[n > 0 ? n : 0] = '\0';

	int i = buf[0] ? tab_index(buf) : cur;
	if (i == cur)
		running = 0;
	else if (i >= 0) {
		cur = i;
		draw();
	}
}

static void on_key(XKeyEvent *e)
{
	KeySym ks = XLookupKeysym(e, 0);
	if (ks == XK_Escape)
		running = 0;
	else if (ks == XK_Tab || ks == XK_ISO_Left_Tab)
		cur = (cur + ((e->state & ShiftMask) ? NTABS - 1 : 1)) % NTABS;
	else if (ks >= XK_1 && ks < XK_1 + NTABS)
		cur = ks - XK_1;
	else
		return;
	if (running)
		draw();
}

static void on_click(XButtonEvent *e)
{
	if (e->button != Button1 || e->y < BORDER || e->y >= BORDER + TAB_H)
		return;
	for (int i = 0; i < NTABS; i++)
		if (e->x >= tab_x[i] && e->x < tab_x[i + 1]) {
			cur = i;
			draw();
		}
}

/* ponytail: places on the monitor under the pointer; oxwm exposes no focused-monitor hint. */
static void place(int *x, int *y)
{
	Window r, c;
	int px, py, wx, wy, n;
	unsigned m;
	int mx = 0, my = 0;
	int mw = DisplayWidth(dpy, DefaultScreen(dpy));

	XQueryPointer(dpy, DefaultRootWindow(dpy), &r, &c, &px, &py, &wx, &wy, &m);
	XineramaScreenInfo *s = XineramaQueryScreens(dpy, &n);
	for (int i = 0; s && i < n; i++)
		if (px >= s[i].x_org && px < s[i].x_org + s[i].width &&
		    py >= s[i].y_org && py < s[i].y_org + s[i].height) {
			mx = s[i].x_org;
			my = s[i].y_org;
			mw = s[i].width;
		}
	XFree(s);
	*x = mx + mw - WIN_W - MARGIN_X;
	*y = my + MARGIN_Y;
}

/* The WM may still hold the grab from the keybind that spawned us. */
static void grab_keyboard(void)
{
	struct timespec ts = {0, 1000000};
	for (int i = 0; i < 1000; i++) {
		if (XGrabKeyboard(dpy, DefaultRootWindow(dpy), True, GrabModeAsync,
				  GrabModeAsync, CurrentTime) == GrabSuccess)
			return;
		nanosleep(&ts, NULL);
	}
	die("cannot grab keyboard");
}

int main(int argc, char **argv)
{
	const char *arg = argc > 1 ? argv[1] : "";
	if (argc > 2 || (arg[0] && tab_index(arg) < 0)) {
		fputs("usage: xtalia [tab]\ntabs:", stderr);
		for (int i = 0; i < NTABS; i++)
			fprintf(stderr, " %s", tabs[i]);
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
	place(&x, &y);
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
	grab_keyboard();

	surf = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, DefaultScreen(dpy)),
					 WIN_W, WIN_H);
	font = pango_font_description_from_string(FONT_FAMILY);
	pango_font_description_set_absolute_size(font, FONT_PX * PANGO_SCALE);
	/* bitmap font: no smoothing, whole-pixel advances */
	fontopts = cairo_font_options_create();
	cairo_font_options_set_antialias(fontopts, CAIRO_ANTIALIAS_NONE);
	cairo_font_options_set_hint_metrics(fontopts, CAIRO_HINT_METRICS_ON);

	while (running) {
		while (running && XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (ev.type == Expose && ev.xexpose.count == 0)
				draw();
			else if (ev.type == KeyPress)
				on_key(&ev.xkey);
			else if (ev.type == ButtonPress)
				on_click(&ev.xbutton);
		}
		if (!running)
			break;
		struct pollfd fds[2] = {
			{ConnectionNumber(dpy), POLLIN, 0},
			{lfd, POLLIN, 0},
		};
		if (poll(fds, 2, -1) < 0 && errno != EINTR)
			die("poll: %s", strerror(errno));
		if (fds[1].revents & POLLIN)
			on_client(lfd);
	}

	close(lfd);
	unlink(addr.sun_path);
	cairo_font_options_destroy(fontopts);
	pango_font_description_free(font);
	cairo_surface_destroy(surf);
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return 0;
}
