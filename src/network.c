#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/keysym.h>
#include <gio/gio.h>

#include "xtalia.h"

#define NM "org.freedesktop.NetworkManager"
#define NM_PATH "/org/freedesktop/NetworkManager"
#define SETTINGS_PATH NM_PATH "/Settings"
#define PROPS "org.freedesktop.DBus.Properties"
#define MAXN 64
#define MAXV 16
#define BAR_W 80

/* NM80211ApFlags and NM80211ApSecurityFlags */
#define AP_PRIVACY 0x1
#define SEC_PSK 0x100
#define SEC_8021X 0x200
#define SEC_SAE 0x400

struct net {
	char ssid[64];
	char ap[128];   /* strongest access point for this SSID */
	char conn[128]; /* saved connection, empty if none */
	int strength;
	unsigned sec;
	int privacy;
	int active;
};

struct vpn {
	char name[128];
	char conn[128];
	char active[128]; /* active connection, empty when down */
};

static GDBusConnection *bus;
static char dev[128];
static int wifi_on, dev_state;
static char cur_ssid[64], ip[64];
static struct net nets[MAXN];
static int nnets;
static struct vpn vpns[MAXV];
static int nvpns;
static char status[160];
static unsigned status_col = COL_FG2;
static int sel, scroll, pending_d;
static int row_y[1 + MAXN + MAXV];
static guint refresh_id;

/* password prompt for a network with no saved connection */
static struct net prompt_net;
static char pw[128];
static int pwlen;

