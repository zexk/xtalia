#define _GNU_SOURCE /* strcasestr */
#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <X11/keysym.h>
#include <glib.h>

#include "xtalia.h"

#define REFRESH_S 1

struct proc {
	int pid;
	unsigned uid;
	char name[32], user[32], cmd[160];
	unsigned long long ticks; /* utime + stime */
	double cpu;               /* percent of one core since the last refresh */
	long rss;                 /* bytes */
};

static GArray *procs;           /* struct proc, filtered and sorted */
static GHashTable *prev_ticks;  /* pid -> ticks at the last refresh */
static gint64 last_refresh;
static guint kick_id;
static int sel, scroll, sel_pid;
static int by_mem, all_users;
static char filter[32];
static int flen, typing;
static int asking; /* SIGTERM or SIGKILL while the confirm is up */
static struct status st = {"", COL_FG2};

/* Reads /proc/<pid>/stat: comm sits in parens and may hold spaces or parens. */
static int read_stat(const char *pid, struct proc *p)
{
	char path[64], buf[1024];
	snprintf(path, sizeof path, "/proc/%s/stat", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = '\0';
	char *open = strchr(buf, '('), *close = strrchr(buf, ')');
	if (!open || !close || close < open)
		return 0;
	size_t len = (size_t)(close - open - 1);
	if (len >= sizeof p->name)
		len = sizeof p->name - 1;
	memcpy(p->name, open + 1, len);
	p->name[len] = '\0';
	unsigned long ut, stm;
	long rss;
	/* after comm: state ppid pgrp session tty tpgid flags minflt cminflt
	 * majflt cmajflt utime stime cutime cstime priority nice threads
	 * itrealvalue starttime vsize rss */
	if (sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu %*d %*d %*d %*d %*d %*d %*u %*u %ld",
		   &ut, &stm, &rss) != 3)
		return 0;
	p->ticks = (unsigned long long)ut + stm;
	p->rss = rss * sysconf(_SC_PAGESIZE);
	return 1;
}

/* Command line with NULs as spaces; empty for kernel threads. */
static void read_cmd(const char *pid, struct proc *p)
{
	char path[64];
	snprintf(path, sizeof path, "/proc/%s/cmdline", pid);
	p->cmd[0] = '\0';
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	size_t n = fread(p->cmd, 1, sizeof p->cmd - 1, f);
	fclose(f);
	while (n && p->cmd[n - 1] == '\0')
		n--;
	for (size_t i = 0; i < n; i++)
		if (p->cmd[i] == '\0')
			p->cmd[i] = ' ';
	p->cmd[n] = '\0';
	/* store paths hide the program: keep argv[0]'s basename */
	char *end = strchr(p->cmd, ' '), *base = p->cmd;
	for (char *c = p->cmd; *c && (!end || c < end); c++)
		if (*c == '/')
			base = c + 1;
	if (base != p->cmd)
		memmove(p->cmd, base, strlen(base) + 1);
}

static int matches(const struct proc *p)
{
	if (!filter[0])
		return 1;
	return strcasestr(p->name, filter) || strcasestr(p->cmd, filter);
}

static int by_usage(const void *a, const void *b)
{
	const struct proc *x = a, *y = b;
	if (!by_mem && x->cpu != y->cpu)
		return x->cpu < y->cpu ? 1 : -1;
	if (x->rss != y->rss)
		return x->rss < y->rss ? 1 : -1;
	return x->pid - y->pid;
}

