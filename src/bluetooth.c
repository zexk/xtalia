#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glob.h>

#include <X11/keysym.h>

#include "bus.h"

#define BLUEZ "org.bluez"
#define ADAPTER1 BLUEZ ".Adapter1"
#define DEVICE1 BLUEZ ".Device1"
#define AGENT_PATH "/moe/zexk/xtalia/agent"
#define MAXD 64

struct dev {
	char path[128];
	char name[128];
	int paired, connected, trusted;
	int rssi;    /* 0 when unknown */
	int battery; /* -1 when unknown */
};

static GDBusConnection *bus;
static char adapter[128];
static int powered, discovering;
static struct dev devs[MAXD];
static int ndevs;
static struct status st = {"", COL_FG2};
static int sel, scroll, pending_d;
static int row_y[1 + MAXD];
static guint refresh_id;

/* A BlueZ agent request waiting on the user. */
enum ask { ASK_NONE, ASK_YESNO, ASK_PIN, ASK_PASSKEY };
static enum ask ask;
static GDBusMethodInvocation *ask_inv;
static char ask_text[192];
static char entry[17];
static int entry_len;

static int by_rank(const void *a, const void *b)
{
	const struct dev *x = a, *y = b;
	if (x->connected != y->connected)
		return y->connected - x->connected;
	if (x->paired != y->paired)
		return y->paired - x->paired;
	if (x->paired)
		return strcmp(x->name, y->name);
	return y->rssi - x->rssi;
}

/*
 * HID drivers (hid-playstation, hid-nintendo, ...) report battery through
 * power_supply with the MAC in the name, not through BlueZ Battery1.
 * ponytail: read on BlueZ signals only, so it can lag while the tab sits open.
 */
static int hid_battery(const char *addr)
{
	char *mac = g_ascii_strdown(addr, -1);
	char *pat = g_strdup_printf("/sys/class/power_supply/*%s*/capacity", mac);
	int pct = -1;
	glob_t g;
	if (glob(pat, 0, NULL, &g) == 0) {
		FILE *f = fopen(g.gl_pathv[0], "r");
		if (f && fscanf(f, "%d", &pct) != 1)
			pct = -1;
		if (f)
			fclose(f);
		globfree(&g);
	}
	g_free(pat);
	g_free(mac);
	return pct;
}

static void read_device(const char *path, GVariant *ifaces)
{
	GVariant *d = g_variant_lookup_value(ifaces, DEVICE1, G_VARIANT_TYPE_VARDICT);
	if (!d)
		return;
	const char *alias = NULL, *a = NULL;
	gboolean paired = FALSE, connected = FALSE, trusted = FALSE;
	gint16 rssi = 0;
	g_variant_lookup(d, "Adapter", "&o", &a);
	int named = g_variant_lookup(d, "Name", "&s", &alias);
	g_variant_lookup(d, "Alias", "&s", &alias);
	g_variant_lookup(d, "Paired", "b", &paired);
	g_variant_lookup(d, "Connected", "b", &connected);
	g_variant_lookup(d, "Trusted", "b", &trusted);
	g_variant_lookup(d, "RSSI", "n", &rssi);

	/* unnamed nearby devices are mostly BLE beacons */
	if (ndevs < MAXD && a && !strcmp(a, adapter) && (paired || named)) {
		struct dev *v = &devs[ndevs++];
		g_strlcpy(v->path, path, sizeof v->path);
		g_strlcpy(v->name, alias ? alias : path, sizeof v->name);
		v->paired = paired;
		v->connected = connected;
		v->trusted = trusted;
		v->rssi = rssi;
		v->battery = -1;
		GVariant *b = g_variant_lookup_value(ifaces, BLUEZ ".Battery1", G_VARIANT_TYPE_VARDICT);
		guchar pct;
		if (b && g_variant_lookup(b, "Percentage", "y", &pct))
			v->battery = pct;
		if (b)
			g_variant_unref(b);
		const char *addr;
		if (v->battery < 0 && connected && g_variant_lookup(d, "Address", "&s", &addr))
			v->battery = hid_battery(addr);
	}
	g_variant_unref(d);
}

