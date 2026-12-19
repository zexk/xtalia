#include <arpa/inet.h>
#include <dirent.h>
#include <netdb.h>
#include <stdint.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <X11/keysym.h>
#include <glib.h>

#include "xtalia.h"

#define MAXP 256
#define MAXFW 64
#define REFRESH_S 3

/* worst first, which is also the sort order */
enum { OPEN, FIREWALLED, LOCAL };
static const char *exp_name[] = {"open", "firewalled", "local"};

struct sock {
	char proto[4], addr[64], proc[32], user[32];
	unsigned port;
	int exp, v6;
	unsigned long inode;
};

struct rule {
	char proto[4];
	unsigned lo, hi;
};

static struct sock socks[MAXP];
static struct rule rules[MAXFW];
static int nsocks, nrules, firewall = -1; /* -1 unknown, 0 off, 1 parsed */
static int sel, scroll;
static gint64 last_refresh;
static guint kick_id;

/* NixOS writes its iptables rules to a start script in the store, readable
 * without root. ponytail: only global "-p P --dport N[:M] -j nixos-fw-accept"
 * rules count; per-interface or per-source rules and the nftables backend
 * leave firewall unknown or miss ports. */
static void load_firewall(void)
{
	char *unit = NULL, *script = NULL;
	nrules = 0;
	firewall = -1;
	if (!g_file_get_contents("/etc/systemd/system/firewall.service", &unit, NULL, NULL)) {
		firewall = 0;
		return;
	}
	char *ex = strstr(unit, "ExecStart=");
	if (ex) {
		ex += strlen("ExecStart=");
		ex += strspn(ex, "@-:+!"); /* systemd exec prefixes */
		char *end = strpbrk(ex, " \n");
		if (end)
			*end = '\0';
		g_file_get_contents(ex, &script, NULL, NULL);
	}
	g_free(unit);
	if (!script || !strstr(script, "nixos-fw-accept")) {
		g_free(script);
		return;
	}
	firewall = 1;
	char **lines = g_strsplit(script, "\n", -1);
	for (char **ln = lines; *ln && nrules < MAXFW; ln++) {
		const char *p = strstr(*ln, " -p "), *d = strstr(*ln, "--dport ");
		if (!strstr(*ln, "-A nixos-fw ") || !strstr(*ln, "-j nixos-fw-accept") || !p || !d ||
		    strstr(*ln, " -i ") || strstr(*ln, " -s "))
			continue;
		struct rule *r = &rules[nrules];
		if (sscanf(p, " -p %3s", r->proto) != 1)
			continue;
		int n = sscanf(d, "--dport %u:%u", &r->lo, &r->hi);
		if (n < 1)
			continue;
		if (n == 1)
			r->hi = r->lo;
		nrules++;
	}
	g_strfreev(lines);
	g_free(script);
}

static int allowed(const char *proto, unsigned port)
{
	if (firewall == 0)
		return 1;
	for (int i = 0; i < nrules; i++)
		if (!strcmp(rules[i].proto, proto) && port >= rules[i].lo && port <= rules[i].hi)
			return 1;
	return 0;
}

/* Bound address -> how far it reaches before the firewall. */
static int scope(const unsigned char *a, int v6)
{
	if (!v6)
		return a[0] == 127 ? LOCAL : OPEN;
	static const unsigned char lo[16] = {[15] = 1};
	if (!memcmp(a, lo, 16))
		return LOCAL;
	static const unsigned char mapped[12] = {[10] = 0xff, [11] = 0xff};
	if (!memcmp(a, mapped, 12) && a[12] == 127)
		return LOCAL;
	return OPEN;
}

