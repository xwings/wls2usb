# wsl2usb: USB devices from Windows into WSL2 over Hyper-V sockets.
all:
	$(MAKE) -C agent
	$(MAKE) -C linux

# patched usbip-core / vhci-hcd for the running WSL kernel
modules:
	kernel/build-modules.sh

clean:
	$(MAKE) -C agent clean
	$(MAKE) -C linux clean

.PHONY: all modules clean