static void refresh(void)
{
	char keep[128] = "";
	if (sel >= 1 && sel <= ndevs)
		g_strlcpy(keep, devs[sel - 1].path, sizeof keep);

	GVariant *r = bus_call(bus, BLUEZ, "/", "org.freedesktop.DBus.ObjectManager",
			       "GetManagedObjects", NULL, "(a{oa{sa{sv}}})");
	ndevs = 0;
	adapter[0] = '\0';
	if (!r) {
		status_set(&st, COL_ERROR, "bluetoothd is not running");
		return;
	}
	GVariant *objs = g_variant_get_child_value(r, 0);
	GVariantIter it;
	const char *path;
	GVariant *ifaces;

	/* adapter first, devices are filtered by it */
	g_variant_iter_init(&it, objs);
	while (!adapter[0] && g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
		GVariant *a = g_variant_lookup_value(ifaces, ADAPTER1, G_VARIANT_TYPE_VARDICT);
		if (a) {
			gboolean p = FALSE, d = FALSE;
			g_variant_lookup(a, "Powered", "b", &p);
			g_variant_lookup(a, "Discovering", "b", &d);
			powered = p;
			discovering = d;
			g_strlcpy(adapter, path, sizeof adapter);
			g_variant_unref(a);
		}
		g_variant_unref(ifaces);
	}
	g_variant_iter_init(&it, objs);
	while (adapter[0] && g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
		read_device(path, ifaces);
		g_variant_unref(ifaces);
	}
	g_variant_unref(objs);
	g_variant_unref(r);

	qsort(devs, ndevs, sizeof *devs, by_rank);
	for (int i = 0; keep[0] && i < ndevs; i++)
		if (!strcmp(devs[i].path, keep))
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
		refresh_id = g_timeout_add(250, refresh_cb, NULL);
}

static const char *dev_name(const char *path)
{
	for (int i = 0; i < ndevs; i++)
		if (!strcmp(devs[i].path, path))
			return devs[i].name;
	return path;
}

/* ── agent ─────────────────────────────────────────────────────────────── */

static const char agent_xml[] =
	"<node><interface name='org.bluez.Agent1'>"
	"<method name='Release'/>"
	"<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
	"<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
	"<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/>"
	"<arg type='q' direction='in'/></method>"
	"<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
	"<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
	"<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='Cancel'/>"
	"</interface></node>";

static void ask_end(void)
{
	ask = ASK_NONE;
	ask_inv = NULL;
	memset(entry, 0, sizeof entry);
	entry_len = 0;
	ui_capture = 0;
	redraw();
}

static void ask_reject(void)
{
	if (ask_inv)
		g_dbus_method_invocation_return_dbus_error(ask_inv, "org.bluez.Error.Rejected", "rejected");
	ask_end();
}

static void ask_start(enum ask kind, GDBusMethodInvocation *inv, const char *fmt, ...)
	G_GNUC_PRINTF(3, 4);
static void ask_start(enum ask kind, GDBusMethodInvocation *inv, const char *fmt, ...)
{
	if (ask_inv) /* one at a time; a newer request replaces the old */
		ask_reject();
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(ask_text, sizeof ask_text, fmt, ap);
	va_end(ap);
	ask = kind;
	ask_inv = inv;
	ui_capture = 1;
	ui_show(&bluetooth_tab);
}

static void agent_call(GDBusConnection *c, const gchar *sender, const gchar *path,
		       const gchar *iface, const gchar *method, GVariant *params,
		       GDBusMethodInvocation *inv, gpointer u)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)u;
	const char *dev = NULL;
	guint32 key = 0;

	if (!strcmp(method, "Release") || !strcmp(method, "Cancel")) {
		if (ask_inv)
			ask_reject();
		g_dbus_method_invocation_return_value(inv, NULL);
	} else if (!strcmp(method, "RequestConfirmation")) {
		g_variant_get(params, "(&ou)", &dev, &key);
		ask_start(ASK_YESNO, inv, "pair %s with passkey %06u?  y/n", dev_name(dev), key);
	} else if (!strcmp(method, "RequestAuthorization")) {
		g_variant_get(params, "(&o)", &dev);
		ask_start(ASK_YESNO, inv, "allow %s to pair?  y/n", dev_name(dev));
	} else if (!strcmp(method, "AuthorizeService")) {
		const char *uuid;
		g_variant_get(params, "(&o&s)", &dev, &uuid);
		ask_start(ASK_YESNO, inv, "allow %s to use service %.8s?  y/n", dev_name(dev), uuid);
	} else if (!strcmp(method, "RequestPinCode")) {
		g_variant_get(params, "(&o)", &dev);
		ask_start(ASK_PIN, inv, "PIN for %s: ", dev_name(dev));
	} else if (!strcmp(method, "RequestPasskey")) {
		g_variant_get(params, "(&o)", &dev);
		ask_start(ASK_PASSKEY, inv, "passkey for %s: ", dev_name(dev));
	} else if (!strcmp(method, "DisplayPinCode")) {
		const char *pin;
		g_variant_get(params, "(&o&s)", &dev, &pin);
		status_set(&st, COL_IRIS, "type %s on %s", pin, dev_name(dev));
		g_dbus_method_invocation_return_value(inv, NULL);
	} else if (!strcmp(method, "DisplayPasskey")) {
		guint16 typed;
		g_variant_get(params, "(&ouq)", &dev, &key, &typed);
		status_set(&st, COL_IRIS, "type %06u on %s", key, dev_name(dev));
		g_dbus_method_invocation_return_value(inv, NULL);
	} else {
		g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.Rejected", "unknown");
	}
}