static void read_table(const char *file, const char *proto, int v6, int want_state)
{
	FILE *f = fopen(file, "r");
	char line[512];
	if (!f)
		return;
	if (!fgets(line, sizeof line, f)) { /* header */
		fclose(f);
		return;
	}
	while (fgets(line, sizeof line, f) && nsocks < MAXP) {
		char hex[40];
		unsigned port, state, uid;
		unsigned long inode;
		if (sscanf(line, " %*d: %39[0-9A-Fa-f]:%X %*s %X %*s %*s %*s %u %*d %lu", hex, &port, &state,
			   &uid, &inode) != 5 ||
		    (int)state != want_state)
			continue;
		unsigned char a[16] = {0};
		/* the kernel prints each 32-bit word in host order */
		for (int w = 0; w < (v6 ? 4 : 1); w++) {
			unsigned word;
			char part[9] = {0};
			memcpy(part, hex + 8 * w, 8);
			word = (unsigned)strtoul(part, NULL, 16);
			memcpy(a + 4 * w, &word, 4);
		}
		struct sock *s = &socks[nsocks++];
		memset(s, 0, sizeof *s);
		g_strlcpy(s->proto, proto, sizeof s->proto);
		inet_ntop(v6 ? AF_INET6 : AF_INET, a, s->addr, sizeof s->addr);
		s->port = port;
		s->v6 = v6;
		s->inode = inode;
		int sc = scope(a, v6);
		s->exp = sc == LOCAL ? LOCAL : allowed(proto, port) ? OPEN : FIREWALLED;
		struct passwd *pw = getpwuid(uid);
		if (pw)
			g_strlcpy(s->user, pw->pw_name, sizeof s->user);
		else
			snprintf(s->user, sizeof s->user, "%u", uid);
	}
	fclose(f);
}

/* Socket inode -> process name, for the processes we can see into (our own).
 * Others, root services mostly, keep an empty name and show their user. */
static void find_owners(void)
{
	DIR *proc = opendir("/proc");
	struct dirent *pe;
	if (!proc)
		return;
	while ((pe = readdir(proc))) {
		if (pe->d_name[0] < '0' || pe->d_name[0] > '9')
			continue;
		char path[600], link[64];
		snprintf(path, sizeof path, "/proc/%s/fd", pe->d_name);
		DIR *fds = opendir(path);
		struct dirent *fe;
		if (!fds)
			continue;
		char comm[32] = "";
		while ((fe = readdir(fds))) {
			unsigned long ino;
			snprintf(path, sizeof path, "/proc/%s/fd/%s", pe->d_name, fe->d_name);
			ssize_t n = readlink(path, link, sizeof link - 1);
			if (n <= 0)
				continue;
			link[n] = '\0';
			if (sscanf(link, "socket:[%lu]", &ino) != 1)
				continue;
			for (int i = 0; i < nsocks; i++) {
				/* systemd holds socket-activated fds too; the service wins */
				if (socks[i].inode != ino ||
				    (socks[i].proc[0] && strcmp(socks[i].proc, "systemd")))
					continue;
				if (!comm[0]) {
					snprintf(path, sizeof path, "/proc/%s/comm", pe->d_name);
					FILE *f = fopen(path, "r");
					if (f) {
						if (fgets(comm, sizeof comm, f))
							comm[strcspn(comm, "\n")] = '\0';
						fclose(f);
					}
				}
				g_strlcpy(socks[i].proc, comm, sizeof socks[i].proc);
			}
		}
		closedir(fds);
	}
	closedir(proc);
}

static int by_exposure(const void *a, const void *b)
{
	const struct sock *x = a, *y = b;
	if (x->exp != y->exp)
		return x->exp - y->exp;
	if (x->port != y->port)
		return (int)x->port - (int)y->port;
	int c = strcmp(x->proto, y->proto);
	return c ? c : x->v6 - y->v6;
}

/* One row per proto, port and owner: 0.0.0.0 and :: binds of the same
 * service become "0.0.0.0, ::". Needs the sort to put them side by side. */
static void merge(void)
{
	int n = 0;
	for (int i = 0; i < nsocks; i++) {
		struct sock *p = n ? &socks[n - 1] : NULL, *s = &socks[i];
		if (p && p->exp == s->exp && p->port == s->port && !strcmp(p->proto, s->proto) &&
		    !strcmp(p->proc, s->proc) && !strcmp(p->user, s->user)) {
			g_strlcat(p->addr, ", ", sizeof p->addr);
			g_strlcat(p->addr, s->addr, sizeof p->addr);
			continue;
		}
		if (n != i)
			socks[n] = *s;
		n++;
	}
	nsocks = n;
}

static void refresh(void)
{
	load_firewall();
	nsocks = 0;
	read_table("/proc/net/tcp", "tcp", 0, 0x0A); /* LISTEN */
	read_table("/proc/net/tcp6", "tcp", 1, 0x0A);
	read_table("/proc/net/udp", "udp", 0, 0x07); /* bound, not connected */
	read_table("/proc/net/udp6", "udp", 1, 0x07);
	find_owners();
	qsort(socks, (size_t)nsocks, sizeof *socks, by_exposure);
	merge();
	if (sel >= nsocks)
		sel = nsocks ? nsocks - 1 : 0;
	last_refresh = g_get_monotonic_time();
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
	if (ui_current() == &ports_tab)
		refresh();
	return G_SOURCE_CONTINUE;
}