static void set_status(unsigned col, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void set_status(unsigned col, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(status, sizeof status, fmt, ap);
	va_end(ap);
	status_col = col;
	redraw();
}

static GVariant *call(const char *path, const char *iface, const char *method,
		      GVariant *args, const char *rtype)
{
	GError *e = NULL;
	GVariant *r = g_dbus_connection_call_sync(bus, NM, path, iface, method, args,
						  rtype ? G_VARIANT_TYPE(rtype) : NULL,
						  G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &e);
	if (e)
		g_error_free(e);
	return r;
}

static GVariant *getall(const char *path, const char *iface)
{
	GVariant *r = call(path, PROPS, "GetAll", g_variant_new("(s)", iface), "(a{sv})");
	if (!r)
		return NULL;
	GVariant *d = g_variant_get_child_value(r, 0);
	g_variant_unref(r);
	return d;
}

static void copy_ssid(char *dst, size_t n, GVariant *ay)
{
	gsize len = 0;
	const char *b = ay ? g_variant_get_fixed_array(ay, &len, 1) : NULL;
	dst[0] = '\0';
	if (!len)
		return;
	gchar *s = g_utf8_make_valid(b, len);
	snprintf(dst, n, "%s", s);
	g_free(s);
}

static void done_cb(GObject *src, GAsyncResult *res, gpointer u)
{
	(void)u;
	GError *e = NULL;
	GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
	if (r)
		g_variant_unref(r);
	if (e) {
		g_dbus_error_strip_remote_error(e);
		set_status(COL_ERROR, "%s", e->message);
		g_error_free(e);
	}
}

static void call_async(const char *path, const char *iface, const char *method, GVariant *args)
{
	g_dbus_connection_call(bus, NM, path, iface, method, args, NULL,
			       G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 30000, NULL,
			       done_cb, NULL);
}

static void find_device(void)
{
	GVariant *r = call(NM_PATH, NM, "GetDevices", NULL, "(ao)");
	if (!r)
		return;
	GVariantIter *it;
	const char *p;
	g_variant_get(r, "(ao)", &it);
	while (!dev[0] && g_variant_iter_next(it, "&o", &p)) {
		GVariant *d = getall(p, NM ".Device");
		guint32 type;
		if (d && g_variant_lookup(d, "DeviceType", "u", &type) && type == 2)
			snprintf(dev, sizeof dev, "%s", p);
		if (d)
			g_variant_unref(d);
	}
	g_variant_iter_free(it);
	g_variant_unref(r);
}

static int by_rank(const void *a, const void *b)
{
	const struct net *x = a, *y = b;
	if (x->active != y->active)
		return y->active - x->active;
	return y->strength - x->strength;
}

static void read_ip(const char *cfg)
{
	ip[0] = '\0';
	if (!strcmp(cfg, "/"))
		return;
	GVariant *d = getall(cfg, NM ".IP4Config");
	GVariant *addrs = d ? g_variant_lookup_value(d, "AddressData", G_VARIANT_TYPE("aa{sv}")) : NULL;
	if (addrs && g_variant_n_children(addrs)) {
		GVariant *a = g_variant_get_child_value(addrs, 0);
		const char *s;
		guint32 prefix;
		if (g_variant_lookup(a, "address", "&s", &s) && g_variant_lookup(a, "prefix", "u", &prefix))
			snprintf(ip, sizeof ip, "%s/%u", s, prefix);
		g_variant_unref(a);
	}
	if (addrs)
		g_variant_unref(addrs);
	if (d)
		g_variant_unref(d);
}

/* Active connection path for a saved connection, or NULL. */
static GVariant *actives;

static const char *active_for(const char *conn)
{
	GVariantIter it;
	const char *p;
	g_variant_iter_init(&it, actives);
	while (g_variant_iter_next(&it, "&o", &p)) {
		GVariant *d = getall(p, NM ".Connection.Active");
		const char *c;
		int hit = d && g_variant_lookup(d, "Connection", "&o", &c) && !strcmp(c, conn);
		if (d)
			g_variant_unref(d);
		if (hit)
			return p;
	}
	return NULL;
}

static void read_saved(void)
{
	nvpns = 0;
	GVariant *r = call(SETTINGS_PATH, NM ".Settings", "ListConnections", NULL, "(ao)");
	if (!r)
		return;
	GVariantIter *it;
	const char *p;
	g_variant_get(r, "(ao)", &it);
	while (g_variant_iter_next(it, "&o", &p)) {
		GVariant *s = call(p, NM ".Settings.Connection", "GetSettings", NULL, "(a{sa{sv}})");
		if (!s)
			continue;
		GVariant *all = g_variant_get_child_value(s, 0);
		GVariant *c = g_variant_lookup_value(all, "connection", G_VARIANT_TYPE_VARDICT);
		const char *type = "", *id = "";
		if (c) {
			g_variant_lookup(c, "type", "&s", &type);
			g_variant_lookup(c, "id", "&s", &id);
		}
		if (!strcmp(type, "802-11-wireless")) {
			GVariant *w = g_variant_lookup_value(all, "802-11-wireless", G_VARIANT_TYPE_VARDICT);
			GVariant *ay = w ? g_variant_lookup_value(w, "ssid", G_VARIANT_TYPE_BYTESTRING) : NULL;
			char ssid[64];
			copy_ssid(ssid, sizeof ssid, ay);
			for (int i = 0; i < nnets; i++)
				if (!strcmp(nets[i].ssid, ssid))
					snprintf(nets[i].conn, sizeof nets[i].conn, "%s", p);
			if (ay)
				g_variant_unref(ay);
			if (w)
				g_variant_unref(w);
		} else if ((!strcmp(type, "vpn") || !strcmp(type, "wireguard")) && nvpns < MAXV) {
			struct vpn *v = &vpns[nvpns++];
			const char *a = active_for(p);
			snprintf(v->name, sizeof v->name, "%s", id);
			snprintf(v->conn, sizeof v->conn, "%s", p);
			snprintf(v->active, sizeof v->active, "%s", a ? a : "");
		}
		if (c)
			g_variant_unref(c);
		g_variant_unref(all);
		g_variant_unref(s);
	}
	g_variant_iter_free(it);
	g_variant_unref(r);
}

static void read_aps(const char *active_ap)
{
	nnets = 0;
	GVariant *w = getall(dev, NM ".Device.Wireless");
	GVariant *aps = w ? g_variant_lookup_value(w, "AccessPoints", G_VARIANT_TYPE("ao")) : NULL;
	GVariantIter it;
	const char *p;
	if (aps)
		g_variant_iter_init(&it, aps);
	while (aps && g_variant_iter_next(&it, "&o", &p)) {
		GVariant *d = getall(p, NM ".AccessPoint");
		if (!d)
			continue;
		GVariant *ay = g_variant_lookup_value(d, "Ssid", G_VARIANT_TYPE_BYTESTRING);
		char ssid[64];
		copy_ssid(ssid, sizeof ssid, ay);
		guchar strength = 0;
		guint32 flags = 0, wpa = 0, rsn = 0;
		g_variant_lookup(d, "Strength", "y", &strength);
		g_variant_lookup(d, "Flags", "u", &flags);
		g_variant_lookup(d, "WpaFlags", "u", &wpa);
		g_variant_lookup(d, "RsnFlags", "u", &rsn);
		if (ay)
			g_variant_unref(ay);
		g_variant_unref(d);
		if (!ssid[0]) /* hidden network */
			continue;

		struct net *n = NULL;
		for (int i = 0; i < nnets && !n; i++)
			if (!strcmp(nets[i].ssid, ssid))
				n = &nets[i];
		int is_active = !strcmp(p, active_ap);
		if (n && strength <= n->strength && !is_active)
			continue;
		if (!n) {
			if (nnets == MAXN)
				continue;
			n = &nets[nnets++];
			memset(n, 0, sizeof *n);
			snprintf(n->ssid, sizeof n->ssid, "%s", ssid);
		}
		snprintf(n->ap, sizeof n->ap, "%s", p);
		if (strength > n->strength)
			n->strength = strength;
		n->sec = wpa | rsn;
		n->privacy = flags & AP_PRIVACY;
		n->active |= is_active;
	}
	if (aps)
		g_variant_unref(aps);
	if (w)
		g_variant_unref(w);
}

/* ponytail: synchronous D-Bus reads, fine for a few dozen APs; go async if it ever stalls the UI. */
static void refresh(void)
{
	if (!dev[0])
		find_device();
	GVariant *d = getall(NM_PATH, NM);
	if (!d) {
		set_status(COL_ERROR, "NetworkManager is not running");
		return;
	}
	gboolean b = FALSE;
	g_variant_lookup(d, "WirelessEnabled", "b", &b);
	wifi_on = b;
	actives = g_variant_lookup_value(d, "ActiveConnections", G_VARIANT_TYPE("ao"));
	g_variant_unref(d);

	/* the list re-sorts and resizes, so keep the selection on the same item */
	char keep_net[64] = "", keep_vpn[128] = "";
	if (sel >= 1 && sel <= nnets)
		snprintf(keep_net, sizeof keep_net, "%s", nets[sel - 1].ssid);
	else if (sel > nnets && sel - 1 - nnets < nvpns)
		snprintf(keep_vpn, sizeof keep_vpn, "%s", vpns[sel - 1 - nnets].conn);

	const char *active_ap = "/";
	char ap_buf[128] = "/", cfg[128] = "/";
	dev_state = 0;
	cur_ssid[0] = '\0';
	if (dev[0]) {
		GVariant *dd = getall(dev, NM ".Device");
		GVariant *w = getall(dev, NM ".Device.Wireless");
		const char *s;
		guint32 st = 0;
		if (dd && g_variant_lookup(dd, "State", "u", &st))
			dev_state = st;
		if (dd && g_variant_lookup(dd, "Ip4Config", "&o", &s))
			snprintf(cfg, sizeof cfg, "%s", s);
		if (w && g_variant_lookup(w, "ActiveAccessPoint", "&o", &s))
			snprintf(ap_buf, sizeof ap_buf, "%s", s);
		active_ap = ap_buf;
		if (dd)
			g_variant_unref(dd);
		if (w)
			g_variant_unref(w);
		read_aps(active_ap);
	}
	read_ip(dev_state == 100 ? cfg : "/");
	read_saved();
	if (actives)
		g_variant_unref(actives);
	actives = NULL;

	qsort(nets, nnets, sizeof *nets, by_rank);
	if (nnets && nets[0].active)
		snprintf(cur_ssid, sizeof cur_ssid, "%s", nets[0].ssid);

	for (int i = 0; keep_net[0] && i < nnets; i++)
		if (!strcmp(nets[i].ssid, keep_net))
			sel = 1 + i;
	for (int i = 0; keep_vpn[0] && i < nvpns; i++)
		if (!strcmp(vpns[i].conn, keep_vpn))
			sel = 1 + nnets + i;
}

static gboolean refresh_cb(gpointer u)
{
	(void)u;
	refresh_id = 0;
	refresh();
	redraw();
	return G_SOURCE_REMOVE;
}

/* NM signals come in bursts during scans; coalesce them. */
static void sig_cb(GDBusConnection *c, const gchar *sender, const gchar *path,
		   const gchar *iface, const gchar *sig, GVariant *params, gpointer u)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)sig, (void)params, (void)u;
	if (!refresh_id)
		refresh_id = g_timeout_add(250, refresh_cb, NULL);
}

