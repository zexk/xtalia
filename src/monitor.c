#include <glob.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>

#include <glib.h>

#include "xtalia.h"

#define HIST 60
#define BAR_W (120 * PX)
#define MAXT 6

enum { S_CPU, S_RAM, S_GPU, S_RX, S_TX, NSERIES };

static double hist[NSERIES][HIST]; /* ring buffers, newest at head */
static int head;
static unsigned long long cpu_busy, cpu_total;
static unsigned long long net_rx, net_tx;
static double ram_used, ram_total, swap_used, swap_total;
static double vram_used, vram_total, disk_used, disk_total;
static int have_gpu;
static char gpu_dir[128];
static struct {
	char label[16];
	char path[160];
	int c; /* degrees */
} temps[MAXT];
static int ntemps;

static int read_ull(const char *path, unsigned long long *v)
{
	FILE *f = fopen(path, "r");
	int ok = f && fscanf(f, "%llu", v) == 1;
	if (f)
		fclose(f);
	return ok;
}

static void sample_cpu(void)
{
	unsigned long long u, n, s, idle, io, irq, sirq, steal;
	FILE *f = fopen("/proc/stat", "r");
	if (!f)
		return;
	if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &s, &idle, &io, &irq,
		   &sirq, &steal) == 8) {
		unsigned long long busy = u + n + s + irq + sirq + steal, total = busy + idle + io;
		if (total > cpu_total)
			hist[S_CPU][head] = 100.0 * (busy - cpu_busy) / (total - cpu_total);
		cpu_busy = busy;
		cpu_total = total;
	}
	fclose(f);
}

static void sample_mem(void)
{
	char key[32];
	unsigned long long kb, total = 0, avail = 0, stotal = 0, sfree = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f)
		return;
	while (fscanf(f, "%31s %llu kB\n", key, &kb) == 2) {
		if (!strcmp(key, "MemTotal:"))
			total = kb;
		else if (!strcmp(key, "MemAvailable:"))
			avail = kb;
		else if (!strcmp(key, "SwapTotal:"))
			stotal = kb;
		else if (!strcmp(key, "SwapFree:"))
			sfree = kb;
	}
	fclose(f);
	ram_total = total * 1024.0;
	ram_used = (total - avail) * 1024.0;
	swap_total = stotal * 1024.0;
	swap_used = (stotal - sfree) * 1024.0;
	hist[S_RAM][head] = total ? 100.0 * (total - avail) / total : 0;
}

static void sample_gpu(void)
{
	char p[192];
	unsigned long long busy, used, total;
	snprintf(p, sizeof p, "%s/gpu_busy_percent", gpu_dir);
	if (!have_gpu || !read_ull(p, &busy))
		return;
	hist[S_GPU][head] = busy;
	snprintf(p, sizeof p, "%s/mem_info_vram_used", gpu_dir);
	if (read_ull(p, &used))
		vram_used = used;
	snprintf(p, sizeof p, "%s/mem_info_vram_total", gpu_dir);
	if (read_ull(p, &total))
		vram_total = total;
}

/* physical interfaces only: they have a device link, bridges and veths don't */
static void sample_net(void)
{
	char line[256], name[32];
	unsigned long long rx, tx, sum_rx = 0, sum_tx = 0;
	FILE *f = fopen("/proc/net/dev", "r");
	if (!f)
		return;
	while (fgets(line, sizeof line, f)) {
		char *colon = strchr(line, ':');
		if (!colon)
			continue;
		*colon = ' ';
		if (sscanf(line, "%31s %llu %*u %*u %*u %*u %*u %*u %*u %llu", name, &rx, &tx) != 3)
			continue;
		char dev[96];
		snprintf(dev, sizeof dev, "/sys/class/net/%s/device", name);
		if (!g_file_test(dev, G_FILE_TEST_EXISTS))
			continue;
		sum_rx += rx;
		sum_tx += tx;
	}
	fclose(f);
	if (net_rx || net_tx) {
		hist[S_RX][head] = sum_rx >= net_rx ? sum_rx - net_rx : 0;
		hist[S_TX][head] = sum_tx >= net_tx ? sum_tx - net_tx : 0;
	}
	net_rx = sum_rx;
	net_tx = sum_tx;
}

