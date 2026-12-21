#ifndef XTALIA_H
#define XTALIA_H

#include <X11/Xlib.h>
#include <cairo/cairo.h>
#include <pango/pangocairo.h>

/* layout unit: 1 at Tessera Mono's native 16 px, 2 at the 2x strike */
#define PX (FONT_PX / 16)
#define PAD (8 * PX)
#define LINE (FONT_PX + 4 * PX)
#define CHAR_W (FONT_PX / 2) /* Tessera Mono cell is 1:2 */
#define BORDER 3 /* dunst frame_width, oxwm border width */

/* Coordinates passed to draw and click are window coordinates. */
struct tab {
	const char *name;
	void (*init)(void);
	void (*draw)(cairo_t *cr, PangoLayout *l, int x, int y, int w, int h);
	/* text is what the key types, "" for none */
	void (*key)(KeySym ks, unsigned state, const char *text);
	void (*click)(int x, int y, unsigned button);
};

extern const struct tab audio_tab, music_tab, network_tab, bluetooth_tab, calendar_tab,
	notifications_tab, power_tab, monitor_tab, services_tab, ports_tab, processes_tab, system_tab;

/* Brings a tab to the front, e.g. when a pairing request needs an answer. */
void ui_show(const struct tab *t);
/* Lets go of the keyboard and hides the window now, then quits the loop. */
void ui_close(void);
const struct tab *ui_current(void);

/* One-line message at the bottom of a tab. */
struct status {
	char msg[160];
	unsigned col;
};
void status_set(struct status *st, unsigned col, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

/* While set, every key goes to the current tab, Esc and q included. */
extern int ui_capture;

/* Schedules one repaint on the next idle turn of the main loop. */
void redraw(void);

void ui_rgb(cairo_t *cr, unsigned col);
void ui_rect(cairo_t *cr, int x, int y, int w, int h, unsigned col);
/* Scrolls a list of n rows showing vis so row i stays in view. Returns vis, at least 1. */
int ui_follow(int *scroll, int i, int n, int vis);
/* Draws one line, ellipsized to w pixels when w > 0. Returns its width. */
int ui_text(cairo_t *cr, PangoLayout *l, int x, int y, int w, unsigned col,
	    const char *s);

/* Centers a w by h window on the monitor under the pointer. */
void ui_place(Display *d, int w, int h, int *x, int *y);
/* Grabs the keyboard, and the pointer too unless pointer is None. 0 on failure. */
int ui_grab_input(Display *d, Window w, Cursor pointer);

/* xtalia grab: freeze the screen, pick a region, window or pixel, act on it. */
int grab_main(Display *d, PangoFontDescription *font, cairo_font_options_t *fo);
/* xtalia launch: pick an app or command by typing, run it. */
int launch_main(Display *d, PangoFontDescription *font, cairo_font_options_t *fo);

#endif
