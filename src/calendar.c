#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <X11/keysym.h>
#include <libical/ical.h>

#include "xtalia.h"

#define CELL_W (4 * CHAR_W)
#define CELL_H (LINE + 4 * PX)
#define UPCOMING_DAYS 60
#define MAX_UPCOMING 10

/* An expanded event instance. day counts days since 1970-01-01, local. */
struct occ {
	long day;
	time_t start;
	int allday;
	char hm[6];
	char summary[96];
};

struct override {
	const char *uid;
	time_t rid;
};

static char *dir;
static GPtrArray *cals; /* parsed VCALENDAR roots */
static GArray *occs;
static long today, sel;
static long exp_lo = 1, exp_hi; /* expanded day range, empty at start */
static int grid_x, grid_y;

static const char *months[] = {"january", "february", "march", "april", "may", "june", "july",
			       "august", "september", "october", "november", "december"};

/* Civil date <-> day number, from Howard Hinnant's date algorithms. */
static long days_from_civil(int y, int m, int d)
{
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(long z, int *y, int *m, int *d)
{
	z += 719468;
	long era = (z >= 0 ? z : z - 146096) / 146097;
	long doe = z - era * 146097;
	long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	long mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1);
	*m = (int)(mp < 10 ? mp + 3 : mp - 9);
	*y = (int)(yoe + era * 400 + (*m <= 2));
}

static int weekday(long day) /* monday = 0 */
{
	return (int)(((day % 7) + 7 + 3) % 7);
}

