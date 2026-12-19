#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>

#include "xtalia.h"

static char host[65], user[64], os[128], version[64], config_rev[64];
static char kernel[65], cpu[128], generation[96], memory[16];
static int reboot_pending;

static void read_line(const char *path, char *dst, size_t n)
{
	FILE *f = fopen(path, "r");
	dst[0] = '\0';
	if (f && fgets(dst, (int)n, f))
		dst[strcspn(dst, "\n")] = '\0';
	if (f)
		fclose(f);
}

/* Value of the first "key<sep>value" line, quotes stripped. */
static void read_key(const char *path, const char *key, char sep, char *dst, size_t n)
{
	char line[256];
	size_t kl = strlen(key);
	FILE *f = fopen(path, "r");
	dst[0] = '\0';
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, key, kl))
			continue;
		char *v = strchr(line + kl, sep);
		if (!v)
			continue;
		v = g_strstrip(v + 1);
		size_t len = strlen(v);
		if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
			v[len - 1] = '\0';
			v++;
		}
		g_strlcpy(dst, v, n);
		break;
	}
	if (f)
		fclose(f);
}

static int same_target(const char *a, const char *b)
{
	char ra[PATH_MAX], rb[PATH_MAX];
	return realpath(a, ra) && realpath(b, rb) && !strcmp(ra, rb);
}

static void read_generation(void)
{
	char link[64], path[128];
	ssize_t n = readlink("/nix/var/nix/profiles/system", link, sizeof link - 1);
	int gen;
	struct stat s;
	generation[0] = '\0';
	if (n <= 0)
		return;
	link[n] = '\0';
	if (sscanf(link, "system-%d-link", &gen) != 1)
		return;
	snprintf(path, sizeof path, "/nix/var/nix/profiles/%s", link);
	char when[32] = "";
	if (lstat(path, &s) == 0)
		strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&s.st_mtime));
	/* after `nixos-rebuild boot` the profile is ahead of what is running */
	int running = same_target(path, "/run/current-system");
	snprintf(generation, sizeof generation, "%d, built %s%s", gen, when,
		 running ? "" : ", not running yet");
}

static void system_init(void)
{
	struct utsname u;
	if (uname(&u) == 0) {
		g_strlcpy(host, u.nodename, sizeof host);
		g_strlcpy(kernel, u.release, sizeof kernel);
	}
	g_strlcpy(user, g_get_user_name(), sizeof user);
	read_key("/etc/os-release", "PRETTY_NAME", '=', os, sizeof os);
	read_line("/run/current-system/nixos-version", version, sizeof version);
	read_key("/proc/cpuinfo", "model name", ':', cpu, sizeof cpu);
	read_generation();

	long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
	snprintf(memory, sizeof memory, "%.1fG", (double)pages * size / (1 << 30));

	static const char *boot_parts[] = {"kernel", "initrd", "kernel-modules"};
	for (size_t i = 0; i < G_N_ELEMENTS(boot_parts); i++) {
		char a[64], b[64];
		snprintf(a, sizeof a, "/run/booted-system/%s", boot_parts[i]);
		snprintf(b, sizeof b, "/run/current-system/%s", boot_parts[i]);
		if (!same_target(a, b))
			reboot_pending = 1;
	}

	/* the revision only lives inside the nixos-version script */
	gchar *out = NULL;
	gint code = 1;
	char *argv[] = {"nixos-version", "--configuration-revision", NULL};
	if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL,
			 NULL, &out, NULL, &code, NULL) &&
	    code == 0 && out)
		g_strlcpy(config_rev, g_strstrip(out), sizeof config_rev);
	g_free(out);
}

static void uptime(char *buf, size_t n)
{
	double up = 0;
	FILE *f = fopen("/proc/uptime", "r");
	if (f && fscanf(f, "%lf", &up) != 1)
		up = 0;
	if (f)
		fclose(f);
	long s = (long)up, d = s / 86400, h = s % 86400 / 3600, m = s % 3600 / 60;
	if (d)
		snprintf(buf, n, "%ldd %ldh %ldm", d, h, m);
	else if (h)
		snprintf(buf, n, "%ldh %ldm", h, m);
	else
		snprintf(buf, n, "%ldm", m);
}

static void system_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	(void)h;
	char buf[160];
	int vx = x + 12 * CHAR_W, vw = x + w - vx;

#define ROW(label, col, value)                                          \
	do {                                                            \
		ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, label);             \
		ui_text(cr, l, vx, y + 2 * PX, vw, col, value);               \
		y += LINE;                                               \
	} while (0)

	snprintf(buf, sizeof buf, "%s@%s", user, host);
	ROW("host", COL_FG0, buf);
	ROW("os", COL_FG0, os);
	ROW("version", COL_FG0, version);
	ROW("config", config_rev[0] ? COL_FG0 : COL_FG3,
	    config_rev[0] ? config_rev : "unknown, system.configurationRevision is unset");
	ROW("generation", COL_FG0, generation[0] ? generation : "unknown");
	snprintf(buf, sizeof buf, "%s%s", kernel, reboot_pending ? ", reboot pending" : "");
	ROW("kernel", reboot_pending ? COL_WARN : COL_FG0, buf);
	uptime(buf, sizeof buf);
	ROW("uptime", COL_FG0, buf);
	y += LINE / 2;
	ROW("cpu", COL_FG0, cpu);
	ROW("memory", COL_FG0, memory);
#undef ROW
}

const struct tab system_tab = {"system", system_init, system_draw, NULL, NULL};
