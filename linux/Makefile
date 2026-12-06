CC     ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11

all: wsl2usb usbbench fastpath/libusb-1.0.so.0 fasttest

wsl2usb: wsl2usb.c ../common/usbip_proto.h
	$(CC) $(CFLAGS) -o $@ wsl2usb.c

usbbench: usbbench.c
	$(CC) $(CFLAGS) -o $@ usbbench.c

# the fast path: a drop-in libusb (needs libusb-1.0-0-dev for its header)
fastpath/libusb-1.0.so.0: fastusb.c ../common/fastpath_proto.h ../common/usbip_proto.h
	mkdir -p fastpath
	$(CC) $(CFLAGS) -fPIC -shared -pthread -Wl,-soname,libusb-1.0.so.0 -o $@ fastusb.c

fasttest: fasttest.c
	$(CC) $(CFLAGS) -o $@ fasttest.c -lusb-1.0

clean:
	rm -rf wsl2usb usbbench fasttest fastpath

.PHONY: all clean