static void rescan(void)
{
	if (!dev[0])
		return;
	call_async(dev, NM ".Device.Wireless", "RequestScan", g_variant_new("(a{sv})", NULL));
	set_status(COL_FG2, "scanning");
}

static void network_init(void)
{
	GError *e = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
	if (!bus) {
		set_status(COL_ERROR, "system bus: %s", e->message);
		g_error_free(e);
		return;
	}
	g_dbus_connection_signal_subscribe(bus, NM, NULL, NULL, NULL, NULL,
					   G_DBUS_SIGNAL_FLAGS_NONE, sig_cb, NULL, NULL);
	refresh();
	rescan();
	status[0] = '\0';
}

static const char *sec_name(const struct net *n)
{
	if (n->sec & SEC_8021X)
		return "8021x";
	if (n->sec & SEC_SAE)
		return "wpa3";
	if (n->sec)
		return "wpa";
	return n->privacy ? "wep" : "open";
}

static const char *state_name(int s)
{
	if (s == 100)
		return "connected";
	if (s >= 40 && s < 100)
		return "connecting";
	if (s == 20)
		return "unavailable";
	return "disconnected";
}

static int nrows(void)
{
	return 1 + nnets + nvpns;
}

static void connect_net(const struct net *n)
{
	if (n->active) {
		call_async(dev, NM ".Device", "Disconnect", NULL);
		set_status(COL_FG2, "disconnecting");
		return;
	}
	if (n->conn[0]) {
		call_async(NM_PATH, NM, "ActivateConnection", g_variant_new("(ooo)", n->conn, dev, n->ap));
		set_status(COL_FG2, "connecting to %s", n->ssid);
		return;
	}
	if (n->sec & SEC_8021X) {
		set_status(COL_WARN, "enterprise wifi is not supported yet");
		return;
	}
	if (n->sec || n->privacy) {
		if (!(n->sec & (SEC_PSK | SEC_SAE))) {
			set_status(COL_WARN, "unsupported security");
			return;
		}
		prompt_net = *n;
		pwlen = 0;
		pw[0] = '\0';
		ui_capture = 1;
		status[0] = '\0';
		redraw();
		return;
	}
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sa{sv}}"));
	call_async(NM_PATH, NM, "AddAndActivateConnection", g_variant_new("(a{sa{sv}}oo)", &b, dev, n->ap));
	set_status(COL_FG2, "connecting to %s", n->ssid);
}

