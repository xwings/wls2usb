# Windows agent, cross-compiled from WSL with MinGW-w64 (static, no runtime DLLs):
# wsl2usb-agent.exe (console) and wsl2usb-gui.exe (window) share the agent core.
MINGW   ?= x86_64-w64-mingw32-gcc
WINDRES ?= x86_64-w64-mingw32-windres
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
CORE     = agent.c session.c fastpath.c dev_emu.c dev_vbox.c dev_winusb.c
HDRS     = agent.h core.h device.h ../common/usbip_proto.h ../common/fastpath_proto.h
LIBS     = -lws2_32 -lcfgmgr32 -lwinusb

all: wsl2usb-agent.exe wsl2usb-gui.exe

wsl2usb-agent.exe: main.c $(CORE) $(HDRS)
	$(MINGW) $(CFLAGS) -static -o $@ main.c $(CORE) $(LIBS)

wsl2usb-gui.exe: gui.c gui-res.o $(CORE) $(HDRS)
	$(MINGW) $(CFLAGS) -static -mwindows -o $@ gui.c gui-res.o $(CORE) $(LIBS) -lcomctl32 -lcomputecore

gui-res.o: gui.rc gui.manifest
	$(WINDRES) -O coff -o $@ gui.rc

# test tool for test/gui-smoke.sh
test/guictl.exe: test/guictl.c
	$(MINGW) $(CFLAGS) -static -o $@ test/guictl.c

clean:
	rm -f wsl2usb-agent.exe wsl2usb-gui.exe gui-res.o test/guictl.exe

.PHONY: all clean
