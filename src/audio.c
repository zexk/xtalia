#include <stdio.h>
#include <string.h>

#include <X11/keysym.h>
#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>

#include "xtalia.h"

#define MAXI 32
#define BAR_W (200 * PX)
#define VOL_STEP (PA_VOLUME_NORM / 20) /* 5%, same as the oxwm keybinds */

enum { SINK, SOURCE, APP, NKIND };
static const char *heads[NKIND] = {"output", "input", "apps"};

struct item {
	uint32_t idx;
	char name[128];
	char desc[128];
	pa_cvolume vol;
	int mute;
};

/* Lists refetch whole on any change; tmp collects until the end marker. */
struct list {
	struct item v[MAXI], tmp[MAXI];
	int n, ntmp, busy, again;
};

static pa_glib_mainloop *ml;
static pa_context *ctx;
static struct list lists[NKIND];
static char def_sink[128], def_source[128];
static const char *err = "connecting";
static int sel;
static int row_y[NKIND * MAXI];
static int nrows;

static void fetch(int k);

static void put(int k, uint32_t idx, const char *name, const char *desc,
		const pa_cvolume *vol, int mute)
{
	struct list *L = &lists[k];
	if (L->ntmp == MAXI)
		return;
	struct item *it = &L->tmp[L->ntmp++];
	it->idx = idx;
	snprintf(it->name, sizeof it->name, "%s", name ? name : "");
	snprintf(it->desc, sizeof it->desc, "%s", desc ? desc : it->name);
	it->vol = *vol;
	it->mute = mute;
}

static void done(int k)
{
	struct list *L = &lists[k];
	memcpy(L->v, L->tmp, sizeof *L->tmp * L->ntmp);
	L->n = L->ntmp;
	L->busy = 0;
	redraw();
	if (L->again) {
		L->again = 0;
		fetch(k);
	}
}

static void sink_cb(pa_context *c, const pa_sink_info *i, int eol, void *u)
{
	(void)c, (void)u;
	if (eol)
		done(SINK);
	else
		put(SINK, i->index, i->name, i->description, &i->volume, i->mute);
}

static void source_cb(pa_context *c, const pa_source_info *i, int eol, void *u)
{
	(void)c, (void)u;
	if (eol)
		done(SOURCE);
	else if (i->monitor_of_sink == PA_INVALID_INDEX)
		put(SOURCE, i->index, i->name, i->description, &i->volume, i->mute);
}

static void app_cb(pa_context *c, const pa_sink_input_info *i, int eol, void *u)
{
	(void)c, (void)u;
	if (eol) {
		done(APP);
		return;
	}
	const char *app = pa_proplist_gets(i->proplist, PA_PROP_APPLICATION_NAME);
	put(APP, i->index, i->name, app ? app : i->name, &i->volume, i->mute);
}

static void server_cb(pa_context *c, const pa_server_info *i, void *u)
{
	(void)c, (void)u;
	snprintf(def_sink, sizeof def_sink, "%s", i->default_sink_name ? i->default_sink_name : "");
	snprintf(def_source, sizeof def_source, "%s",
		 i->default_source_name ? i->default_source_name : "");
	redraw();
}

static void unref(pa_operation *op)
{
	if (op)
		pa_operation_unref(op);
}

static void fetch(int k)
{
	struct list *L = &lists[k];
	if (L->busy) {
		L->again = 1;
		return;
	}
	L->busy = 1;
	L->ntmp = 0;
	pa_operation *op = k == SINK     ? pa_context_get_sink_info_list(ctx, sink_cb, NULL)
			   : k == SOURCE ? pa_context_get_source_info_list(ctx, source_cb, NULL)
					 : pa_context_get_sink_input_info_list(ctx, app_cb, NULL);
	if (!op)
		L->busy = 0;
	unref(op);
}

static void sub_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *u)
{
	(void)c, (void)idx, (void)u;
	switch (t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) {
	case PA_SUBSCRIPTION_EVENT_SINK: fetch(SINK); break;
	case PA_SUBSCRIPTION_EVENT_SOURCE: fetch(SOURCE); break;
	case PA_SUBSCRIPTION_EVENT_SINK_INPUT: fetch(APP); break;
	case PA_SUBSCRIPTION_EVENT_SERVER: unref(pa_context_get_server_info(ctx, server_cb, NULL)); break;
	}
}

/* ponytail: no reconnect; reopen xtalia after a pipewire restart. */
static void state_cb(pa_context *c, void *u)
{
	(void)u;
	switch (pa_context_get_state(c)) {
	case PA_CONTEXT_READY:
		err = NULL;
		unref(pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE |
						      PA_SUBSCRIPTION_MASK_SINK_INPUT |
						      PA_SUBSCRIPTION_MASK_SERVER,
					   NULL, NULL));
		unref(pa_context_get_server_info(c, server_cb, NULL));
		for (int k = 0; k < NKIND; k++)
			fetch(k);
		break;
	case PA_CONTEXT_FAILED:
	case PA_CONTEXT_TERMINATED:
		err = pa_strerror(pa_context_errno(c));
		redraw();
		break;
	default:
		break;
	}
}

