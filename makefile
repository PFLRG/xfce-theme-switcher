# theme-switcher
#   make                 XFCE build: SNI tray + libwnck tracking
#   make USE_I3=1        i3 build: XEmbed tray + i3ipc tracking (wnck fallback)
#   make USE_KVANTUM=1   add Qt5/6 Kvantum layer (combine with USE_I3 as needed)
#
# Deps (pkg-config names): gtk+-3.0 libxfconf-0 gio-2.0 libwnck-3.0
#   default build additionally: ayatana-appindicator3-0.1
#   USE_I3=1 additionally:    i3ipc-glib-1.0

PREFIX      ?= /usr/local
BINDIR      ?= $(PREFIX)/bin
CC          ?= cc
CFLAGS      ?= -O2 -Wall -Wextra
USE_I3      ?= 0
USE_KVANTUM ?= 0

PKGS := gtk+-3.0 libxfconf-0 gio-2.0 libwnck-3.0
DEFS :=

ifeq ($(USE_I3),1)
PKGS += i3ipc-glib-1.0
DEFS += -DUSE_I3
else
PKGS += ayatana-appindicator3-0.1
endif

ifeq ($(USE_KVANTUM),1)
DEFS += -DUSE_KVANTUM
endif

CFLAGS += $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS))

theme-switcher: theme-switcher.c
	$(CC) $(CFLAGS) $(DEFS) -o $@ $< $(LDLIBS)

install: theme-switcher
	install -Dm755 theme-switcher $(DESTDIR)$(BINDIR)/theme-switcher

install-autostart: install
	install -d $(HOME)/.config/autostart
	printf '[Desktop Entry]\nType=Application\nName=Theme Switcher\nExec=$(BINDIR)/theme-switcher\nX-GNOME-Autostart-enabled=true\n' \
	  > $(HOME)/.config/autostart/theme-switcher.desktop

clean:
	rm -f theme-switcher

.PHONY: install install-autostart clean