#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/keysym.h>

#include "bus.h"

#define SD "org.freedesktop.systemd1"
#define SD_PATH "/org/freedesktop/systemd1"
#define MGR SD_PATH, SD ".Manager"
#define MAXU 64
#define REFRESH_S 2
#define SITE_S 60

enum { SYS, USER };

struct unit {
	char name[128], active[16], sub[24];
	int bus, order;
	gint64 since; /* realtime µs of the last state change */
};

struct timer {
	char name[128], service[128], result[24];
	int bus;
	gint64 next, last; /* realtime µs, 0 if none */
};

struct site {
	const char *host;
	char res[48];
	unsigned col;
	int ms, busy;
};

static const char *watch[] = {SERVICES NULL};
static const char *hosts[] = {SITES NULL};
#define NWATCH ((int)G_N_ELEMENTS(watch) - 1)
#define NSITES ((int)G_N_ELEMENTS(hosts) - 1)

static GDBusConnection *bus[2];
static struct unit units[MAXU], failed[MAXU];
static struct timer timers[MAXU];
static struct site sites[NSITES + 1];
static int nunits, nfailed, ntimers;
static gint64 last_refresh, last_sites;
static guint kick_id;
static struct status st = {"", COL_FG2};

/* items: units, then failed, then timers */
static int sel, asking;
static int row_y[3 * MAXU];
static char act_name[128];

static GVariant *list_units(int b, const char *const *states, int ns, const char *const *pats, int np)
{
	if (!bus[b])
		return NULL;
	return bus_call(bus[b], SD, MGR, "ListUnitsByPatterns",
			g_variant_new("(@as@as)", g_variant_new_strv(states, ns),
				      g_variant_new_strv(pats, np)),
			"(a(ssssssouso))");
}

static GVariant *prop(int b, const char *path, const char *iface, const char *name)
{
	GVariant *r = bus_call(bus[b], SD, path, "org.freedesktop.DBus.Properties", "Get",
			       g_variant_new("(ss)", iface, name), "(v)");
	if (!r)
		return NULL;
	GVariant *v;
	g_variant_get(r, "(v)", &v);
	g_variant_unref(r);
	return v;
}

static gint64 prop_t(int b, const char *path, const char *iface, const char *name)
{
	GVariant *v = prop(b, path, iface, name);
	gint64 t = v && g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64) ? (gint64)g_variant_get_uint64(v) : 0;
	if (v)
		g_variant_unref(v);
	return t;
}

static int find(const struct unit *v, int n, const char *name, int b)
{
	for (int i = 0; i < n; i++)
		if (v[i].bus == b && !strcmp(v[i].name, name))
			return 1;
	return 0;
}

static int by_order(const void *a, const void *b)
{
	const struct unit *x = a, *y = b;
	return x->order != y->order ? x->order - y->order : strcmp(x->name, y->name);
}

/* Fills v from one ListUnitsByPatterns reply; skips what is in skip. */
static void collect(GVariant *r, int b, struct unit *v, int *n, const struct unit *skip, int nskip)
{
	GVariantIter *it;
	const char *name, *desc, *load, *active, *sub, *follow, *path, *jtype, *jpath;
	guint32 jid;
	if (!r)
		return;
	g_variant_get(r, "(a(ssssssouso))", &it);
	while (g_variant_iter_next(it, "(&s&s&s&s&s&s&ou&s&o)", &name, &desc, &load, &active, &sub,
				   &follow, &path, &jid, &jtype, &jpath)) {
		if (strcmp(load, "loaded") || *n >= MAXU || find(v, *n, name, b) ||
		    find(skip, nskip, name, b))
			continue;
		struct unit *u = &v[(*n)++];
		g_strlcpy(u->name, name, sizeof u->name);
		g_strlcpy(u->active, active, sizeof u->active);
		g_strlcpy(u->sub, sub, sizeof u->sub);
		u->bus = b;
		u->since = prop_t(b, path, SD ".Unit", "StateChangeTimestamp");
		u->order = NWATCH;
		for (int i = 0; i < NWATCH; i++)
			if (g_pattern_match_simple(watch[i], name)) {
				u->order = i;
				break;
			}
	}
	g_variant_iter_free(it);
	g_variant_unref(r);
}