static void refresh(void)
{
	gint64 now = g_get_monotonic_time();
	double secs = last_refresh ? (double)(now - last_refresh) / G_USEC_PER_SEC : 0;
	long hz = sysconf(_SC_CLK_TCK);
	GHashTable *ticks = g_hash_table_new(NULL, NULL);
	unsigned me = getuid();

	g_array_set_size(procs, 0);
	DIR *d = opendir("/proc");
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		struct proc p = {.pid = atoi(e->d_name)};
		char path[64];
		struct stat sb;
		snprintf(path, sizeof path, "/proc/%s", e->d_name);
		if (stat(path, &sb) || !read_stat(e->d_name, &p))
			continue;
		read_cmd(e->d_name, &p);
		if (!p.cmd[0]) /* kernel thread */
			continue;
		g_hash_table_insert(ticks, GINT_TO_POINTER(p.pid),
				    GSIZE_TO_POINTER((gsize)p.ticks));
		p.uid = sb.st_uid;
		if (!all_users && p.uid != me)
			continue;
		gpointer old;
		if (secs > 0 && g_hash_table_lookup_extended(prev_ticks, GINT_TO_POINTER(p.pid), NULL, &old))
			p.cpu = 100.0 * (double)(p.ticks - GPOINTER_TO_SIZE(old)) / ((double)hz * secs);
		if (!matches(&p))
			continue;
		struct passwd *pw = getpwuid(p.uid);
		if (pw)
			g_strlcpy(p.user, pw->pw_name, sizeof p.user);
		else
			snprintf(p.user, sizeof p.user, "%u", p.uid);
		g_array_append_val(procs, p);
	}
	if (d)
		closedir(d);
	g_hash_table_unref(prev_ticks);
	prev_ticks = ticks;

	g_array_sort(procs, by_usage);
	/* keep the cursor on the same process as rows move */
	int n = (int)procs->len;
	for (int i = 0; sel_pid && i < n; i++)
		if (g_array_index(procs, struct proc, i).pid == sel_pid) {
			sel = i;
			break;
		}
	if (sel >= n)
		sel = n ? n - 1 : 0;
	sel_pid = n ? g_array_index(procs, struct proc, sel).pid : 0;
	last_refresh = now;
	redraw();
}

static gboolean kick(gpointer u)
{
	(void)u;
	kick_id = 0;
	refresh();
	return G_SOURCE_REMOVE;
}

static gboolean tick(gpointer u)
{
	(void)u;
	/* hold the list still while a confirm names a row */
	if (ui_current() == &processes_tab && !asking)
		refresh();
	return G_SOURCE_CONTINUE;
}

static void processes_init(void)
{
	procs = g_array_new(FALSE, FALSE, sizeof(struct proc));
	prev_ticks = g_hash_table_new(NULL, NULL);
	g_timeout_add_seconds(REFRESH_S, tick, NULL);
}

static void fmt_mem(char *buf, size_t n, long b)
{
	if (b >= 1L << 30)
		snprintf(buf, n, "%.1fG", (double)b / (1L << 30));
	else
		snprintf(buf, n, "%ldM", b >> 20);
}