/* ponytail: no secret agent, so a wrong password stays saved; dd forgets it. */
static void submit_password(void)
{
	GVariantBuilder sec, b;
	g_variant_builder_init(&sec, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&sec, "{sv}", "key-mgmt",
			      g_variant_new_string(prompt_net.sec & SEC_SAE ? "sae" : "wpa-psk"));
	g_variant_builder_add(&sec, "{sv}", "psk", g_variant_new_string(pw));
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sa{sv}}"));
	g_variant_builder_add(&b, "{sa{sv}}", "802-11-wireless-security", &sec);
	call_async(NM_PATH, NM, "AddAndActivateConnection",
		   g_variant_new("(a{sa{sv}}oo)", &b, dev, prompt_net.ap));
	memset(pw, 0, sizeof pw);
	pwlen = 0;
	ui_capture = 0;
	set_status(COL_FG2, "connecting to %s", prompt_net.ssid);
}

static void activate(void)
{
	status_col = COL_FG2;
	if (sel == 0) {
		call_async(NM_PATH, PROPS, "Set",
			   g_variant_new("(ssv)", NM, "WirelessEnabled", g_variant_new_boolean(!wifi_on)));
	} else if (sel <= nnets) {
		connect_net(&nets[sel - 1]);
	} else {
		struct vpn *v = &vpns[sel - 1 - nnets];
		if (v->active[0])
			call_async(NM_PATH, NM, "DeactivateConnection", g_variant_new("(o)", v->active));
		else
			call_async(NM_PATH, NM, "ActivateConnection", g_variant_new("(ooo)", v->conn, "/", "/"));
	}
}