static void add_timers(int b)
{
	static const char *pat[] = {"*.timer"};
	GVariant *r = list_units(b, NULL, 0, pat, 1);
	GVariantIter *it;
	const char *name, *desc, *load, *active, *sub, *follow, *path, *jtype, *jpath;
	guint32 jid;
	if (!r)
		return;
	gint64 mono_to_real = g_get_real_time() - g_get_monotonic_time();
	g_variant_get(r, "(a(ssssssouso))", &it);
	while (g_variant_iter_next(it, "(&s&s&s&s&s&s&ou&s&o)", &name, &desc, &load, &active, &sub,
				   &follow, &path, &jid, &jtype, &jpath)) {
		if (strcmp(load, "loaded") || ntimers >= MAXU)
			continue;
		struct timer *t = &timers[ntimers++];
		memset(t, 0, sizeof *t);
		g_strlcpy(t->name, name, sizeof t->name);
		t->bus = b;
		GVariant *d = bus_getall(bus[b], SD, path, SD ".Timer");
		if (!d)
			continue;
		const char *svc;
		guint64 next = 0, mono = 0, last = 0;
		if (g_variant_lookup(d, "Unit", "&s", &svc))
			g_strlcpy(t->service, svc, sizeof t->service);
		g_variant_lookup(d, "NextElapseUSecRealtime", "t", &next);
		g_variant_lookup(d, "NextElapseUSecMonotonic", "t", &mono);
		g_variant_lookup(d, "LastTriggerUSec", "t", &last);
		g_variant_unref(d);
		/* OnBootSec/OnUnitActiveSec timers only have a monotonic deadline */
		t->next = next ? (gint64)next : mono ? (gint64)mono + mono_to_real : 0;
		t->last = (gint64)last;

		GVariant *o = bus_call(bus[b], SD, MGR, "GetUnit", g_variant_new("(s)", t->service), "(o)");
		if (o) {
			const char *sp;
			g_variant_get(o, "(&o)", &sp);
			GVariant *res = prop(b, sp, SD ".Service", "Result");
			if (res) {
				g_strlcpy(t->result, g_variant_get_string(res, NULL), sizeof t->result);
				g_variant_unref(res);
			}
			g_variant_unref(o);
		}
	}
	g_variant_iter_free(it);
	g_variant_unref(r);
}

/* ponytail: polls every REFRESH_S while shown; Subscribe plus
 * PropertiesChanged would push instead, at the cost of a signal per unit. */
static void refresh(void)
{
	static const char *failed_state[] = {"failed"};
	nunits = nfailed = ntimers = 0;
	/* no patterns would list every unit */
	for (int b = SYS; b <= USER && NWATCH; b++)
		collect(list_units(b, NULL, 0, watch, NWATCH), b, units, &nunits, NULL, 0);
	qsort(units, (size_t)nunits, sizeof *units, by_order);
	for (int b = SYS; b <= USER; b++)
		collect(list_units(b, failed_state, 1, NULL, 0), b, failed, &nfailed, units, nunits);
	for (int b = SYS; b <= USER; b++)
		add_timers(b);
	int n = nunits + nfailed + ntimers;
	if (sel >= n)
		sel = n ? n - 1 : 0;
	last_refresh = g_get_monotonic_time();
	redraw();
}

