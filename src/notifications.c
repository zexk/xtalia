#include <stdio.h>
#include <string.h>

#include <X11/keysym.h>

#include "bus.h"

#define DUNST "org.freedesktop.Notifications"
#define DUNST_PATH "/org/freedesktop/Notifications"
#define CMD DUNST_PATH, "org.dunstproject.cmd0"
#define MAXN 64

struct note {
	guint32 id;
	gint64 stamp; /* dunst's monotonic microseconds */
	int critical;
	char app[32];
	char summary[128];
	char body[256];
};

static GDBusConnection *bus;
static struct note notes[MAXN];
static int nnotes, paused;
static struct status st = {"", COL_FG2};
static int sel, scroll, pending_d;
static int row_y[1 + MAXN];
static guint refresh_id;

/* history text can span lines; the list shows one */
static void flatten(char *dst, size_t n, const char *s)
{
	g_strlcpy(dst, s ? s : "", n);
	for (char *p = dst; *p; p++)
		if (*p == '\n' || *p == '\t')
			*p = ' ';
}

static void refresh(void)
{
	guint32 keep = sel >= 1 && sel <= nnotes ? notes[sel - 1].id : 0;
	nnotes = 0;
	GVariant *p = bus_call(bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Get",
			       g_variant_new("(ss)", "org.dunstproject.cmd0", "paused"), "(v)");
	if (!p) {
		status_set(&st, COL_ERROR, "dunst is not running");
		return;
	}
	GVariant *v = g_variant_get_child_value(p, 0), *b = g_variant_get_variant(v);
	paused = g_variant_get_boolean(b);
	g_variant_unref(b);
	g_variant_unref(v);
	g_variant_unref(p);

	GVariant *r = bus_call(bus, DUNST, CMD, "NotificationListHistory", NULL, "(aa{sv})");
	if (!r)
		return;
	GVariant *list = g_variant_get_child_value(r, 0);
	GVariantIter it;
	GVariant *d;
	g_variant_iter_init(&it, list);
	while (nnotes < MAXN && g_variant_iter_next(&it, "@a{sv}", &d)) {
		struct note *n = &notes[nnotes++];
		const char *s = NULL;
		gint32 id = 0;
		g_variant_lookup(d, "id", "i", &id);
		n->id = (guint32)id;
		n->stamp = 0;
		g_variant_lookup(d, "timestamp", "x", &n->stamp);
		n->critical = g_variant_lookup(d, "urgency", "&s", &s) && !strcmp(s, "CRITICAL");
		s = NULL;
		g_variant_lookup(d, "appname", "&s", &s);
		flatten(n->app, sizeof n->app, s);
		s = NULL;
		g_variant_lookup(d, "summary", "&s", &s);
		flatten(n->summary, sizeof n->summary, s);
		s = NULL;
		g_variant_lookup(d, "body", "&s", &s);
		flatten(n->body, sizeof n->body, s);
		g_variant_unref(d);
	}
	g_variant_unref(list);
	g_variant_unref(r);

	for (int i = 0; keep && i < nnotes; i++)
		if (notes[i].id == keep)
			sel = 1 + i;
}

static gboolean refresh_cb(gpointer u)
{
	(void)u;
	refresh_id = 0;
	refresh();
	redraw();
	return G_SOURCE_REMOVE;
}

static void sig_cb(GDBusConnection *c, const gchar *sender, const gchar *path,
		   const gchar *iface, const gchar *sig, GVariant *params, gpointer u)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)sig, (void)params, (void)u;
	if (!refresh_id)
		refresh_id = g_timeout_add(100, refresh_cb, NULL);
}

static void notifications_init(void)
{
	GError *e = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
	if (!bus) {
		status_set(&st, COL_ERROR, "session bus: %s", e->message);
		g_error_free(e);
		return;
	}
	/* NotificationClosed means a toast moved into history */
	g_dbus_connection_signal_subscribe(bus, DUNST, NULL, NULL, DUNST_PATH, NULL,
					   G_DBUS_SIGNAL_FLAGS_NONE, sig_cb, NULL, NULL);
	refresh();
}