static void sample_temps(void)
{
	for (int i = 0; i < ntemps; i++) {
		unsigned long long m;
		if (read_ull(temps[i].path, &m))
			temps[i].c = (int)(m / 1000);
	}
}

static void sample_disk(void)
{
	struct statvfs s;
	if (statvfs("/", &s) == 0) {
		disk_total = (double)s.f_blocks * s.f_frsize;
		disk_used = (double)(s.f_blocks - s.f_bfree) * s.f_frsize; /* as df counts it */
	}
}

static gboolean tick(gpointer u)
{
	(void)u;
	head = (head + 1) % HIST;
	sample_cpu();
	sample_mem();
	sample_gpu();
	sample_net();
	sample_temps();
	sample_disk();
	if (ui_current() == &monitor_tab)
		redraw();
	return G_SOURCE_CONTINUE;
}

static void find_sensors(void)
{
	glob_t g;
	if (glob("/sys/class/drm/card*/device/gpu_busy_percent", 0, NULL, &g) == 0) {
		g_strlcpy(gpu_dir, g.gl_pathv[0], sizeof gpu_dir);
		*strrchr(gpu_dir, '/') = '\0';
		have_gpu = 1;
		globfree(&g);
	}
	if (glob("/sys/class/hwmon/hwmon*/temp1_input", 0, NULL, &g) != 0)
		return;
	for (size_t i = 0; i < g.gl_pathc && ntemps < MAXT; i++) {
		char name_path[160], name[32] = "";
		g_strlcpy(name_path, g.gl_pathv[i], sizeof name_path);
		strcpy(strrchr(name_path, '/'), "/name");
		FILE *f = fopen(name_path, "r");
		if (!f || fscanf(f, "%31s", name) != 1) {
			if (f)
				fclose(f);
			continue;
		}
		fclose(f);
		/* board sensors (acpitz, wmi) are noise next to these */
		const char *label = !strcmp(name, "k10temp") || !strcmp(name, "coretemp") ? "cpu"
				    : !strcmp(name, "amdgpu")                       ? "gpu"
				    : !strcmp(name, "nvme")                         ? "nvme"
									      : NULL;
		if (!label)
			continue;
		g_strlcpy(temps[ntemps].label, label, sizeof temps[ntemps].label);
		g_strlcpy(temps[ntemps].path, g.gl_pathv[i], sizeof temps[ntemps].path);
		ntemps++;
	}
	globfree(&g);
}

static void monitor_init(void)
{
	find_sensors();
	tick(NULL); /* prime the counters so the first real tick has a delta */
	g_timeout_add_seconds(1, tick, NULL);
}

static void human(char *buf, size_t n, double v)
{
	const char *u = "KMGT";
	int i = -1;
	while (v >= 1024 && i < 3) {
		v /= 1024;
		i++;
	}
	if (i < 0)
		snprintf(buf, n, "%.0fB", v);
	else
		snprintf(buf, n, v < 10 ? "%.1f%c" : "%.0f%c", v, u[i]);
}

static void bar(cairo_t *cr, int x, int y, double pct)
{
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	ui_rect(cr, x, y + LINE / 2 - 2 * PX, BAR_W, 4 * PX, COL_BG3);
	ui_rect(cr, x, y + LINE / 2 - 2 * PX, (int)(BAR_W * pct / 100), 4 * PX,
		pct >= 90 ? COL_WARN : COL_IRIS);
}

/* Oldest sample on the left. max <= 0 scales to the series' own peak. */
static void graph(cairo_t *cr, int x, int y, int w, int s, double max, unsigned col)
{
	int bw = w / HIST, gh = LINE - 4 * PX;
	if (max <= 0)
		for (int i = 0; i < HIST; i++)
			if (hist[s][i] > max)
				max = hist[s][i];
	ui_rect(cr, x, y + 2 * PX, bw * HIST, gh, COL_BG2);
	if (max <= 0)
		return;
	for (int i = 0; i < HIST; i++) {
		double v = hist[s][(head + 1 + i) % HIST];
		int bh = (int)(gh * (v > max ? 1 : v / max) + 0.5);
		if (bh)
			ui_rect(cr, x + i * bw, y + 2 * PX + gh - bh, bw - PX, bh, col);
	}
}

