---
eatmycode_version: "1.2.0"
---

# WSL tools

## Goal

Owns the WSL-side user space: `linux/wsl2usb` (list devices the agent offers,
attach one by handing the connected vsock socket to `vhci_hcd`, detach,
status, and `fastpath`, which mounts WSLg's shared-memory share for the fast
path), `linux/autoattach.sh` (keep attaching offered devices, e.g. across a
B210's re-enumeration), and `linux/usbbench` (latency and throughput through
usbfs). The drop-in libusb and `fasttest` belong to the
[fast path](fastpath.md), though `linux/Makefile` builds them. Not owned: the kernel modules ([kernel patch](kernel-patch.md)), the
Windows agent ([agent core](agent-core.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done` for `wsl2usb` and `usbbench` (verified with the emulated device and a
B210, `README.md`; re-run 2026-12-06). `autoattach.sh` following a B210
through its firmware re-enumeration is written but not yet tested on hardware
(`README.md` Status).

## Code Structure

| File | Role |
| ---- | ---- |
| `linux/wsl2usb.c` | `list`, `attach`, `detach`, `status`, `fastpath`; `--port`. |
| `linux/autoattach.sh` | Polls `wsl2usb list` every 0.3 s and attaches matching devices. |
| `linux/usbbench.c` | usbfs latency and bulk throughput benchmark (defaults to `1209:0001`, EP1). |
| `linux/Makefile` | Builds `wsl2usb`, `usbbench`, and the fast path's `fastpath/libusb-1.0.so.0` and `fasttest`. |

## Language and Conventions

C (gnu11) with `-Wall -Wextra` (`linux/Makefile:2`), bash with `set -u`.
Errors go to stderr with a non-zero exit; `attach` and `detach` need root.

## Design and Invariants

- Connects to vsock CID 2 (host) on port 3240 with 128 KiB socket buffers,
  which the kernel doubles to the hv_sock maximum (`linux/wsl2usb.c:65-86`).
- `attach` refuses unless `/sys/module/usbip_core/parameters/wsl2usb_vsock`
  reads `1` (the patched module), because stock `usbip-core` fails large
  reads on vsock (`linux/wsl2usb.c:32`, `linux/wsl2usb.c:185-194`).
- After a successful import it writes `"port fd devid speed"` to
  `/sys/devices/platform/vhci_hcd.0/attach` and closes its descriptor; the
  kernel keeps the socket. It picks the first free port on the hub matching
  the speed and retries on `EBUSY` (`linux/wsl2usb.c:148-171`,
  `linux/wsl2usb.c:224-240`).
- `/run/wsl2usb/port<N>` records what was attached for `status`
  (`linux/wsl2usb.c:242-250`); it is informational and may go stale.
- `autoattach.sh` skips `emu-*` and backs off 3 s after a failed attach so a
  device is not cycled repeatedly (`linux/autoattach.sh:24-40`).
- `fastpath` (root) mounts the `wslg` virtio-fs tag at `/mnt/wsl2usb-shm`
  with `dax=always` unless it is mounted already, then prints the
  `LD_LIBRARY_PATH` for the drop-in libusb next to the binary
  (`linux/wsl2usb.c:310-344`). The share exists while WSL GUI apps are
  enabled.

## Key Types and Entry Points

1. `cmd_list` (`linux/wsl2usb.c:115`): prints `BUSID VID:PID SPEED PATH`.
2. `cmd_attach` (`linux/wsl2usb.c:173`): import plus vhci handoff; prints
   `attached <busid> (...) on vhci port N`.
3. `cmd_detach` / `cmd_status` / `cmd_fastpath` (`linux/wsl2usb.c:256`,
   `linux/wsl2usb.c:273`, `linux/wsl2usb.c:310`).
4. `free_port` (`linux/wsl2usb.c:148`): vhci port choice by speed.
5. `autoattach.sh` options `--match REGEX --once --timeout S`
   (`linux/autoattach.sh:5`).
6. `usbbench` options `--dev --ep --size --depth --secs`
   (`linux/usbbench.c:6`).

## Interactions

- [USB/IP protocol](protocol.md): operation phase over vsock.
- [Agent core](agent-core.md) or [Windows GUI](gui.md) on the other end;
  `autoattach.sh` attaches whatever they offer.
- [Kernel patch](kernel-patch.md): `vhci_hcd` and the marker parameter.
- [Fast path](fastpath.md): `wsl2usb fastpath` prepares its shared memory.

## How to Test

```sh
make -C linux
./linux/wsl2usb list            # needs a running agent; prints a header row
sudo ./linux/wsl2usb attach emu-1 && sudo ./linux/usbbench
./linux/wsl2usb status          # "port N ss emu-1 1209:0001"
sudo ./linux/wsl2usb fastpath   # "WSLg's shared memory is mounted at /mnt/wsl2usb-shm ..."
```

Gaps: no tests for argument parsing or `free_port`; `autoattach.sh` untested
across a real re-enumeration.

## Review and Refactor Guide

- Attach changes: keep the marker check and the `EBUSY` retry; verify with the
  emulated device.
- `autoattach.sh` lists every 0.3 s and each list makes the agent query every
  USB device on Windows (see the root Roadmap proposal).

## Open Gaps / Roadmap

- `autoattach.sh` across the B210 firmware re-enumeration: not yet tested on
  hardware.
