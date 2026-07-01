# ms9133d - userspace display driver for the MacroSilicon MS9133
#
#   make              build the daemon (needs the evdi submodule library, see README)
#   make install      install for the current user (~/.local/bin + systemd user unit)
#   sudo make install-system   udev rule + evdi module autoload configs
#
EVDI ?= $(CURDIR)/evdi
PREFIX ?= $(HOME)/.local

CC ?= gcc
CFLAGS += -O3 -Wall -Wextra -std=gnu11 -pthread -I$(EVDI)/library \
	  $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LDFLAGS += -pthread -L$(EVDI)/library -Wl,-rpath,$(abspath $(EVDI)/library)
LDLIBS += -levdi $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)

OBJS = src/main.o src/ms9133_usb.o src/convert.o

ms9133d: libevdi $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

libevdi:
	$(MAKE) -C $(EVDI)/library

src/main.o: src/ms9133_usb.h src/convert.h
src/ms9133_usb.o: src/ms9133_usb.h
src/convert.o: src/convert.h

install: ms9133d
	install -Dm755 ms9133d $(PREFIX)/bin/ms9133d
	install -Dm644 dist/ms9133d.service \
		$(HOME)/.config/systemd/user/ms9133d.service
	systemctl --user daemon-reload
	@echo "Enable with: systemctl --user enable --now ms9133d"

install-system:
	install -Dm644 dist/99-ms9133.rules /etc/udev/rules.d/99-ms9133.rules
	install -Dm644 dist/evdi-load.conf /etc/modules-load.d/evdi.conf
	install -Dm644 dist/evdi-options.conf /etc/modprobe.d/evdi.conf
	udevadm control --reload
	@echo "evdi kernel module: sudo make -C evdi/module install_dkms"

uninstall:
	rm -f $(PREFIX)/bin/ms9133d \
	      $(HOME)/.config/systemd/user/ms9133d.service

clean:
	rm -f ms9133d $(OBJS)

.PHONY: libevdi install install-system uninstall clean
