CC     ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11

all: wsl2usb usbbench fastpath/libusb-1.0.so.0 fasttest

wsl2usb: wsl2usb.c ../common/usbip_proto.h
	$(CC) $(CFLAGS) -o $@ wsl2usb.c

usbbench: usbbench.c
	$(CC) $(CFLAGS) -o $@ usbbench.c

# the fast path: a drop-in libusb (needs libusb-1.0-0-dev for its header).
# `wsl2usb up` makes it the system's libusb, so it must export every function
# the system's libusb does: a program that links one it lacks would not start.
SYSTEM_LIBUSB := $(shell $(CC) -print-file-name=libusb-1.0.so)
exports = nm -D --defined-only $(1) | awk '$$2 == "T" { print $$3 }' | sort
# `wsl2usb up <container>` copies it into containers, whose glibc can be older:
# it may need no glibc version newer than GLIBC_FLOOR (Ubuntu 18.04's). The
# versions come from its version needs, which the loader checks (older nm
# prints no versions); a name that is not a number, such as GLIBC_ABI_DT_RELR,
# sorts last and fails too.
GLIBC_FLOOR := 2.27
glibc_needed = readelf -V $(1) | sed -n 's/.*Name: GLIBC_\([^ ]*\) .*/\1/p' | sort -uV | tail -1

fastpath/libusb-1.0.so.0: fastusb.c ../common/fastpath_proto.h ../common/usbip_proto.h
	mkdir -p fastpath
	$(CC) $(CFLAGS) -fPIC -shared -pthread -Wl,-soname,libusb-1.0.so.0 -o $@.new fastusb.c
	@v=$$($(call glibc_needed,$@.new)); \
	if [ "$$(printf '%s\n' $$v $(GLIBC_FLOOR) | sort -V | tail -1)" != $(GLIBC_FLOOR) ]; then \
	    echo "fastusb.c needs GLIBC_$$v, containers may have only glibc $(GLIBC_FLOOR)"; rm -f $@.new; exit 1; fi
	$(call exports,$(SYSTEM_LIBUSB)) >$@.want
	$(call exports,$@.new) | comm -23 $@.want - >$@.missing
	@if [ ! -s $@.want ]; then echo "cannot read the exports of $(SYSTEM_LIBUSB) (libusb-1.0-0-dev)"; \
	    rm -f $@.new $@.want $@.missing; exit 1; fi
	@if [ -s $@.missing ]; then echo "fastusb.c must export every function of $(SYSTEM_LIBUSB); missing:"; \
	    cat $@.missing; rm -f $@.new $@.want $@.missing; exit 1; fi
	rm -f $@.want $@.missing
	mv $@.new $@

fasttest: fasttest.c
	$(CC) $(CFLAGS) -pthread -o $@ fasttest.c -lusb-1.0

clean:
	rm -rf wsl2usb usbbench fasttest fastpath

.PHONY: all clean