static long local_day(time_t t)
{
	struct tm tm;
	localtime_r(&t, &tm);
	return days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static time_t day_start(long day)
{
	struct tm tm = {0};
	civil_from_days(day, &tm.tm_year, &tm.tm_mon, &tm.tm_mday);
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

static void load_dir(const char *path, int depth)
{
	GDir *d = g_dir_open(path, 0, NULL);
	if (!d)
		return;
	const char *n;
	while ((n = g_dir_read_name(d))) {
		char *p = g_build_filename(path, n, NULL);
		gchar *s;
		if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
			if (depth < 4) /* bounds symlink loops */
				load_dir(p, depth + 1);
		} else if (g_str_has_suffix(n, ".ics") && g_file_get_contents(p, &s, NULL, NULL)) {
			icalcomponent *c = icalparser_parse_string(s);
			if (c)
				g_ptr_array_add(cals, c);
			g_free(s);
		}
		g_free(p);
	}
	g_dir_close(d);
}

struct expand {
	const char *uid;
	GArray *overrides; /* NULL when expanding an override itself */
};

static time_t ical_time(struct icaltimetype t)
{
	return icaltime_as_timet_with_zone(t, t.zone ? t.zone : icaltimezone_get_utc_timezone());
}

static void occ_cb(icalcomponent *c, struct icaltime_span *span, void *data)
{
	struct expand *x = data;
	for (guint i = 0; x->overrides && i < x->overrides->len; i++) {
		struct override *o = &g_array_index(x->overrides, struct override, i);
		if (o->rid == span->start && x->uid && !strcmp(o->uid, x->uid))
			return;
	}

	struct occ o = {0};
	o.allday = icalcomponent_get_dtstart(c).is_date;
	if (o.allday) {
		/* date values come back as UTC midnight; keep the calendar date */
		struct tm tm;
		gmtime_r(&span->start, &tm);
		o.day = days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
		o.start = day_start(o.day);
	} else {
		struct tm tm;
		o.start = span->start;
		localtime_r(&o.start, &tm);
		o.day = days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
		strftime(o.hm, sizeof o.hm, "%H:%M", &tm);
	}
	const char *s = icalcomponent_get_summary(c);
	g_strlcpy(o.summary, s && *s ? s : "(untitled)", sizeof o.summary);
	g_array_append_val(occs, o);
}

static int by_start(const void *a, const void *b)
{
	const struct occ *x = a, *y = b;
	if (x->start != y->start)
		return x->start < y->start ? -1 : 1;
	return y->allday - x->allday;
}

/* ponytail: multi-day events show on their first day only; floating times are read as UTC. */
static void expand(long lo, long hi)
{
	icaltimezone *utc = icaltimezone_get_utc_timezone();
	struct icaltimetype from = icaltime_from_timet_with_zone(day_start(lo - 1), 0, utc);
	struct icaltimetype to = icaltime_from_timet_with_zone(day_start(hi + 1), 0, utc);
	g_array_set_size(occs, 0);

	for (guint k = 0; k < cals->len; k++) {
		icalcomponent *cal = g_ptr_array_index(cals, k);
		GArray *ov = g_array_new(FALSE, FALSE, sizeof(struct override));
		icalcomponent *c;

		/* edited instances of a recurring event replace the generated ones */
		for (c = icalcomponent_get_first_component(cal, ICAL_VEVENT_COMPONENT); c;
		     c = icalcomponent_get_next_component(cal, ICAL_VEVENT_COMPONENT)) {
			icalproperty *rid = icalcomponent_get_first_property(c, ICAL_RECURRENCEID_PROPERTY);
			if (!rid)
				continue;
			/* resolves TZID, which get_recurrenceid leaves as UTC */
			struct override o = {icalcomponent_get_uid(c),
					     ical_time(icalproperty_get_datetime_with_component(rid, c))};
			g_array_append_val(ov, o);
		}

		for (c = icalcomponent_get_first_component(cal, ICAL_VEVENT_COMPONENT); c;
		     c = icalcomponent_get_next_component(cal, ICAL_VEVENT_COMPONENT)) {
			if (icalcomponent_get_status(c) == ICAL_STATUS_CANCELLED)
				continue;
			int is_override = icalcomponent_get_first_property(c, ICAL_RECURRENCEID_PROPERTY) != NULL;
			struct expand x = {icalcomponent_get_uid(c), is_override ? NULL : ov};
			icalcomponent_foreach_recurrence(c, from, to, occ_cb, &x);
		}
		g_array_free(ov, TRUE);
	}
	g_array_sort(occs, by_start);
	exp_lo = lo;
	exp_hi = hi;
}

static long grid_start(void)
{
	int y, m, d;
	civil_from_days(sel, &y, &m, &d);
	long first = days_from_civil(y, m, 1);
	return first - weekday(first);
}

static void ensure_expanded(void)
{
	long g = grid_start();
	long lo = g < today ? g : today;
	long hi = g + 42 > today + UPCOMING_DAYS ? g + 42 : today + UPCOMING_DAYS;
	if (lo < exp_lo || hi > exp_hi)
		expand(lo, hi);
}

static void calendar_init(void)
{
	const char *env = getenv("XTALIA_CALENDARS");
	dir = env ? g_strdup(env) : g_build_filename(g_get_user_data_dir(), "calendars", NULL);
	cals = g_ptr_array_new_with_free_func((GDestroyNotify)icalcomponent_free);
	occs = g_array_new(FALSE, FALSE, sizeof(struct occ));
	load_dir(dir, 0);
	today = local_day(time(NULL));
	sel = today;
}

static int has_events(long day)
{
	for (guint i = 0; i < occs->len; i++)
		if (g_array_index(occs, struct occ, i).day == day)
			return 1;
	return 0;
}

static void calendar_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	ensure_expanded();
	int sy, sm, sd;
	civil_from_days(sel, &sy, &sm, &sd);
	char buf[160];

	snprintf(buf, sizeof buf, "%s %d", months[sm - 1], sy);
	ui_text(cr, l, x, y + 2 * PX, 0, COL_FG0, buf);
	ui_text(cr, l, x, y + LINE + 2 * PX, 0, COL_FG2, " mo  tu  we  th  fr  sa  su");
	grid_x = x;
	grid_y = y + 2 * LINE;

	long g = grid_start();
	for (int i = 0; i < 42; i++) {
		long day = g + i;
		int dy, dm, dd;
		civil_from_days(day, &dy, &dm, &dd);
		int cx = grid_x + (i % 7) * CELL_W, cy = grid_y + (i / 7) * CELL_H;
		unsigned col = dm != sm ? COL_FG3 : day == today ? COL_IRIS : COL_FG1;
		if (day == sel) {
			ui_rect(cr, cx, cy, CELL_W - 4 * PX, CELL_H - 2 * PX, COL_IRIS);
			col = COL_BG0;
		}
		snprintf(buf, sizeof buf, "%3d", dd);
		ui_text(cr, l, cx, cy + 2 * PX, 0, col, buf);
		if (has_events(day))
			ui_rect(cr, cx + CHAR_W, cy + CELL_H - 5 * PX, 2 * CHAR_W, 2 * PX,
				day == sel ? COL_BG0 : COL_MAUVE);
	}

	/* right column: selected day, then upcoming */
	int rx = x + 7 * CELL_W + 3 * PAD, rw = x + w - rx;
	int ry = y;
	static const char *wd[] = {"monday", "tuesday", "wednesday", "thursday", "friday",
				   "saturday", "sunday"};
	snprintf(buf, sizeof buf, "%s %04d-%02d-%02d", wd[weekday(sel)], sy, sm, sd);
	ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG0, buf);
	ry += LINE;

	if (!cals->len) {
		snprintf(buf, sizeof buf, "no .ics files in %s", dir);
		ui_text(cr, l, rx, ry + 2 * PX, rw, COL_FG3, buf);
		return;
	}
	int n = 0, half = y + h / 2;
	for (guint i = 0; i < occs->len && ry < half; i++) {
		struct occ *o = &g_array_index(occs, struct occ, i);
		if (o->day != sel)
			continue;
		ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG2, o->allday ? "all day" : o->hm);
		ui_text(cr, l, rx + 8 * CHAR_W, ry + 2 * PX, rw - 8 * CHAR_W, COL_FG1, o->summary);
		ry += LINE;
		n++;
	}
	if (!n) {
		ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG3, "nothing");
		ry += LINE;
	}

	ry += LINE;
	ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG2, "upcoming");
	ry += LINE;
	time_t now = time(NULL);
	n = 0;
	for (guint i = 0; i < occs->len && n < MAX_UPCOMING && ry + LINE <= y + h; i++) {
		struct occ *o = &g_array_index(occs, struct occ, i);
		if (o->day < today || o->day > today + UPCOMING_DAYS || (!o->allday && o->start < now))
			continue;
		int oy, om, od;
		civil_from_days(o->day, &oy, &om, &od);
		snprintf(buf, sizeof buf, "%02d-%02d", om, od);
		ui_text(cr, l, rx, ry + 2 * PX, 0, o->day == today ? COL_IRIS : COL_FG2, buf);
		ui_text(cr, l, rx + 6 * CHAR_W, ry + 2 * PX, 0, COL_FG2, o->allday ? "all day" : o->hm);
		ui_text(cr, l, rx + 14 * CHAR_W, ry + 2 * PX, rw - 14 * CHAR_W, COL_FG1, o->summary);
		ry += LINE;
		n++;
	}
	if (!n)
		ui_text(cr, l, rx, ry + 2 * PX, 0, COL_FG3, "nothing in the next 60 days");
}

