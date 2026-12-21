/* xtalia launch: type to pick a desktop app or a command on PATH and run it. */
#define _GNU_SOURCE /* DT_DIR */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <gio/gdesktopappinfo.h>

#include "xtalia.h"

#define ROWS 10
#define WIN_W (480 * PX)
#define HEAD_H (LINE + PAD)
#define WIN_H (2 * BORDER + HEAD_H + ROWS * LINE + PAD)

struct entry {
	char *name;
	const char *detail;    /* dim text on the right, may be NULL */
	GDesktopAppInfo *app;  /* NULL for a command */
	int rank, span, start; /* set by filter(), lower is better */
};

static Display *dpy;
static Window win;
static cairo_surface_t *surf;
static PangoFontDescription *font;
static cairo_font_options_t *fontopts;

static GPtrArray *entries;   /* struct entry, everything launchable */
static GHashTable *commands; /* names on PATH */
static GPtrArray *rows;      /* struct entry, the ones that match, best first */
static struct entry typed = {.detail = "run"}; /* the line as typed */
static GString *query;
static int sel, scroll;

static void add(char *name, const char *detail, GDesktopAppInfo *app)
{
	struct entry *e = g_new0(struct entry, 1);
	e->name = name;
	e->detail = detail;
	e->app = app;
	g_ptr_array_add(entries, e);
}

static void load(void)
{
	GList *apps = g_app_info_get_all();
	for (GList *i = apps; i; i = i->next) {
		GAppInfo *a = i->data;
		if (!g_app_info_should_show(a) || !g_app_info_get_commandline(a))
			continue;
		const char *d = g_app_info_get_description(a);
		add(g_strdup(g_app_info_get_display_name(a)), d ? d : "app",
		    G_DESKTOP_APP_INFO(g_object_ref(a)));
	}
	g_list_free_full(apps, g_object_unref);

	const char *path = getenv("PATH");
	char **dirs = g_strsplit(path ? path : "", ":", -1);
	for (char **dir = dirs; *dir; dir++) {
		DIR *d = **dir ? opendir(*dir) : NULL;
		struct dirent *f;
		while (d && (f = readdir(d))) {
			if (f->d_name[0] == '.' || f->d_type == DT_DIR ||
			    g_hash_table_contains(commands, f->d_name) ||
			    faccessat(dirfd(d), f->d_name, X_OK, 0))
				continue;
			char *name = g_strdup(f->d_name);
			g_hash_table_add(commands, name);
			add(name, NULL, NULL);
		}
		if (d)
			closedir(d);
	}
	g_strfreev(dirs);
}

/* Matches n in order from the start of h. Returns the end of the match or NULL. */
static const char *match_end(const char *h, const char *n)
{
	for (; *n; h++) {
		if (!*h)
			return NULL;
		if (tolower((unsigned char)*h) == tolower((unsigned char)*n))
			n++;
	}
	return h;
}

/* Start of the tightest match, the earliest one on ties. NULL if none. */
static const char *match(const char *h, const char *n, int *span)
{
	const char *best = NULL, *end;
	for (; *h; h++) {
		if (tolower((unsigned char)*h) != tolower((unsigned char)*n))
			continue;
		if (!(end = match_end(h, n)))
			break;
		if (!best || end - h < *span) {
			best = h;
			*span = (int)(end - h);
		}
	}
	return best;
}

static int by_rank(const void *a, const void *b)
{
	const struct entry *x = *(struct entry *const *)a, *y = *(struct entry *const *)b;
	if (x->rank != y->rank)
		return x->rank - y->rank;
	if (x->span != y->span)
		return x->span - y->span;
	if (x->start != y->start)
		return x->start - y->start;
	if (!x->app != !y->app) /* apps before commands */
		return x->app ? -1 : 1;
	size_t lx = strlen(x->name), ly = strlen(y->name);
	if (query->len && lx != ly)
		return lx < ly ? -1 : 1;
	return strcasecmp(x->name, y->name);
}

/* "htop -d 5" or "~/bin/x" is meant as written, whatever else it matches. */
static int is_command_line(const char *q)
{
	size_t n = strcspn(q, " ");
	char *word = g_strndup(q, n);
	int yes = strchr(word, '/') || (q[n] && g_hash_table_contains(commands, word));
	g_free(word);
	return yes;
}

static void filter(void)
{
	char *q = g_strstrip(g_strdup(query->str));
	char **words = g_strsplit(q, " ", -1);

	g_ptr_array_set_size(rows, 0);
	for (guint i = 0; i < entries->len; i++) {
		struct entry *e = entries->pdata[i];
		int ok = 1;
		e->span = e->start = 0;
		for (char **w = words; ok && *w; w++) {
			int span = 0;
			const char *m = **w ? match(e->name, *w, &span) : e->name;
			ok = m != NULL;
			if (ok) {
				e->span += span;
				e->start += (int)(m - e->name);
			}
		}
		if (!ok)
			continue;
		e->rank = !strcasecmp(e->name, q) ? 0 : !strncasecmp(e->name, q, strlen(q)) ? 1 : 2;
		g_ptr_array_add(rows, e);
	}
	g_ptr_array_sort(rows, by_rank);
	g_strfreev(words);

	g_free(typed.name);
	typed.name = q;
	if (*q && (!rows->len || is_command_line(query->str)))
		g_ptr_array_insert(rows, 0, &typed);
	sel = scroll = 0;
}

