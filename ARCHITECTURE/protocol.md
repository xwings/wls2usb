---
eatmycode_version: "1.2.0"
---

# USB/IP protocol

## Goal

Owns the wire contract between the Windows agent and WSL:
`common/usbip_proto.h`, the USB/IP operation and URB phases as in Linux
`Documentation/usb/usbip_protocol.rst`, plus the vsock port. Not owned: how
either side acts on the messages ([agent core](agent-core.md),
[WSL tools](linux-tools.md)); the kernel's own copy of the URB-phase format
(`vhci_hcd`, see [kernel patch](kernel-patch.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done`: both sides build against it and interoperate with stock `vhci_hcd`
(emulated device and B210 sessions, `README.md`).

## Code Structure

| File | Role |
| ---- | ---- |
| `common/usbip_proto.h` | Opcodes, URB commands, speeds, vsock port, packed wire structs, size asserts. |

## Language and Conventions

C11 header compiled by both MinGW-w64 and Linux gcc. Structs are wire layout
under `#pragma pack(1)`; every multi-byte field is big-endian on the wire and
converted at the edges, never inside the structs (`common/usbip_proto.h:1-5`).

## Design and Invariants

- Protocol version `0x0111` (`common/usbip_proto.h:11`).
- Operation phase: `OP_REQ_DEVLIST`/`OP_REP_DEVLIST` and
  `OP_REQ_IMPORT`/`OP_REP_IMPORT` (`common/usbip_proto.h:14-17`); the import
  request carries a 32-byte bus ID. The agent also accepts
  `OP_REQ_FASTPATH` (`0x80F0`, outside the USB/IP range) on the same port;
  its format and everything after it belong to the
  [fast path](fastpath.md) (`common/fastpath_proto.h`).
- URB phase (`CMD_SUBMIT`, `CMD_UNLINK`, `RET_SUBMIT`, `RET_UNLINK`) is parsed
  by the Linux kernel's `vhci_hcd`, so its layout cannot change.
- Speeds are Linux `enum usb_device_speed`; `vhci_hcd` accepts LOW..SUPER,
  not SUPER_PLUS (`common/usbip_proto.h:29-33`).
- vsock port 3240 maps to Hyper-V service GUID
  `00000CA8-FACB-11E6-BD58-64006A7986D3` (`common/usbip_proto.h:35`).
- Sizes are pinned with `_Static_assert` (`common/usbip_proto.h:122-126`):
  `op_common` 8, `usbip_usb_device` 312, `usbip_usb_interface` 4,
  `usbip_header` 48, ISO descriptor 16 bytes.

## Key Types and Entry Points

1. `struct op_common` (`common/usbip_proto.h:39`): every operation-phase
   message header.
2. `struct usbip_usb_device` (`common/usbip_proto.h:45`): device record in
   list and import replies.
3. `struct usbip_header` (`common/usbip_proto.h:102`): URB-phase header.
4. `struct usbip_iso_packet_descriptor` (`common/usbip_proto.h:113`).
5. `WSL2USB_VSOCK_PORT` (`common/usbip_proto.h:35`).

## Interactions

- [Agent core](agent-core.md): `agent/agent.c` (operation phase) and
  `agent/session.c` (URB phase) encode and decode.
- [WSL tools](linux-tools.md): `linux/wsl2usb.c` speaks the operation phase,
  then hands the socket to `vhci_hcd`.
- Integration test: any emulated-device attach plus `linux/usbbench`
  exercises both phases end to end.

## How to Test

```sh
make                                     # both sides compile; asserts hold
```

Then the emulated-device run in [agent core](agent-core.md) How to Test.

## Review and Refactor Guide

- A layout change must keep the `_Static_assert`s true or update them, and
  rebuild both sides together; URB-phase structs must stay identical to the
  kernel's.
- Changing the port changes the Hyper-V service GUID; `wsl2usb --port` and
  the console agent's `--port` must agree. The GUI always uses the default
  (`agent/gui.c:509`).

## Open Gaps / Roadmap

None known.
