CFLAGS = -D_GNU_SOURCE -O2 -g0 -Wall -Wno-unused-parameter -fPIE -I.
LDFLAGS = -pie -Wl,--build-id -Wl,-z,max-page-size=16384
P = /usr/share/wayland-protocols
BIN = $(DESTDIR)/usr/lib/linuxios

PYTHON = $(notdir $(wildcard /usr/bin/python3.[0-9]*[0-9]))

all: lxdisplay lxinput lxstage lxfront lxaudio $(PYTHON)

%-server-protocol.h: ; wayland-scanner server-header $(XML_$*) $@
%-client-protocol.h: ; wayland-scanner client-header $(XML_$*) $@
%-protocol.c: ; wayland-scanner private-code $(XML_$*) $@
XML_xdg-shell = $(P)/stable/xdg-shell/xdg-shell.xml
XML_presentation-time = $(P)/stable/presentation-time/presentation-time.xml
XML_input-method-unstable-v1 = $(P)/unstable/input-method/input-method-unstable-v1.xml
XML_xdg-output-unstable-v1 = $(P)/unstable/xdg-output/xdg-output-unstable-v1.xml
.PRECIOUS: %-protocol.c %-server-protocol.h %-client-protocol.h

lxdisplay: lxdisplay.c xdg-shell-protocol.c presentation-time-protocol.c | xdg-shell-server-protocol.h presentation-time-server-protocol.h
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) -lwayland-server -lxkbcommon -lm
lxinput: lxinput.c input-method-unstable-v1-protocol.c xdg-output-unstable-v1-protocol.c | input-method-unstable-v1-client-protocol.h xdg-output-unstable-v1-client-protocol.h
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) -lwayland-client
lxstage lxfront lxaudio: %: %.c
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)
$(PYTHON): python.c
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) -l:lib$@.so.1.0

install: all
	install -D $(PYTHON) $(DESTDIR)/usr/bin/$(PYTHON)
	install -d $(BIN)
	install lxdisplay lxinput lxstage lxfront lxaudio $(BIN)
	$(MAKE) -C setup install
	$(MAKE) -C touch install
	$(MAKE) -C vulkan install