static void age(char *buf, size_t n, gint64 stamp)
{
	gint64 s = (g_get_monotonic_time() - stamp) / G_USEC_PER_SEC;
	if (s < 60)
		snprintf(buf, n, "now");
	else if (s < 3600)
		snprintf(buf, n, "%dm", (int)(s / 60));
	else if (s < 86400)
		snprintf(buf, n, "%dh", (int)(s / 3600));
	else
		snprintf(buf, n, "%dd", (int)(s / 86400));
}

static void notifications_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	for (int i = 0; i <= nnotes; i++)
		row_y[i] = -1;
	if (sel > nnotes)
		sel = nnotes;
	if (!bus) {
		ui_text(cr, l, x, y + 2 * PX, w, COL_ERROR, st.msg);
		return;
	}

	int lab = 16 * CHAR_W;
	row_y[0] = y;
	if (sel == 0)
		ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
	ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, "do not disturb");
	ui_text(cr, l, x + lab, y + 2 * PX, 0, paused ? COL_IRIS : COL_FG3, paused ? "on" : "off");
	y += LINE + LINE / 2;

	int vis = (bottom - y - LINE - LINE / 2) / LINE;
	vis = ui_follow(&scroll, sel - 1, nnotes, vis);
	ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, "history");
	y += LINE;
	if (!nnotes)
		ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, 0, COL_FG3, "empty");

	int app_x = x + 5 * CHAR_W, sum_x = app_x + 11 * CHAR_W;
	for (int i = scroll; i < nnotes && i < scroll + vis; i++) {
		struct note *n = &notes[i];
		char buf[16];
		row_y[1 + i] = y;
		if (sel == 1 + i)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		age(buf, sizeof buf, n->stamp);
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG3, buf);
		ui_text(cr, l, app_x, y + 2 * PX, 10 * CHAR_W, COL_FG2, n->app);
		int sw = ui_text(cr, l, sum_x, y + 2 * PX, x + w - sum_x, n->critical ? COL_ERROR : COL_FG0,
				 n->summary);
		int bx = sum_x + sw + 2 * CHAR_W;
		if (n->body[0] && bx < x + w - 4 * CHAR_W)
			ui_text(cr, l, bx, y + 2 * PX, x + w - bx, COL_FG2, n->body);
		y += LINE;
	}

	if (st.msg[0])
		ui_text(cr, l, x, bottom + 2 * PX, w, st.col, st.msg);
}

static void notifications_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	int d = pending_d;
	pending_d = 0;
	struct note *n = sel >= 1 && sel <= nnotes ? &notes[sel - 1] : NULL;
	switch (ks) {
	case XK_j: case XK_Down: if (sel < nnotes) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = nnotes; break;
	case XK_Return: case XK_space:
		if (sel == 0)
			bus_set(bus, DUNST, DUNST_PATH, "org.dunstproject.cmd0", "paused",
				g_variant_new_boolean(!paused), &st);
		else if (n) /* shown again as a toast, actions and all */
			bus_call_async(bus, DUNST, CMD, "NotificationPopHistory",
				       g_variant_new("(u)", n->id), 2000, &st, NULL);
		return;
	case XK_d:
		if (!d)
			pending_d = 1;
		else if (n)
			bus_call_async(bus, DUNST, CMD, "NotificationRemoveFromHistory",
				       g_variant_new("(u)", n->id), 2000, &st, NULL);
		return;
	case XK_D:
		bus_call_async(bus, DUNST, CMD, "NotificationClearHistory", NULL, 2000, &st, NULL);
		return;
	default: return;
	}
	redraw();
}

static void notifications_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1)
		return;
	for (int r = 0; r <= nnotes; r++)
		if (row_y[r] >= 0 && y >= row_y[r] && y < row_y[r] + LINE) {
			sel = r;
			redraw();
			return;
		}
}

const struct tab notifications_tab = {"notifications", notifications_init, notifications_draw,
				      notifications_key, notifications_click};