static void site_done(GObject *src, GAsyncResult *res, gpointer u)
{
	struct site *s = u;
	GSubprocess *p = G_SUBPROCESS(src);
	char *out = NULL, *err = NULL;
	GError *e = NULL;
	s->busy = 0;
	s->ms = -1;
	if (!g_subprocess_communicate_utf8_finish(p, res, &out, &err, &e)) {
		g_strlcpy(s->res, e->message, sizeof s->res);
		s->col = COL_ERROR;
		g_error_free(e);
	} else if (!g_subprocess_get_successful(p)) {
		/* "curl: (6) Could not resolve host: x" -> "Could not resolve host: x" */
		const char *m = err ? strstr(err, ") ") : NULL;
		g_strlcpy(s->res, m ? m + 2 : "failed", sizeof s->res);
		g_strchomp(s->res);
		s->col = COL_ERROR;
	} else {
		int code = 0;
		double t = 0;
		sscanf(out ? out : "", "%d %lf", &code, &t);
		snprintf(s->res, sizeof s->res, "%d", code);
		s->col = code >= 200 && code < 400 ? COL_SUCCESS : COL_ERROR;
		s->ms = (int)(t * 1000);
	}
	g_free(out);
	g_free(err);
	g_object_unref(p);
	redraw();
}

static void check_sites(void)
{
	for (int i = 0; i < NSITES; i++) {
		struct site *s = &sites[i];
		if (s->busy)
			continue;
		char url[256];
		snprintf(url, sizeof url, "https://%s%s", s->host, strchr(s->host, '/') ? "" : "/");
		GError *e = NULL;
		GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
						  &e, CURL, "-sS", "-o", "/dev/null", "-m", "5", "-w",
						  "%{http_code} %{time_total}", url, NULL);
		if (!p) {
			g_strlcpy(s->res, e->message, sizeof s->res);
			s->col = COL_ERROR;
			g_error_free(e);
			continue;
		}
		s->busy = 1;
		g_subprocess_communicate_utf8_async(p, NULL, NULL, site_done, s);
	}
	last_sites = g_get_monotonic_time();
}

static gboolean kick(gpointer u)
{
	(void)u;
	kick_id = 0;
	refresh();
	if (!last_sites || g_get_monotonic_time() - last_sites > SITE_S * G_USEC_PER_SEC)
		check_sites();
	return G_SOURCE_REMOVE;
}

static gboolean tick(gpointer u)
{
	(void)u;
	if (ui_current() == &services_tab && !kick_id)
		kick(NULL);
	return G_SOURCE_CONTINUE;
}

static void services_init(void)
{
	GError *e = NULL;
	bus[SYS] = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
	if (!bus[SYS]) {
		status_set(&st, COL_ERROR, "system bus: %s", e->message);
		g_clear_error(&e);
	}
	bus[USER] = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
	if (!bus[USER]) {
		status_set(&st, COL_ERROR, "session bus: %s", e->message);
		g_clear_error(&e);
	}
	for (int i = 0; i < NSITES; i++)
		sites[i].host = hosts[i];
	g_timeout_add_seconds(REFRESH_S, tick, NULL);
}

static void fmt_span(char *b, size_t n, gint64 us)
{
	gint64 s = (us < 0 ? -us : us) / G_USEC_PER_SEC;
	if (s >= 86400)
		snprintf(b, n, "%dd %dh", (int)(s / 86400), (int)(s / 3600 % 24));
	else if (s >= 3600)
		snprintf(b, n, "%dh %dm", (int)(s / 3600), (int)(s / 60 % 60));
	else if (s >= 60)
		snprintf(b, n, "%dm", (int)(s / 60));
	else
		snprintf(b, n, "%ds", (int)s);
}

static unsigned state_col(const char *active)
{
	if (!strcmp(active, "active"))
		return COL_SUCCESS;
	if (!strcmp(active, "failed"))
		return COL_ERROR;
	if (!strcmp(active, "inactive"))
		return COL_FG3;
	return COL_WARN; /* activating, deactivating, reloading */
}

/* Unit name without its type suffix, for display. */
static void short_name(char *b, size_t n, const char *name)
{
	g_strlcpy(b, name, n);
	char *dot = strrchr(b, '.');
	if (dot)
		*dot = '\0';
}

static int right(cairo_t *cr, PangoLayout *l, int xr, int y, unsigned col, const char *s)
{
	return ui_text(cr, l, xr - (int)g_utf8_strlen(s, -1) * CHAR_W, y + 2 * PX, 0, col, s);
}