static void ask_key(KeySym ks, const char *text)
{
	if (ks == XK_Escape || (ask == ASK_YESNO && ks == XK_n)) {
		ask_reject();
		return;
	}
	if (ask == ASK_YESNO) {
		if (ks == XK_y || ks == XK_Return) {
			g_dbus_method_invocation_return_value(ask_inv, NULL);
			ask_end();
		}
		return;
	}
	if (ks == XK_Return && entry_len) {
		if (ask == ASK_PIN)
			g_dbus_method_invocation_return_value(ask_inv, g_variant_new("(s)", entry));
		else
			g_dbus_method_invocation_return_value(ask_inv,
				g_variant_new("(u)", (guint32)strtoul(entry, NULL, 10)));
		ask_end();
		return;
	}
	if (ks == XK_BackSpace && entry_len)
		entry[--entry_len] = '\0';
	else if (text[0] && !text[1] && entry_len + 1 < (int)sizeof entry &&
		 (ask == ASK_PIN ? text[0] > ' ' : (text[0] >= '0' && text[0] <= '9' && entry_len < 6)))
		entry[entry_len++] = text[0];
	redraw();
}

static void register_agent(void)
{
	static const GDBusInterfaceVTable vt = {agent_call, NULL, NULL, {0}};
	GError *e = NULL;
	GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(agent_xml, NULL);
	g_dbus_connection_register_object(bus, AGENT_PATH, info->interfaces[0], &vt, NULL, NULL, &e);
	g_dbus_node_info_unref(info);
	if (e) {
		status_set(&st, COL_ERROR, "agent: %s", e->message);
		g_error_free(e);
		return;
	}
	/* BlueZ drops the agent when we exit; blueman's takes over again. */
	GVariant *r = bus_call(bus, BLUEZ, "/org/bluez", BLUEZ ".AgentManager1", "RegisterAgent",
			       g_variant_new("(os)", AGENT_PATH, "KeyboardDisplay"), NULL);
	if (r) {
		g_variant_unref(r);
		r = bus_call(bus, BLUEZ, "/org/bluez", BLUEZ ".AgentManager1", "RequestDefaultAgent",
			     g_variant_new("(o)", AGENT_PATH), NULL);
	}
	if (r)
		g_variant_unref(r);
}

/* ── actions ───────────────────────────────────────────────────────────── */

static void connected_ok(const char *path)
{
	status_set(&st, COL_FG2, "connected %s", dev_name(path));
}

static void dev_connect(const char *path)
{
	bus_call_async(bus, BLUEZ, path, DEVICE1, "Connect", NULL, 30000, &st, connected_ok);
	status_set(&st, COL_FG2, "connecting %s", dev_name(path));
}

static void paired_ok(const char *path)
{
	bus_set(bus, BLUEZ, path, DEVICE1, "Trusted", g_variant_new_boolean(TRUE), &st);
	dev_connect(path);
}

static void activate(void)
{
	if (sel == 0) {
		bus_set(bus, BLUEZ, adapter, ADAPTER1, "Powered", g_variant_new_boolean(!powered), &st);
		return;
	}
	struct dev *v = &devs[sel - 1];
	if (v->connected) {
		bus_call_async(bus, BLUEZ, v->path, DEVICE1, "Disconnect", NULL, 10000, &st, NULL);
		status_set(&st, COL_FG2, "disconnecting %s", v->name);
	} else if (v->paired) {
		dev_connect(v->path);
	} else {
		bus_call_async(bus, BLUEZ, v->path, DEVICE1, "Pair", NULL, 60000, &st, paired_ok);
		status_set(&st, COL_FG2, "pairing %s", v->name);
	}
}

static void toggle_scan(void)
{
	if (!powered)
		return;
	bus_call_async(bus, BLUEZ, adapter, ADAPTER1, discovering ? "StopDiscovery" : "StartDiscovery",
		       NULL, 5000, &st, NULL);
}