static void add_months(int delta)
{
	int y, m, d;
	civil_from_days(sel, &y, &m, &d);
	m += delta;
	while (m < 1) {
		m += 12;
		y--;
	}
	while (m > 12) {
		m -= 12;
		y++;
	}
	long first = days_from_civil(y, m, 1);
	long len = days_from_civil(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) - first;
	sel = first + (d <= len ? d : len) - 1;
}

static void calendar_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	int y, m, d;
	civil_from_days(sel, &y, &m, &d);
	switch (ks) {
	case XK_h: case XK_Left: sel--; break;
	case XK_l: case XK_Right: sel++; break;
	case XK_j: case XK_Down: sel += 7; break;
	case XK_k: case XK_Up: sel -= 7; break;
	case XK_bracketleft: add_months(-1); break;
	case XK_bracketright: add_months(1); break;
	case XK_t: sel = today; break;
	case XK_Home: sel = days_from_civil(y, m, 1); break;
	case XK_End: sel = days_from_civil(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) - 1; break;
	default: return;
	}
	redraw();
}

static void calendar_click(int x, int y, unsigned button)
{
	if (x < grid_x || y < grid_y || x >= grid_x + 7 * CELL_W || y >= grid_y + 6 * CELL_H)
		return;
	if (button == Button4 || button == Button5) {
		add_months(button == Button4 ? -1 : 1);
	} else if (button == Button1) {
		sel = grid_start() + (y - grid_y) / CELL_H * 7 + (x - grid_x) / CELL_W;
	}
	redraw();
}

const struct tab calendar_tab = {"calendar", calendar_init, calendar_draw, calendar_key,
				 calendar_click};