/* Colors the matched characters of a row. */
static PangoAttrList *highlight(const char *name)
{
	PangoAttrList *al = pango_attr_list_new();
	char **words = g_strsplit(query->str, " ", -1);
	for (char **w = words; *w; w++) {
		int span;
		const char *n = *w, *m = *n ? match(name, n, &span) : NULL;
		for (; m && *n; m++) {
			if (tolower((unsigned char)*m) != tolower((unsigned char)*n))
				continue;
			PangoAttribute *a = pango_attr_foreground_new((COL_IRIS >> 16 & 0xff) * 257,
								      (COL_IRIS >> 8 & 0xff) * 257,
								      (COL_IRIS & 0xff) * 257);
			a->start_index = (guint)(m - name);
			a->end_index = a->start_index + 1;
			pango_attr_list_insert(al, a);
			n++;
		}
	}
	g_strfreev(words);
	return al;
}

static void draw(void)
{
	cairo_t *cr = cairo_create(surf);
	cairo_push_group(cr);
	ui_rect(cr, 0, 0, WIN_W, WIN_H, COL_IRIS);
	ui_rect(cr, BORDER, BORDER, WIN_W - 2 * BORDER, WIN_H - 2 * BORDER, COL_BG1);
	ui_rect(cr, BORDER, BORDER, WIN_W - 2 * BORDER, HEAD_H, COL_BG2);

	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_cairo_context_set_font_options(pango_layout_get_context(l), fontopts);
	pango_layout_context_changed(l);
	pango_layout_set_font_description(l, font);

	char count[32];
	int n = (int)rows->len, x = BORDER + PAD, w = WIN_W - 2 * x;
	int cw = snprintf(count, sizeof count, "%d/%d", n ? sel + 1 : 0, n) * CHAR_W;
	int ty = BORDER + PAD / 2 + 2 * PX;
	ui_text(cr, l, x + w - cw, ty, 0, COL_FG3, count);
	/* a long line keeps its end, where the cursor is, in view */
	int room = (w - cw) / CHAR_W - 2;
	glong len = g_utf8_strlen(query->str, -1);
	const char *q = g_utf8_offset_to_pointer(query->str, len > room ? len - room : 0);
	int tw = *q ? ui_text(cr, l, x, ty, 0, COL_FG0, q) : 0;
	ui_rect(cr, x + tw, ty, 2 * PX, FONT_PX, COL_IRIS);

	int y = BORDER + HEAD_H + PAD / 2, vis = ui_follow(&scroll, sel, n, ROWS);
	for (int i = scroll; i < n && i < scroll + vis; i++, y += LINE) {
		const struct entry *e = rows->pdata[i];
		int nw = e->detail ? w / 2 - CHAR_W : w;
		if (i == sel) {
			ui_rect(cr, BORDER, y, WIN_W - 2 * BORDER, LINE, COL_IRIS);
		} else if (e != &typed) {
			PangoAttrList *al = highlight(e->name);
			pango_layout_set_attributes(l, al);
			pango_attr_list_unref(al);
		}
		ui_text(cr, l, x, y + 2 * PX, nw, i == sel ? COL_BG0 : COL_FG1, e->name);
		pango_layout_set_attributes(l, NULL);
		if (e->detail)
			ui_text(cr, l, x + w / 2, y + 2 * PX, w / 2, i == sel ? COL_BG0 : COL_FG3,
				e->detail);
	}

	g_object_unref(l);
	cairo_pop_group_to_source(cr);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_flush(surf);
	XFlush(dpy);
}

static void new_session(gpointer u)
{
	(void)u;
	setsid();
}

/* Exec line without its field codes (%U and such), which stand for files. */
static char *exec_line(GDesktopAppInfo *app)
{
	GString *s = g_string_new(NULL);
	for (const char *c = g_app_info_get_commandline(G_APP_INFO(app)); *c; c++) {
		if (*c != '%')
			g_string_append_c(s, *c);
		else if (!*++c)
			break;
		else if (*c == '%')
			g_string_append_c(s, '%');
	}
	return g_string_free(s, FALSE);
}

static int run(const struct entry *e, int in_term)
{
	GError *err = NULL;
	char *line = NULL, *dir = NULL;
	if (e->app) {
		in_term |= g_desktop_app_info_get_boolean(e->app, "Terminal");
		if (!in_term) {
			g_app_info_launch(G_APP_INFO(e->app), NULL, NULL, &err);
			/* a D-Bus activated app is only a queued message so far */
			GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
			if (bus)
				g_dbus_connection_flush_sync(bus, NULL, NULL);
			goto out;
		}
		/* GLib only knows a fixed list of terminals, so start ours */
		line = exec_line(e->app);
		dir = g_desktop_app_info_get_string(e->app, "Path");
	}
	char *argv[] = {TERMINAL, "-e", "/bin/sh", "-c", line ? line : e->name, NULL};
	g_spawn_async(dir && *dir ? dir : NULL, in_term ? argv : argv + 2, NULL, G_SPAWN_SEARCH_PATH,
		      new_session, NULL, NULL, &err);
out:
	g_free(line);
	g_free(dir);
	if (err)
		fprintf(stderr, "xtalia: %s: %s\n", e->name, err->message);
	return err != NULL;
}