static void forget(void)
{
	if (sel < 1 || sel > nnets || !nets[sel - 1].conn[0])
		return;
	call_async(nets[sel - 1].conn, NM ".Settings.Connection", "Delete", NULL);
	set_status(COL_FG2, "forgot %s", nets[sel - 1].ssid);
}

static void network_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	for (int i = 0; i < nrows(); i++)
		row_y[i] = -1;
	if (sel >= nrows())
		sel = nrows() - 1;
	if (!bus) {
		ui_text(cr, l, x, y + 2, w, COL_ERROR, status);
		return;
	}

	int lab = 8 * CHAR_W;
	row_y[0] = y;
	if (sel == 0)
		ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
	ui_text(cr, l, x, y + 2, 0, COL_FG2, "wifi");
	ui_text(cr, l, x + lab, y + 2, 0, wifi_on ? COL_IRIS : COL_FG3, wifi_on ? "on" : "off");
	y += LINE;

	char buf[256];
	snprintf(buf, sizeof buf, "%s%s%s%s%s", state_name(dev_state), cur_ssid[0] ? "  " : "",
		 cur_ssid, ip[0] ? "  " : "", ip);
	ui_text(cr, l, x, y + 2, 0, COL_FG2, "status");
	ui_text(cr, l, x + lab, y + 2, w - lab, dev_state == 100 ? COL_FG0 : COL_FG1, buf);
	y += LINE + LINE / 2;

	/* networks get whatever space the fixed rows leave */
	int vis = (bottom - y - LINE * (2 + (nvpns ? nvpns : 1)) - LINE / 2) / LINE;
	if (vis < 1)
		vis = 1;
	int ni = sel - 1;
	if (ni >= 0 && ni < nnets) {
		if (ni < scroll)
			scroll = ni;
		if (ni >= scroll + vis)
			scroll = ni - vis + 1;
	}
	if (scroll > nnets - vis)
		scroll = nnets > vis ? nnets - vis : 0;

	ui_text(cr, l, x, y + 2, 0, COL_FG2, "networks");
	y += LINE;
	if (!nnets) {
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, 0, COL_FG3, wifi_on ? "none found" : "wifi is off");
		y += LINE;
	}
	int pct_x = x + w - 4 * CHAR_W, bar_x = pct_x - PAD - BAR_W;
	int sec_x = bar_x - PAD - 5 * CHAR_W, saved_x = sec_x - PAD - 5 * CHAR_W;
	for (int i = scroll; i < nnets && i < scroll + vis; i++) {
		struct net *n = &nets[i];
		row_y[1 + i] = y;
		if (sel == 1 + i)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		if (n->active)
			ui_text(cr, l, x, y + 2, 0, COL_IRIS, "*");
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, saved_x - x - 2 * CHAR_W - PAD,
			n->active ? COL_FG0 : COL_FG1, n->ssid);
		if (n->conn[0])
			ui_text(cr, l, saved_x, y + 2, 0, COL_FG2, "saved");
		ui_text(cr, l, sec_x, y + 2, 0, COL_FG2, sec_name(n));
		ui_rect(cr, bar_x, y + LINE / 2 - 2, BAR_W, 4, COL_BG3);
		ui_rect(cr, bar_x, y + LINE / 2 - 2, BAR_W * n->strength / 100, 4, COL_IRIS);
		snprintf(buf, sizeof buf, "%3d%%", n->strength);
		ui_text(cr, l, pct_x, y + 2, 0, COL_FG0, buf);
		y += LINE;
	}
	y += LINE / 2;

	ui_text(cr, l, x, y + 2, 0, COL_FG2, "vpn");
	y += LINE;
	if (!nvpns)
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, 0, COL_FG3, "none");
	for (int i = 0; i < nvpns; i++) {
		struct vpn *v = &vpns[i];
		row_y[1 + nnets + i] = y;
		if (sel == 1 + nnets + i)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		ui_text(cr, l, x + 2 * CHAR_W, y + 2, pct_x - x - 2 * CHAR_W - PAD, COL_FG1, v->name);
		ui_text(cr, l, pct_x, y + 2, 0, v->active[0] ? COL_IRIS : COL_FG3, v->active[0] ? " on" : "off");
		y += LINE;
	}

	if (ui_capture) {
		char stars[sizeof pw];
		memset(stars, '*', pwlen);
		stars[pwlen] = '\0';
		snprintf(buf, sizeof buf, "password for %s: %s_", prompt_net.ssid, stars);
		ui_text(cr, l, x, bottom + 2, w, COL_IRIS, buf);
	} else if (status[0]) {
		ui_text(cr, l, x, bottom + 2, w, status_col, status);
	}
}