/* Selection background, plus a dim u in the gutter for user-manager units. */
static void row_bg(cairo_t *cr, PangoLayout *l, int x, int y, int w, int i, int b)
{
	row_y[i] = y;
	if (i == sel)
		ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
	if (b == USER)
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG3, "u");
}

static int draw_units(cairo_t *cr, PangoLayout *l, int x, int y, int w, int bottom,
		      const struct unit *v, int n, int base)
{
	gint64 now = g_get_real_time();
	for (int i = 0; i < n && y + LINE <= bottom; i++, y += LINE) {
		const struct unit *u = &v[i];
		char name[128], b[24];
		row_bg(cr, l, x, y, w, base + i, u->bus);
		short_name(name, sizeof name, u->name);
		ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, w - 22 * CHAR_W, COL_FG1, name);
		ui_text(cr, l, x + w - 18 * CHAR_W, y + 2 * PX, 0, state_col(u->active), u->sub);
		if (u->since) {
			fmt_span(b, sizeof b, now - u->since);
			right(cr, l, x + w, y, COL_FG2, b);
		}
	}
	return y;
}

static void services_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	int cw = (w - 3 * PAD) / 2, rx = x + cw + 3 * PAD;
	gint64 now = g_get_real_time();
	char b[64];

	if (!last_refresh && !kick_id)
		kick_id = g_idle_add(kick, NULL);
	for (int i = 0; i < 3 * MAXU; i++)
		row_y[i] = -1;

	/* left: watched services, then other failed units */
	int ly = y;
	ui_text(cr, l, x, ly + 2 * PX, 0, COL_FG2, "services");
	if (!NWATCH)
		ui_text(cr, l, x + 10 * CHAR_W, ly + 2 * PX, 0, COL_FG3, "none set (flake: services)");
	ly = draw_units(cr, l, x, ly + LINE, cw, bottom, units, nunits, 0) + LINE / 2;
	ui_text(cr, l, x, ly + 2 * PX, 0, nfailed ? COL_ERROR : COL_FG2, "failed");
	if (!nfailed)
		ui_text(cr, l, x + 8 * CHAR_W, ly + 2 * PX, 0, COL_FG3, "none");
	draw_units(cr, l, x, ly + LINE, cw, bottom, failed, nfailed, nunits);

	/* right: timers, then sites */
	int ry = y;
	ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG2, "timers");
	right(cr, l, rx + cw - 12 * CHAR_W, ry, COL_FG3, "next");
	right(cr, l, rx + cw, ry, COL_FG3, "last");
	ry += LINE;
	for (int i = 0; i < ntimers && ry + LINE <= bottom; i++, ry += LINE) {
		const struct timer *t = &timers[i];
		row_bg(cr, l, rx, ry, cw, nunits + nfailed + i, t->bus);
		short_name(b, sizeof b, t->name);
		ui_text(cr, l, rx + 2 * CHAR_W, ry + 2 * PX, cw - 26 * CHAR_W, COL_FG1, b);
		if (t->next && t->next > now) {
			fmt_span(b, sizeof b, t->next - now);
			right(cr, l, rx + cw - 12 * CHAR_W, ry, COL_FG2, b);
		} else {
			right(cr, l, rx + cw - 12 * CHAR_W, ry, COL_FG3, "-");
		}
		if (t->last) {
			fmt_span(b, sizeof b, now - t->last);
			/* the last run's result colors it */
			right(cr, l, rx + cw, ry,
			      !t->result[0] || !strcmp(t->result, "success") ? COL_SUCCESS : COL_ERROR, b);
		} else {
			right(cr, l, rx + cw, ry, COL_FG3, "never");
		}
	}
	ry += LINE / 2;
	ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG2, "sites");
	if (!NSITES)
		ui_text(cr, l, rx + 7 * CHAR_W, ry + 2 * PX, 0, COL_FG3, "none set (flake: sites)");
	ry += LINE;
	for (int i = 0; i < NSITES && ry + LINE <= bottom; i++, ry += LINE) {
		const struct site *s = &sites[i];
		ui_text(cr, l, rx + 2 * CHAR_W, ry + 2 * PX, cw - 26 * CHAR_W, COL_FG1, s->host);
		if (!s->res[0]) {
			right(cr, l, rx + cw, ry, COL_FG3, "...");
			continue;
		}
		if (s->ms >= 0) {
			ui_text(cr, l, rx + cw - 22 * CHAR_W, ry + 2 * PX, 0, s->col, s->res);
			snprintf(b, sizeof b, "%d ms", s->ms);
			right(cr, l, rx + cw, ry, COL_FG2, b);
		} else {
			ui_text(cr, l, rx + cw - 22 * CHAR_W, ry + 2 * PX, 22 * CHAR_W, s->col, s->res);
		}
	}

	if (st.msg[0])
		ui_text(cr, l, x, bottom + 2 * PX, w, st.col, st.msg);
}