static void forget(void)
{
	if (sel < 1 || sel > ndevs || !devs[sel - 1].paired)
		return;
	bus_call_async(bus, BLUEZ, adapter, ADAPTER1, "RemoveDevice",
		       g_variant_new("(o)", devs[sel - 1].path), 5000, &st, NULL);
	status_set(&st, COL_FG2, "forgot %s", devs[sel - 1].name);
}

/* ── tab ───────────────────────────────────────────────────────────────── */

static void bluetooth_init(void)
{
	GError *e = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
	if (!bus) {
		status_set(&st, COL_ERROR, "system bus: %s", e->message);
		g_error_free(e);
		return;
	}
	g_dbus_connection_signal_subscribe(bus, BLUEZ, NULL, NULL, NULL, NULL,
					   G_DBUS_SIGNAL_FLAGS_NONE, sig_cb, NULL, NULL);
	refresh();
	register_agent();
}

static void bluetooth_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	for (int i = 0; i <= ndevs; i++)
		row_y[i] = -1;
	if (sel > ndevs)
		sel = ndevs;
	if (!bus || !adapter[0]) {
		ui_text(cr, l, x, y + 2, w, COL_ERROR, st.msg[0] ? st.msg : "no bluetooth adapter");
		return;
	}

	int lab = 11 * CHAR_W;
	row_y[0] = y;
	if (sel == 0)
		ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
	ui_text(cr, l, x, y + 2, 0, COL_FG2, "bluetooth");
	ui_text(cr, l, x + lab, y + 2, 0, powered ? COL_IRIS : COL_FG3, powered ? "on" : "off");
	if (discovering)
		ui_text(cr, l, x + lab + 4 * CHAR_W, y + 2, 0, COL_FG2, "scanning");
	y += LINE + LINE / 2;

	int vis = (bottom - y - LINE - LINE / 2) / LINE;
	if (vis < 1)
		vis = 1;
	int di = sel - 1;
	if (di >= 0 && di < ndevs) {
		if (di < scroll)
			scroll = di;
		if (di >= scroll + vis)
			scroll = di - vis + 1;
	}
	if (scroll > ndevs - vis)
		scroll = ndevs > vis ? ndevs - vis : 0;

	ui_text(cr, l, x, y + 2, 0, COL_FG2, "devices");
	y += LINE;
	if (!ndevs)
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, 0, COL_FG3, powered ? "none" : "bluetooth is off");

	int bat_x = x + w - 4 * CHAR_W, state_x = bat_x - PAD - 9 * CHAR_W;
	for (int i = scroll; i < ndevs && i < scroll + vis; i++) {
		struct dev *v = &devs[i];
		row_y[1 + i] = y;
		if (sel == 1 + i)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		if (v->connected)
			ui_text(cr, l, x, y + 2, 0, COL_IRIS, "*");
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, state_x - x - 2 * CHAR_W - PAD,
			v->connected ? COL_FG0 : v->paired ? COL_FG1 : COL_FG2, v->name);
		ui_text(cr, l, state_x, y + 2, 0, COL_FG2,
			v->connected ? "connected" : v->paired ? "paired" : "");
		if (v->battery >= 0) {
			char buf[16];
			snprintf(buf, sizeof buf, "%3d%%", v->battery);
			ui_text(cr, l, bat_x, y + 2, 0, v->battery <= 15 ? COL_WARN : COL_FG0, buf);
		}
		y += LINE;
	}

	if (ask) {
		char buf[256];
		snprintf(buf, sizeof buf, "%s%s%s", ask_text, entry, ask == ASK_YESNO ? "" : "_");
		ui_text(cr, l, x, bottom + 2, w, COL_IRIS, buf);
	} else if (st.msg[0]) {
		ui_text(cr, l, x, bottom + 2, w, st.col, st.msg);
	}
}

static void bluetooth_key(KeySym ks, unsigned state, const char *text)
{
	(void)state;
	if (ask) {
		ask_key(ks, text);
		return;
	}
	int d = pending_d;
	pending_d = 0;
	switch (ks) {
	case XK_j: case XK_Down: if (sel < ndevs) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = ndevs; break;
	case XK_Return: case XK_space: activate(); return;
	case XK_r: toggle_scan(); return;
	case XK_d: if (d) forget(); else pending_d = 1; return;
	default: return;
	}
	redraw();
}

static void bluetooth_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1 || ask)
		return;
	for (int r = 0; r <= ndevs; r++)
		if (row_y[r] >= 0 && y >= row_y[r] && y < row_y[r] + LINE) {
			sel = r;
			redraw();
			return;
		}
}

const struct tab bluetooth_tab = {"bluetooth", bluetooth_init, bluetooth_draw, bluetooth_key,
				  bluetooth_click};