static void prompt_key(KeySym ks, const char *text)
{
	if (ks == XK_Escape) {
		memset(pw, 0, sizeof pw);
		pwlen = 0;
		ui_capture = 0;
	} else if (ks == XK_Return) {
		if (pwlen >= 8) /* WPA minimum */
			submit_password();
	} else if (ks == XK_BackSpace) {
		if (pwlen)
			pw[--pwlen] = '\0';
	} else if (text[0] >= ' ' && text[1] == '\0' && pwlen + 1 < (int)sizeof pw) {
		pw[pwlen++] = text[0];
		pw[pwlen] = '\0';
	}
	redraw();
}

static void network_key(KeySym ks, unsigned state, const char *text)
{
	(void)state;
	if (ui_capture) {
		prompt_key(ks, text);
		return;
	}
	int d = pending_d;
	pending_d = 0;
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < nrows()) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = nrows() - 1; break;
	case XK_Return: case XK_space: activate(); return;
	case XK_r: rescan(); return;
	case XK_d: if (d) forget(); else pending_d = 1; return;
	default: return;
	}
	redraw();
}

static void network_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1 || ui_capture)
		return;
	for (int r = 0; r < nrows(); r++)
		if (row_y[r] >= 0 && y >= row_y[r] && y < row_y[r] + LINE) {
			sel = r;
			redraw();
			return;
		}
}

const struct tab network_tab = {"network", network_init, network_draw, network_key, network_click};
