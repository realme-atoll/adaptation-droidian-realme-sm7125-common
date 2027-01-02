CC ?= cc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
PROTO_XML := protocols/wlr-layer-shell-unstable-v1.xml

GEN_HDRS := wlr-layer-shell-unstable-v1-client-protocol.h
GEN_SRCS := wlr-layer-shell-unstable-v1-protocol.c

PKGS := wayland-client cairo libsystemd
CFLAGS ?= -O2 -Wall -Wextra -Werror
CFLAGS += $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PKGS)) -pthread -lm

.PHONY: all clean install install-cutout

all: sm7125-udfpsd sm7125-cutoutd

wlr-layer-shell-unstable-v1-client-protocol.h: $(PROTO_XML)
	$(WAYLAND_SCANNER) client-header $< $@

wlr-layer-shell-unstable-v1-protocol.c: $(PROTO_XML)
	$(WAYLAND_SCANNER) private-code $< $@

sm7125-udfpsd: sm7125-udfpsd.c $(GEN_HDRS) $(GEN_SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ sm7125-udfpsd.c $(GEN_SRCS) $(LDLIBS)

sm7125-cutoutd: sm7125-cutoutd.c $(GEN_HDRS) $(GEN_SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ sm7125-cutoutd.c $(GEN_SRCS) $(LDLIBS)

install: sm7125-udfpsd
	install -D -m 0755 sm7125-udfpsd $(DESTDIR)/usr/bin/sm7125-udfpsd

install-cutout: sm7125-cutoutd
	install -D -m 0755 sm7125-cutoutd $(DESTDIR)/usr/bin/sm7125-cutoutd

clean:
	rm -f sm7125-udfpsd sm7125-cutoutd $(GEN_HDRS) $(GEN_SRCS)
