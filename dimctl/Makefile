# dimctl - fullscreen layer-shell dimmer (see README.md)
#
# Standalone: needs only wayland-client, wayland-scanner and the vendored
# protocol XMLs.  `make install` drops it in ~/.local/bin, which is where the
# bar applet expects to find it.

PREFIX      ?= $(HOME)/.local
BINDIR      ?= $(PREFIX)/bin
PROTO       := protocol
SCANNER     ?= wayland-scanner

# layer-shell references xdg_popup (get_popup), so xdg-shell has to be linked.
# Override XDG_XML if your wayland-protocols lives somewhere unusual.
XDG_XML ?= $(patsubst %/,%,$(shell pkg-config --variable=pkgdatadir wayland-protocols))/stable/xdg-shell/xdg-shell.xml

CFLAGS  += -O2 -Wall -Wextra $(shell pkg-config --cflags wayland-client)
LDLIBS  += $(shell pkg-config --libs wayland-client) -lm

# `probe` needs libdrm-dev and `dimmer` is the gamma path that cannot work on
# this hardware (kept for reference), so neither is a default goal.
all: dimctl

dimctl: dimctl.c wlr-layer-shell-unstable-v1-protocol.c \
        wlr-layer-shell-unstable-v1-client-protocol.h \
        xdg-shell-protocol.c xdg-shell-client-protocol.h
	$(CC) $(CFLAGS) -o $@ dimctl.c wlr-layer-shell-unstable-v1-protocol.c \
	      xdg-shell-protocol.c $(LDLIBS)

# The gamma-LUT attempt: builds fine, and the compositor answers "failed".
dimmer: dimmer.c wlr-gamma-control-unstable-v1-protocol.c \
        wlr-gamma-control-unstable-v1-client-protocol.h
	$(CC) $(CFLAGS) -o $@ dimmer.c wlr-gamma-control-unstable-v1-protocol.c $(LDLIBS)

# Report whether the DRM CRTCs expose a gamma LUT (they do not on vc4).
probe: probe2.c
	$(CC) -O2 -Wall -o $@ probe2.c $(shell pkg-config --cflags --libs libdrm)

%-client-protocol.h: $(PROTO)/%.xml
	$(SCANNER) client-header $< $@

%-protocol.c: $(PROTO)/%.xml
	$(SCANNER) private-code $< $@

xdg-shell-client-protocol.h: $(XDG_XML)
	$(SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_XML)
	$(SCANNER) private-code $< $@

install: dimctl
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 dimctl $(DESTDIR)$(BINDIR)/dimctl
	@echo "Installed $(DESTDIR)$(BINDIR)/dimctl"

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/dimctl

clean:
	rm -f dimctl dimmer probe *-protocol.h *-protocol.c

.PHONY: all install uninstall clean