static void processes_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	char buf[200];
	int bottom = y + h - LINE;
	if (!last_refresh && !kick_id)
		kick_id = g_idle_add(kick, NULL);

	int n = (int)procs->len;
	snprintf(buf, sizeof buf, "%d %s", n, all_users ? "processes" : "of yours");
	int sx = x + ui_text(cr, l, x, y + 2 * PX, 0, COL_FG1, buf) + 3 * CHAR_W;
	snprintf(buf, sizeof buf, "by %s", by_mem ? "memory" : "cpu");
	sx += ui_text(cr, l, sx, y + 2 * PX, 0, COL_FG2, buf) + 3 * CHAR_W;
	if (typing || filter[0]) {
		snprintf(buf, sizeof buf, "/%s%s", filter, typing ? "_" : "");
		ui_text(cr, l, sx, y + 2 * PX, 0, typing ? COL_IRIS : COL_FG2, buf);
	}
	y += LINE + LINE / 2;

	/* columns: pid, name, cpu, mem, user, command */
	int c_name = x + 8 * CHAR_W, c_cpu = x + 25 * CHAR_W, c_mem = x + 32 * CHAR_W,
	    c_user = x + 40 * CHAR_W, c_cmd = all_users ? x + 52 * CHAR_W : c_user;
	ui_text(cr, l, x, y + 2 * PX, 0, COL_FG3, "pid");
	ui_text(cr, l, c_name, y + 2 * PX, 0, COL_FG3, "name");
	ui_text(cr, l, c_cpu, y + 2 * PX, 0, by_mem ? COL_FG3 : COL_FG2, "cpu");
	ui_text(cr, l, c_mem, y + 2 * PX, 0, by_mem ? COL_FG2 : COL_FG3, "mem");
	if (all_users)
		ui_text(cr, l, c_user, y + 2 * PX, 0, COL_FG3, "user");
	ui_text(cr, l, c_cmd, y + 2 * PX, 0, COL_FG3, "command");
	y += LINE;

	int vis = ui_follow(&scroll, sel, n, (bottom - y) / LINE);
	for (int i = scroll; i < n && i < scroll + vis; i++, y += LINE) {
		const struct proc *p = &g_array_index(procs, struct proc, i);
		if (i == sel)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		snprintf(buf, sizeof buf, "%d", p->pid);
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, buf);
		ui_text(cr, l, c_name, y + 2 * PX, c_cpu - c_name - CHAR_W, COL_FG0, p->name);
		snprintf(buf, sizeof buf, "%.0f%%", p->cpu);
		ui_text(cr, l, c_cpu, y + 2 * PX, 0, p->cpu >= 50 ? COL_WARN : COL_FG1, buf);
		fmt_mem(buf, sizeof buf, p->rss);
		ui_text(cr, l, c_mem, y + 2 * PX, 0, COL_FG1, buf);
		if (all_users)
			ui_text(cr, l, c_user, y + 2 * PX, c_cmd - c_user - CHAR_W,
				p->uid == getuid() ? COL_FG1 : COL_FG3, p->user);
		ui_text(cr, l, c_cmd, y + 2 * PX, x + w - c_cmd, COL_FG3, p->cmd);
	}

	if (asking && sel < n) {
		const struct proc *p = &g_array_index(procs, struct proc, sel);
		snprintf(buf, sizeof buf, "%s %d %s?  y/n", asking == SIGKILL ? "kill -9" : "terminate",
			 p->pid, p->name);
		ui_text(cr, l, x, bottom + 2 * PX, w, asking == SIGKILL ? COL_ERROR : COL_IRIS, buf);
	} else if (st.msg[0]) {
		ui_text(cr, l, x, bottom + 2 * PX, w, st.col, st.msg);
	} else if (!n) {
		ui_text(cr, l, x, bottom + 2 * PX, w, COL_FG3, filter[0] ? "no match" : "no processes");
	}
}

static void signal_sel(int sig)
{
	if (sel >= (int)procs->len)
		return;
	const struct proc *p = &g_array_index(procs, struct proc, sel);
	if (kill(p->pid, sig))
		status_set(&st, COL_ERROR, "%s %d: %s", sig == SIGKILL ? "kill" : "terminate", p->pid,
			   strerror(errno));
	else
		status_set(&st, COL_FG2, "sent %s to %d %s", sig == SIGKILL ? "SIGKILL" : "SIGTERM",
			   p->pid, p->name);
}

static void filter_key(KeySym ks, const char *text)
{
	if (ks == XK_Escape) {
		filter[flen = 0] = '\0';
		typing = ui_capture = 0;
	} else if (ks == XK_Return) {
		typing = ui_capture = 0;
	} else if (ks == XK_BackSpace) {
		if (flen)
			filter[--flen] = '\0';
	} else if (text[0] >= ' ' && !text[1] && flen + 1 < (int)sizeof filter) {
		filter[flen++] = text[0];
		filter[flen] = '\0';
	} else {
		return;
	}
	sel = 0;
	sel_pid = 0;
	refresh();
}

static void processes_key(KeySym ks, unsigned state, const char *text)
{
	(void)state;
	if (typing) {
		filter_key(ks, text);
		return;
	}
	if (asking) {
		if (ks == XK_y)
			signal_sel(asking);
		asking = ui_capture = 0;
		refresh();
		return;
	}
	int n = (int)procs->len;
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < n) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = n ? n - 1 : 0; break;
	case XK_m: by_mem = !by_mem; refresh(); return;
	case XK_a: all_users = !all_users; sel_pid = 0; sel = 0; refresh(); return;
	case XK_r: refresh(); return;
	case XK_slash: typing = ui_capture = 1; st.msg[0] = '\0'; break;
	case XK_x: case XK_X:
		if (!n)
			return;
		st.msg[0] = '\0';
		asking = ks == XK_X ? SIGKILL : SIGTERM;
		ui_capture = 1;
		break;
	default: return;
	}
	sel_pid = sel < n ? g_array_index(procs, struct proc, sel).pid : 0;
	redraw();
}

const struct tab processes_tab = {"processes", processes_init, processes_draw, processes_key, NULL};