static void erase_word(void)
{
	while (query->len && query->str[query->len - 1] == ' ')
		g_string_truncate(query, query->len - 1);
	while (query->len && query->str[query->len - 1] != ' ')
		g_string_truncate(query, query->len - 1);
}

/* Returns 1 to run the selection, 2 to run it in a terminal, -1 to quit. */
static int on_key(XKeyEvent *e)
{
	char buf[8];
	KeySym ks;
	int n = XLookupString(e, buf, sizeof buf, &ks, NULL);
	int last = (int)rows->len - 1;

	if (e->state & (ControlMask | Mod1Mask)) {
		switch (XLookupKeysym(e, 0)) {
		case XK_j: case XK_n: ks = XK_Down; break;
		case XK_k: case XK_p: ks = XK_Up; break;
		case XK_h: ks = XK_BackSpace; break;
		case XK_c: ks = XK_Escape; break;
		case XK_u: g_string_truncate(query, 0); filter(); return 0;
		case XK_w: erase_word(); filter(); return 0;
		default: n = 0;
		}
	}
	switch (ks) {
	case XK_Escape: return -1;
	case XK_Return: case XK_KP_Enter:
		return last < 0 ? 0 : e->state & ShiftMask ? 2 : 1;
	case XK_Down: sel = sel < last ? sel + 1 : 0; return 0;
	case XK_Up: sel = sel > 0 ? sel - 1 : last > 0 ? last : 0; return 0;
	case XK_Next: sel = sel + ROWS < last ? sel + ROWS : last > 0 ? last : 0; return 0;
	case XK_Prior: sel = sel > ROWS ? sel - ROWS : 0; return 0;
	case XK_Home: sel = 0; return 0;
	case XK_End: sel = last > 0 ? last : 0; return 0;
	case XK_Tab:
		if (last < 0)
			return 0;
		g_string_assign(query, ((struct entry *)rows->pdata[sel])->name);
		break;
	case XK_BackSpace:
		if (!query->len)
			return 0;
		g_string_truncate(query, (gsize)(g_utf8_prev_char(query->str + query->len) - query->str));
		break;
	default:
		if (n != 1 || iscntrl((unsigned char)buf[0]))
			return 0;
		g_string_append_unichar(query, (unsigned char)buf[0]); /* Latin-1 */
	}
	filter();
	return 0;
}

int launch_main(Display *d, PangoFontDescription *f, cairo_font_options_t *fo)
{
	dpy = d;
	font = f;
	fontopts = fo;
	entries = g_ptr_array_new();
	rows = g_ptr_array_new();
	commands = g_hash_table_new(g_str_hash, g_str_equal);
	query = g_string_new(NULL);

	int x, y;
	ui_place(dpy, WIN_W, WIN_H, &x, &y);
	XSetWindowAttributes wa = {
		.override_redirect = True,
		.event_mask = ExposureMask | KeyPressMask | ButtonPressMask,
	};
	win = XCreateWindow(dpy, DefaultRootWindow(dpy), x, y, WIN_W, WIN_H, 0, CopyFromParent,
			    InputOutput, CopyFromParent, CWOverrideRedirect | CWEventMask, &wa);
	XClassHint ch = {"xtalia-launch", "xtalia"};
	XSetClassHint(dpy, win, &ch);
	XMapRaised(dpy, win);
	if (!ui_grab_input(dpy, DefaultRootWindow(dpy), None)) {
		fputs("xtalia: cannot grab keyboard\n", stderr);
		return 1;
	}
	surf = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, DefaultScreen(dpy)), WIN_W,
					 WIN_H);
	/* show up first; keys typed while the list loads wait in the queue */
	draw();
	load();
	filter();
	draw();

	int act = 0;
	while (!act) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		if (ev.type == KeyPress) {
			act = on_key(&ev.xkey);
		} else if (ev.type == ButtonPress && ev.xbutton.window == win) {
			int i = scroll + (ev.xbutton.y - BORDER - HEAD_H - PAD / 2) / LINE;
			if (ev.xbutton.button == Button4 && sel > 0)
				sel--;
			else if (ev.xbutton.button == Button5 && sel + 1 < (int)rows->len)
				sel++;
			else if (ev.xbutton.button == Button1 && i < (int)rows->len &&
				 i < scroll + ROWS && ev.xbutton.y >= BORDER + HEAD_H + PAD / 2) {
				sel = i;
				act = 1;
			}
		}
		if (!act && !XPending(dpy))
			draw();
	}
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	XSync(dpy, False);
	return act > 0 ? run(rows->pdata[sel], act == 2) : 0;
}