static void monitor_draw(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h)
{
	(void)h;
	char buf[96], a[16], b[16];
	int val_x = x + 7 * CHAR_W, bar_x = val_x + 18 * CHAR_W, gr_x = bar_x + BAR_W + 2 * PAD;
	int gr_w = x + w - gr_x;

#define ROW(label) ui_text(cr, l, x, y + 2 * PX, 0, COL_FG2, label)
	ROW("cpu");
	snprintf(buf, sizeof buf, "%3.0f%%", hist[S_CPU][head]);
	ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
	bar(cr, bar_x, y, hist[S_CPU][head]);
	graph(cr, gr_x, y, gr_w, S_CPU, 100, COL_IRIS);
	y += LINE;

	ROW("ram");
	human(a, sizeof a, ram_used);
	human(b, sizeof b, ram_total);
	snprintf(buf, sizeof buf, "%s / %s", a, b);
	ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
	bar(cr, bar_x, y, hist[S_RAM][head]);
	graph(cr, gr_x, y, gr_w, S_RAM, 100, COL_IRIS);
	y += LINE;

	ROW("swap");
	human(a, sizeof a, swap_used);
	human(b, sizeof b, swap_total);
	snprintf(buf, sizeof buf, "%s / %s", a, b);
	ui_text(cr, l, val_x, y + 2 * PX, 0, swap_total ? COL_FG0 : COL_FG3, swap_total ? buf : "none");
	if (swap_total)
		bar(cr, bar_x, y, 100 * swap_used / swap_total);
	y += LINE;

	if (have_gpu) {
		ROW("gpu");
		snprintf(buf, sizeof buf, "%3.0f%%", hist[S_GPU][head]);
		ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
		bar(cr, bar_x, y, hist[S_GPU][head]);
		graph(cr, gr_x, y, gr_w, S_GPU, 100, COL_IRIS);
		y += LINE;
		ROW("vram");
		human(a, sizeof a, vram_used);
		human(b, sizeof b, vram_total);
		snprintf(buf, sizeof buf, "%s / %s", a, b);
		ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
		if (vram_total)
			bar(cr, bar_x, y, 100 * vram_used / vram_total);
		y += LINE;
	}

	ROW("disk");
	human(a, sizeof a, disk_used);
	human(b, sizeof b, disk_total);
	snprintf(buf, sizeof buf, "%s / %s", a, b);
	ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
	if (disk_total)
		bar(cr, bar_x, y, 100 * disk_used / disk_total);
	y += LINE + LINE / 2;

	ROW("down");
	human(a, sizeof a, hist[S_RX][head]);
	snprintf(buf, sizeof buf, "%s/s", a);
	ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
	graph(cr, bar_x, y, x + w - bar_x, S_RX, 0, COL_IRIS);
	y += LINE;
	ROW("up");
	human(a, sizeof a, hist[S_TX][head]);
	snprintf(buf, sizeof buf, "%s/s", a);
	ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG0, buf);
	graph(cr, bar_x, y, x + w - bar_x, S_TX, 0, COL_MAUVE);
	y += LINE + LINE / 2;

	ROW("temps");
	int tx = val_x;
	for (int i = 0; i < ntemps; i++) {
		snprintf(buf, sizeof buf, "%.15s %d°", temps[i].label, temps[i].c);
		tx += ui_text(cr, l, tx, y + 2 * PX, 0, temps[i].c >= 85 ? COL_WARN : COL_FG0, buf) + 3 * CHAR_W;
	}
	if (!ntemps)
		ui_text(cr, l, val_x, y + 2 * PX, 0, COL_FG3, "no sensors");
#undef ROW
}

const struct tab monitor_tab = {"monitor", monitor_init, monitor_draw, NULL, NULL};