static void audio_init(void)
{
	ml = pa_glib_mainloop_new(NULL);
	ctx = pa_context_new(pa_glib_mainloop_get_api(ml), "xtalia");
	pa_context_set_state_callback(ctx, state_cb, NULL);
	pa_context_set_subscribe_callback(ctx, sub_cb, NULL);
	if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0)
		err = pa_strerror(pa_context_errno(ctx));
}

static struct item *selected(int *kind)
{
	int r = sel;
	for (int k = 0; k < NKIND; k++) {
		if (r < lists[k].n) {
			*kind = k;
			return &lists[k].v[r];
		}
		r -= lists[k].n;
	}
	return NULL;
}

static void change_volume(int up)
{
	int k;
	struct item *it = selected(&k);
	if (!it)
		return;
	pa_cvolume v = it->vol;
	if (up)
		pa_cvolume_inc_clamp(&v, VOL_STEP, PA_VOLUME_NORM);
	else
		pa_cvolume_dec(&v, VOL_STEP);
	unref(k == SINK     ? pa_context_set_sink_volume_by_index(ctx, it->idx, &v, NULL, NULL)
	      : k == SOURCE ? pa_context_set_source_volume_by_index(ctx, it->idx, &v, NULL, NULL)
			    : pa_context_set_sink_input_volume(ctx, it->idx, &v, NULL, NULL));
}

static void toggle_mute(void)
{
	int k;
	struct item *it = selected(&k);
	if (!it)
		return;
	int m = !it->mute;
	unref(k == SINK     ? pa_context_set_sink_mute_by_index(ctx, it->idx, m, NULL, NULL)
	      : k == SOURCE ? pa_context_set_source_mute_by_index(ctx, it->idx, m, NULL, NULL)
			    : pa_context_set_sink_input_mute(ctx, it->idx, m, NULL, NULL));
}

static void make_default(void)
{
	int k;
	struct item *it = selected(&k);
	if (it && k == SINK)
		unref(pa_context_set_default_sink(ctx, it->name, NULL, NULL));
	else if (it && k == SOURCE)
		unref(pa_context_set_default_source(ctx, it->name, NULL, NULL));
}

static void audio_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	(void)h;
	if (err) {
		char buf[160];
		snprintf(buf, sizeof buf, "pulse: %s", err);
		ui_text(cr, l, x, y, w, COL_ERROR, buf);
		return;
	}

	nrows = 0;
	for (int k = 0; k < NKIND; k++)
		nrows += lists[k].n;
	if (sel >= nrows)
		sel = nrows ? nrows - 1 : 0;

	/* gutter | name | bar | pct */
	int gut = 2 * CHAR_W, pct = 5 * CHAR_W;
	int name_w = w - gut - BAR_W - pct - PAD;
	int r = 0;
	for (int k = 0; k < NKIND; k++) {
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, heads[k]);
		y += LINE;
		if (!lists[k].n) {
			ui_text(cr, l, x + gut, y + 2 * PX, 0, COL_FG3, "none");
			y += LINE;
		}
		const char *def = k == SINK ? def_sink : k == SOURCE ? def_source : NULL;
		for (int i = 0; i < lists[k].n; i++, r++) {
			struct item *it = &lists[k].v[i];
			row_y[r] = y;
			if (r == sel)
				ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
			int is_def = def && !strcmp(def, it->name);
			if (is_def)
				ui_text(cr, l, x, y + 2 * PX, 0, COL_IRIS, "*");
			ui_text(cr, l, x + gut, y + 2 * PX, name_w, is_def ? COL_FG0 : COL_FG1, it->desc);

			int p = (int)((pa_cvolume_avg(&it->vol) * 100ull + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM);
			int bx = x + gut + name_w + PAD, by = y + LINE / 2 - 2 * PX;
			ui_rect(cr, bx, by, BAR_W, 4 * PX, COL_BG3);
			ui_rect(cr, bx, by, BAR_W * (p > 100 ? 100 : p) / 100, 4 * PX,
				it->mute ? COL_FG3 : COL_IRIS);

			char buf[16];
			if (it->mute)
				snprintf(buf, sizeof buf, "%4s", "mute");
			else
				snprintf(buf, sizeof buf, "%3d%%", p);
			ui_text(cr, l, x + w - 4 * CHAR_W, y + 2 * PX, 0, it->mute ? COL_FG3 : COL_FG0, buf);
			y += LINE;
		}
		y += LINE / 2;
	}
}

static void audio_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < nrows) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_h: case XK_Left: change_volume(0); return;
	case XK_l: case XK_Right: change_volume(1); return;
	case XK_Home: sel = 0; break;
	case XK_End: sel = nrows ? nrows - 1 : 0; break;
	case XK_m: toggle_mute(); return;
	case XK_Return: make_default(); return;
	default: return;
	}
	redraw();
}

static void audio_click(int x, int y, unsigned button)
{
	(void)x;
	for (int r = 0; r < nrows; r++) {
		if (y < row_y[r] || y >= row_y[r] + LINE)
			continue;
		sel = r;
		redraw();
		if (button == Button3)
			toggle_mute();
		else if (button == Button4 || button == Button5)
			change_volume(button == Button4);
		return;
	}
}

const struct tab audio_tab = {"audio", audio_init, audio_draw, audio_key, audio_click};