static void ports_init(void)
{
	g_timeout_add_seconds(REFRESH_S, tick, NULL);
}

static void ports_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	char buf[160];
	if (!last_refresh && !kick_id)
		kick_id = g_idle_add(kick, NULL);

	int count[3] = {0};
	for (int i = 0; i < nsocks; i++)
		count[socks[i].exp]++;
	int sx = x;
	snprintf(buf, sizeof buf, "%d open", count[OPEN]);
	sx += ui_text(cr, l, sx, y + 2 * PX, 0, count[OPEN] ? COL_WARN : COL_FG2, buf) + 3 * CHAR_W;
	snprintf(buf, sizeof buf, "%d firewalled", count[FIREWALLED]);
	sx += ui_text(cr, l, sx, y + 2 * PX, 0, COL_FG2, buf) + 3 * CHAR_W;
	snprintf(buf, sizeof buf, "%d local", count[LOCAL]);
	ui_text(cr, l, sx, y + 2 * PX, 0, COL_FG3, buf);
	const char *fw = firewall == 1 ? "firewall on" : firewall == 0 ? "no firewall" : "firewall unreadable";
	ui_text(cr, l, x + w - (int)strlen(fw) * CHAR_W, y + 2 * PX, 0,
		firewall == 1 ? COL_FG2 : COL_ERROR, fw);
	y += LINE + LINE / 2;

	/* columns: proto, address, port, exposure, process, user */
	int c_addr = x + 5 * CHAR_W, c_port = x + 33 * CHAR_W, c_exp = x + 41 * CHAR_W,
	    c_proc = x + 54 * CHAR_W, c_user = x + w - 12 * CHAR_W;
	ui_text(cr, l, c_addr, y + 2 * PX, 0, COL_FG3, "address");
	ui_text(cr, l, c_port, y + 2 * PX, 0, COL_FG3, "port");
	ui_text(cr, l, c_exp, y + 2 * PX, 0, COL_FG3, "reach");
	ui_text(cr, l, c_proc, y + 2 * PX, 0, COL_FG3, "process");
	ui_text(cr, l, c_user, y + 2 * PX, 0, COL_FG3, "user");
	y += LINE;

	int vis = ui_follow(&scroll, sel, nsocks, (h - 3 * LINE) / LINE);
	for (int i = scroll; i < nsocks && i < scroll + vis; i++, y += LINE) {
		const struct sock *s = &socks[i];
		static const unsigned col[] = {COL_WARN, COL_FG2, COL_FG3};
		if (i == sel)
			ui_rect(cr, x - PAD / 2, y, w + PAD, LINE, COL_BG4);
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, s->proto);
		ui_text(cr, l, c_addr, y + 2 * PX, c_port - c_addr - CHAR_W, COL_FG1, s->addr);
		snprintf(buf, sizeof buf, "%u", s->port);
		ui_text(cr, l, c_port, y + 2 * PX, 0, COL_FG0, buf);
		ui_text(cr, l, c_exp, y + 2 * PX, 0, col[s->exp], exp_name[s->exp]);
		if (s->proc[0]) {
			ui_text(cr, l, c_proc, y + 2 * PX, c_user - c_proc - CHAR_W, COL_FG1, s->proc);
		} else {
			/* not ours to look into: guess from the port, marked as a guess */
			struct servent *se = getservbyport(htons((uint16_t)s->port), s->proto);
			snprintf(buf, sizeof buf, "%s?", se ? se->s_name : "");
			ui_text(cr, l, c_proc, y + 2 * PX, c_user - c_proc - CHAR_W, COL_FG3, buf);
		}
		ui_text(cr, l, c_user, y + 2 * PX, 12 * CHAR_W, COL_FG2, s->user);
	}
}

static void ports_key(KeySym ks, unsigned state, const char *text)
{
	(void)state, (void)text;
	switch (ks) {
	case XK_j: case XK_Down: if (sel + 1 < nsocks) sel++; break;
	case XK_k: case XK_Up: if (sel > 0) sel--; break;
	case XK_Home: sel = 0; break;
	case XK_End: sel = nsocks ? nsocks - 1 : 0; break;
	case XK_r: refresh(); return;
	default: return;
	}
	redraw();
}

const struct tab ports_tab = {"ports", ports_init, ports_draw, ports_key, NULL};