/* The selected item's unit and bus; *timer is set for a timer row. */
static const char *selected(int *b, int *timer)
{
	*timer = 0;
	if (sel < nunits) {
		*b = units[sel].bus;
		return units[sel].name;
	}
	if (sel < nunits + nfailed) {
		*b = failed[sel - nunits].bus;
		return failed[sel - nunits].name;
	}
	if (sel < nunits + nfailed + ntimers) {
		*timer = 1;
		*b = timers[sel - nunits - nfailed].bus;
		return timers[sel - nunits - nfailed].service;
	}
	return NULL;
}

static int is_active(const char *name, int b)
{
	for (int i = 0; i < nunits; i++)
		if (units[i].bus == b && !strcmp(units[i].name, name))
			return strcmp(units[i].active, "inactive") && strcmp(units[i].active, "failed");
	return 0; /* failed units */
}

static gboolean later(gpointer u)
{
	(void)u;
	refresh();
	return G_SOURCE_REMOVE;
}

static void done(const char *path)
{
	(void)path;
	status_set(&st, COL_FG2, "queued %s", act_name);
	g_timeout_add(500, later, NULL);
}

/* ponytail: system units need polkit, and with no agent running the call
 * fails with "Interactive authentication required". A rule granting wheel
 * org.freedesktop.systemd1.manage-units for these units fixes it. */
static void act(int a)
{
	int b, timer;
	const char *name = selected(&b, &timer);
	if (!name || !bus[b])
		return;
	const char *method = a == 'r' ? "RestartUnit" : is_active(name, b) ? "StopUnit" : "StartUnit";
	if (timer)
		method = "StartUnit"; /* run the timer's service now */
	snprintf(act_name, sizeof act_name, "%s %s",
		 !strcmp(method, "RestartUnit") ? "restart" : !strcmp(method, "StopUnit") ? "stop" : "start", name);
	bus_call_async(bus[b], SD, MGR, method, g_variant_new("(ss)", name, "replace"), 10000, &st, done);
}

static void services_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	int n = nunits + nfailed + ntimers;
	if (asking) {
		if (ks == XK_y)
			act(asking);
		else
			st.msg[0] = '\0';
		asking = ui_capture = 0;
		redraw();
		return;
	}
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < n) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = n ? n - 1 : 0; break;
	case XK_l: if (ntimers) sel = nunits + nfailed; break; /* to the timers column */
	case XK_h: sel = 0; break;
	case XK_R: refresh(); check_sites(); return;
	case XK_r: case XK_s: {
		int b, timer;
		const char *name = selected(&b, &timer);
		if (!name)
			return;
		const char *verb = timer ? "run" : ks == XK_r ? "restart" : is_active(name, b) ? "stop" : "start";
		status_set(&st, COL_WARN, "%s %s%s? y/n", verb, name, b == USER ? " (user)" : "");
		asking = (int)ks == XK_r ? 'r' : 's';
		ui_capture = 1;
		break;
	}
	default: return;
	}
	redraw();
}

static void services_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1 || asking)
		return;
	for (int i = 0; i < 3 * MAXU; i++)
		if (row_y[i] >= 0 && y >= row_y[i] && y < row_y[i] + LINE) {
			sel = i;
			redraw();
			return;
		}
}

const struct tab services_tab = {"services", services_init, services_draw, services_key, services_click};
