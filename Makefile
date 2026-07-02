PKG_CONFIG ?= pkg-config

PREFIX ?= $(shell $(PKG_CONFIG) --variable=prefix libxfce4panel-2.0 2>/dev/null || printf /usr)
LIBDIR ?= $(shell $(PKG_CONFIG) --variable=libdir libxfce4panel-2.0 2>/dev/null || printf '%s/lib' '$(PREFIX)')
DATADIR ?= $(PREFIX)/share
PLUGIN_DIR ?= $(LIBDIR)/xfce4/panel/plugins
DESKTOP_DIR ?= $(DATADIR)/xfce4/panel/plugins

CC ?= cc

MODULE = libcodexusage.so
SOURCES = src/codexusage.c
PACKAGES = gtk+-3.0 libxfce4panel-2.0 libxfce4ui-2 libxfce4util-1.0 json-glib-1.0 libsoup-3.0

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -fPIC $(shell $(PKG_CONFIG) --cflags $(PACKAGES) 2>/dev/null)
LDFLAGS += -shared
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES) 2>/dev/null)

.PHONY: all clean install uninstall check-deps

all: check-deps $(MODULE)

check-deps:
	$(PKG_CONFIG) --exists $(PACKAGES)

$(MODULE): $(SOURCES)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

install: all
	install -d $(DESTDIR)$(PLUGIN_DIR)
	install -d $(DESTDIR)$(DESKTOP_DIR)
	install -m 755 $(MODULE) $(DESTDIR)$(PLUGIN_DIR)/$(MODULE)
	install -m 644 data/codexusage.desktop $(DESTDIR)$(DESKTOP_DIR)/codexusage.desktop

uninstall:
	rm -f $(DESTDIR)$(PLUGIN_DIR)/$(MODULE)
	rm -f $(DESTDIR)$(DESKTOP_DIR)/codexusage.desktop

clean:
	rm -f $(MODULE)
