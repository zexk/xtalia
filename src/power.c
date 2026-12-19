#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <X11/keysym.h>

#include "bus.h"

#define LOGIND "org.freedesktop.login1"
#define LOGIND_PATH "/org/freedesktop/login1"
#define MANAGER LOGIND_PATH, LOGIND ".Manager"

enum { LOCK, LOGOUT, SUSPEND, REBOOT, POWEROFF, NACT };

static const struct {
	const char *name;
	const char *can;    /* Manager.Can* probe, NULL if always available */
	const char *method; /* Manager method taking (b interactive), or NULL */
	int confirm;
} acts[NACT] = {
	[LOCK] = {"lock", NULL, NULL, 0},
	[LOGOUT] = {"logout", NULL, NULL, 1},
	[SUSPEND] = {"suspend", "CanSuspend", "Suspend", 1},
	[REBOOT] = {"reboot", "CanReboot", "Reboot", 1},
	[POWEROFF] = {"poweroff", "CanPowerOff", "PowerOff", 1},
};

static GDBusConnection *bus;
static char session[128];
static int allowed[NACT];
static struct status st = {"", COL_FG2};
static int sel, asking;
static int row_y[NACT];

static void power_init(void)
{
	GError *e = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
	if (!bus) {
		status_set(&st, COL_ERROR, "system bus: %s", e->message);
		g_error_free(e);
		return;
	}
	GVariant *r = bus_call(bus, LOGIND, MANAGER, "GetSessionByPID",
			       g_variant_new("(u)", (guint32)getpid()), "(o)");
	if (r) {
		const char *p;
		g_variant_get(r, "(&o)", &p);
		g_strlcpy(session, p, sizeof session);
		g_variant_unref(r);
	}
	for (int i = 0; i < NACT; i++) {
		allowed[i] = acts[i].can ? 0 : session[0] != '\0';
		if (!acts[i].can)
			continue;
		r = bus_call(bus, LOGIND, MANAGER, acts[i].can, NULL, "(s)");
		if (r) {
			const char *v;
			g_variant_get(r, "(&s)", &v);
			allowed[i] = !strcmp(v, "yes") || !strcmp(v, "challenge");
			g_variant_unref(r);
		}
	}
}

static void run(int a)
{
	/* slock needs the keyboard grab, so let go of it before logind acts */
	ui_close();
	if (acts[a].method)
		bus_call(bus, LOGIND, MANAGER, acts[a].method, g_variant_new("(b)", TRUE), NULL);
	else
		bus_call(bus, LOGIND, session, LOGIND ".Session", a == LOCK ? "Lock" : "Terminate",
			 NULL, NULL);
}

static void power_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	int bottom = y + h - LINE;
	if (!bus) {
		ui_text(cr, l, x, y + 2 * PX, w, COL_ERROR, st.msg);
		return;
	}
	for (int i = 0; i < NACT; i++) {
		row_y[i] = y;
		if (sel == i)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		ui_text(cr, l, x + 2 * CHAR_W, y + 2 * PX, 0, allowed[i] ? COL_FG0 : COL_FG3, acts[i].name);
		if (!allowed[i])
			ui_text(cr, l, x + 12 * CHAR_W, y + 2 * PX, 0, COL_FG3, "not available");
		y += LINE;
	}
	if (asking) {
		char buf[64];
		snprintf(buf, sizeof buf, "%s?  y/n", acts[sel].name);
		ui_text(cr, l, x, bottom + 2 * PX, w, COL_IRIS, buf);
	} else if (st.msg[0]) {
		ui_text(cr, l, x, bottom + 2 * PX, w, st.col, st.msg);
	}
}

static void power_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	if (asking) {
		asking = ui_capture = 0;
		if (ks == XK_y || ks == XK_Return)
			run(sel);
		redraw();
		return;
	}
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < NACT) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = NACT - 1; break;
	case XK_Return: case XK_space:
		if (!allowed[sel])
			return;
		if (acts[sel].confirm)
			asking = ui_capture = 1;
		else
			run(sel);
		break;
	default: return;
	}
	redraw();
}

static void power_click(int x, int y, unsigned button)
{
	(void)x;
	if (button != Button1 || asking)
		return;
	for (int i = 0; i < NACT; i++)
		if (y >= row_y[i] && y < row_y[i] + LINE) {
			sel = i;
			redraw();
		}
}

const struct tab power_tab = {"power", power_init, power_draw, power_key, power_click};
