CC      ?= cc
CFLAGS  ?= -O2 -Wall
WLR_XML  = /usr/share/wlr-protocols/unstable
XDG_XML  = /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
PKGS     = wayland-client wayland-cursor xkbcommon
GEN      = gen

all: wlscreencopy

$(GEN)/.stamp:
	mkdir -p $(GEN)
	wayland-scanner client-header $(XDG_XML) $(GEN)/xdg-shell-client-protocol.h
	wayland-scanner private-code  $(XDG_XML) $(GEN)/xdg-shell-protocol.c
	wayland-scanner client-header $(WLR_XML)/wlr-screencopy-unstable-v1.xml $(GEN)/wlr-screencopy-unstable-v1-client-protocol.h
	wayland-scanner private-code  $(WLR_XML)/wlr-screencopy-unstable-v1.xml $(GEN)/wlr-screencopy-unstable-v1-protocol.c
	wayland-scanner client-header $(WLR_XML)/wlr-layer-shell-unstable-v1.xml $(GEN)/wlr-layer-shell-unstable-v1-client-protocol.h
	wayland-scanner private-code  $(WLR_XML)/wlr-layer-shell-unstable-v1.xml $(GEN)/wlr-layer-shell-unstable-v1-protocol.c
	touch $@

wlscreencopy: wlscreencopy.c $(GEN)/.stamp
	$(CC) $(CFLAGS) -I$(GEN) -o $@ wlscreencopy.c $(GEN)/*-protocol.c `pkg-config --cflags --libs $(PKGS)`

install: wlscreencopy
	install -Dm755 wlscreencopy $(DESTDIR)/usr/local/bin/wlscreencopy

clean:
	rm -rf $(GEN) wlscreencopy

.PHONY: all install clean
