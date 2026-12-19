PREFIX ?= /usr/local
# theme.h with FONT_* and COL_* defines; the flake sets this
THEME ?= theme.h

PKGS = x11 xinerama cairo pangocairo fontconfig glib-2.0 gio-unix-2.0 libpulse libpulse-mainloop-glib libical libmpdclient gdk-pixbuf-2.0
CFLAGS ?= -O2 -g
CFLAGS += -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -include $(THEME) \
	$(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm

SRC = $(wildcard src/*.c)
OBJ = $(SRC:.c=.o)

xtalia: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ): $(wildcard src/*.h) $(THEME)

install: xtalia
	install -Dm755 xtalia $(DESTDIR)$(PREFIX)/bin/xtalia

clean:
	rm -f xtalia $(OBJ)

.PHONY: install clean
