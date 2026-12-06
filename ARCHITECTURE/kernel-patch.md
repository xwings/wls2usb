---
eatmycode_version: "1.2.0"
---

# Kernel patch

## Goal

Owns the WSL kernel side: a one-function patch to `usbip-core` so
`usbip_recv()` works on `AF_VSOCK` sockets, and the script that builds
patched `usbip-core.ko` and `vhci-hcd.ko` for the running WSL kernel. Not
owned: the stock `vhci_hcd` logic, the WSL tools that use it
([WSL tools](linux-tools.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done` for 6.6.87.2-microsoft-standard-WSL2: built, loaded and used by every
session (`README.md`; loaded again 2026-12-06, marker reads `1`).

## Code Structure

| File | Role |
| ---- | ---- |
| `kernel/usbip-vsock.patch` | Drops `MSG_WAITALL` on vsock in `usbip_recv()`; adds the `wsl2usb_vsock` marker parameter. |
| `kernel/build-modules.sh` | Downloads the matching WSL kernel source, configures from `/proc/config.gz`, rebuilds `Module.symvers`, builds the patched modules. |

## Language and Conventions

Kernel C (patch against `drivers/usb/usbip/usbip_common.c`, applied with
`patch -p4` inside a copy of `drivers/usb/usbip`); bash with
`set -euo pipefail`.

## Design and Invariants

- hv_sock refuses `MSG_WAITALL` reads above its 16 KiB receive high-water
  mark with `-ENOMEM`; the existing loop already handles short reads, so the
  patch passes no flags on vsock only (`kernel/usbip-vsock.patch`).
- The marker parameter `wsl2usb_vsock=1` lets user space check the patched
  module is loaded (`linux/wsl2usb.c:32`).
- Module versions: the running kernel does not expose symbol CRCs, so the
  script rebuilds `Module.symvers` from the CRCs stock modules import,
  excluding symbols the USB/IP modules themselves export
  (`kernel/build-modules.sh:54-81`).
- Output goes to `build/kernel/out/<uname -r>/`; vermagic must match the
  running kernel exactly or the script fails (`kernel/build-modules.sh:91-100`).
- `CC` defaults to `gcc-12` when present (`kernel/build-modules.sh:22`).

## Key Types and Entry Points

1. `usbip_recv()` change (`kernel/usbip-vsock.patch`).
2. `kernel/build-modules.sh` (also `make modules`).

## Interactions

- [WSL tools](linux-tools.md): `wsl2usb attach` requires the marker and
  writes to `vhci_hcd`'s sysfs files.
- [USB/IP protocol](protocol.md): `vhci_hcd` parses the URB phase.

## How to Test

```sh
make modules                     # "[build-modules] done: build/kernel/out/<release>", then both .ko files
sudo modprobe usbcore
sudo insmod build/kernel/out/$(uname -r)/usbip-core.ko
sudo insmod build/kernel/out/$(uname -r)/vhci-hcd.ko
cat /sys/module/usbip_core/parameters/wsl2usb_vsock   # 1
```

Then the emulated-device run in [agent core](agent-core.md) with
`linux/usbbench` (16 KiB URBs exercise the large-read path).

## Review and Refactor Guide

- Rerun the build after every WSL kernel update; a new kernel release may
  need the patch rebased (it applies to 6.6.87.2).
- Keep the change limited to vsock sockets so TCP USB/IP keeps stock
  behavior.

## Open Gaps / Roadmap

- Only 6.6.87.2 has been built and tested.
