---
eatmycode_version: "1.2.0"
---

# Fast path

## Goal

Owns the libusb fast path. WSL programs that use libusb (UHD for the B210
first) talk to USB devices on Windows through shared memory instead of
usbfs, `vhci_hcd` and USB/IP. The pieces:

- a drop-in `libusb-1.0.so.0` for WSL;
- the shared-section protocol;
- the agent's fast-path server;
- a WinUSB backend that drives a device on its own Windows driver without
  capturing it;
- the libusb conformance and speed test.

Not owned: the USB/IP path ([agent core](agent-core.md),
[WSL tools](linux-tools.md)), the shared-memory mechanism itself
([bench](bench.md) documents it), the allowlist and attach table
([agent core](agent-core.md)). The root Roadmap's shared-memory transport
proposal is implemented here for libusb programs.

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`in progress`: everything except the WinUSB backend is verified; the WinUSB
backend has not run on hardware yet (the B210 was stuck at "Device Descriptor
Request Failed" and needs a replug). Verified 2026-12-06 with the emulated
device, unelevated:

- `linux/fasttest` passes on the fast path and, for comparison, on the real
  libusb over USB/IP: descriptors, string read, control stall, bulk data
  integrity, a 30 ms timeout, cancelling pending transfers.
- Fast path vs USB/IP with the same program: control round trip p50
  0.3 µs vs 141.5 µs; bulk IN 36 GB/s vs 486 MB/s; bulk OUT 80-83 GB/s vs
  264 MB/s; full duplex 32.5 GB/s vs 325 MB/s each way. The emulated device
  answers instantly, so this is the software path only.
- UHD 4.8 `uhd_find_devices --args type=b200` runs on the drop-in library
  (`ldd` shows it), opens a fast-path session and reports no B200.
- GUI: a fast-path client shows as "Attached to WSL (fast path)"; unticking
  the device ended the session within 4 ms and the client's transfers failed
  with `LIBUSB_TRANSFER_NO_DEVICE`.
- Idle cost: a client idling in UHD's event loop for 3 s used 6 ms of CPU;
  the agent's CPU counter did not move.

## Code Structure

| File | Role |
| ---- | ---- |
| `common/fastpath_proto.h` | Handshake, section layout, request/completion formats, status and error numbers. |
| `agent/fastpath.c` | Server: maps the section, serves one client per connection thread. |
| `agent/dev_winusb.c` | WinUSB backend (`device_ops`) for devices on Windows' WinUSB driver. |
| `linux/fastusb.c` | Drop-in `libusb-1.0.so.0`, built to `linux/fastpath/`. |
| `linux/fasttest.c` | libusb conformance and speed test against the emulated device; runs on either libusb. |

The `wsl2usb fastpath` subcommand that mounts the share belongs to
[WSL tools](linux-tools.md) (`linux/wsl2usb.c:310`).

## Language and Conventions

C (gnu11). The drop-in library compiles against the system's `libusb.h`
(`libusb-1.0-0-dev`), so the compiler checks every exported signature and
struct against libusb's ABI; it exports unversioned symbols under SONAME
`libusb-1.0.so.0`, like libusb (`linux/Makefile`). Windows side: MinGW,
`-lwinusb`. Status and error numbers on the wire equal libusb's
(`common/fastpath_proto.h`, checked with `_Static_assert` in
`linux/fastusb.c:48-55`).

## Design and Invariants

- **Handshake** (`agent/agent.c:317`): the client creates a section on
  WSLg's share (random name, `fallocate` to `FP_SECTION_SIZE`), writes magic
  and version, connects to vsock port 3240 and sends `OP_REQ_FASTPATH` plus
  `fp_hello_t`; the agent opens `Local\WSL\<VM ID>\wslg\<name>` with the VM
  ID its listener serves (`agent/agent.c:401`) and answers. The connection
  stays open: wake-up bytes in both directions, and closing it ends the
  session.
- **Rings** (`common/fastpath_proto.h`): requests (1024 × 64 B) from WSL,
  completions (4096 × 32 B) from Windows, a 64-entry device table and a
  128 MiB data arena that the WSL side allocates from. Every request except
  `FP_OP_CANCEL` gets exactly one completion; the client keeps at most
  `FP_CPLS` requests outstanding, and the agent ends a session that does not
  (`agent/fastpath.c:284`).
- **Trust:** the WSL side is less trusted. The agent copies each request out
  of the section before checking it (`agent/fastpath.c:418`), checks data
  offsets and lengths against the arena, endpoint numbers and transfer types,
  never reads back the indices it owns, accepts only section names of
  `[A-Za-z0-9._-]`, and gives up on a client that stops taking completions.
  The client trusts the agent.
- **Polling and sleeping:** both sides poll for `FP_SPIN_NS` (100 µs) after
  the last activity, then announce they sleep (`srv_sleeping` /
  `cli_sleeping`), fence, re-check, and block on the connection; the other
  side writes a byte when it sees the flag. The fence on both sides is what
  prevents a lost wake-up (`common/fastpath_proto.h`, `fp_fence`).
- **Session end:** the agent notices a closed connection, including its own
  `shutdown()` from `agent_set_allowlist` (GUI untick), with a non-blocking
  `recv` every 10 ms while busy and after every sleep; `select()` alone does
  not report a local shutdown (`agent/fastpath.c:444-449`). Teardown aborts
  each device's transfers, waits up to 15 s, closes it and frees its slot in
  the attach table.
- **Devices:** the device list and every open go through the allowlist, like
  USB/IP imports, and opens take a slot in the attach table, so the GUI shows
  them (`agent_attach_begin(..., fast = 1)`). Bus IDs name devices; a device
  on WinUSB opens with the WinUSB backend, the emulated one as itself; any
  other device is refused with `LIBUSB_ERROR_NOT_SUPPORTED` (use USB/IP).
- **URBs:** requests become `urb_t`s for the normal backends, with no session
  and `owner_complete = fp_urb_done` (`agent/fastpath.c:111`,
  `agent/session.c:201`). IN data lands directly in the arena unless a
  backend answered from its own buffer, which is then copied.
- **Timeouts and cancel:** the agent keeps transfer deadlines (checked every
  1 ms when any exist) and cancels expired transfers through the backend;
  they complete as `TIMED_OUT`, cancelled ones as `CANCELLED`. The WinUSB
  backend cancels one request with `CancelIoEx` on its `OVERLAPPED`; a
  request that is not issued yet is cancelled right after it is
  (`agent/dev_winusb.c:230`).
- **WinUSB backend:** finds the interface path through the GUIDs the driver
  package registers (`DeviceInterfaceGUIDs`), opens it shared, maps each
  endpoint to the interface that owns it, maps `CLEAR_FEATURE(ENDPOINT_HALT)`
  to `WinUsb_ResetPipe`, and treats `ERROR_GEN_FAILURE` as a stall. No
  administrator rights and no driver swap; another Windows program holding
  the device gives `LIBUSB_ERROR_BUSY`.
- **libusb semantics in the drop-in library:** one thread handles events at a
  time and runs the callbacks; synchronous calls handle events themselves
  when no other thread does (`linux/fastusb.c:526`); transfer data is copied
  once each way between the caller's buffer and the arena.
- **Not provided:** isochronous and bulk-stream transfers, hotplug,
  `libusb_get_pollfds`, configuration descriptors, alternate settings other
  than 0, configurations other than 1, a real bus reset
  (`libusb_reset_device` aborts outstanding transfers), claiming checks
  (claim always succeeds).

## Key Types and Entry Points

1. `fp_req_t`, `fp_cpl_t`, `fp_ctl_t`, `fp_hello_t`
   (`common/fastpath_proto.h`): the wire contract.
2. `fastpath_open` / `fastpath_serve` (`agent/fastpath.c:467`,
   `agent/fastpath.c:515`): map and serve a client; serve frees the session.
3. `fp_submit` (`agent/fastpath.c:274`): request → URB; rejects malformed
   requests with `FP_ST_ERROR`.
4. `fp_open` (`agent/fastpath.c:198`): allowlist, backend choice, attach
   table.
5. `winusb_device_create` (`agent/dev_winusb.c:327`) and `wusb_submit`
   (`agent/dev_winusb.c:169`).
6. `libusb_submit_transfer` (`linux/fastusb.c:897`): arena allocation, copy,
   request.
7. `handle_events` and `wait_done` (`linux/fastusb.c:481`,
   `linux/fastusb.c:526`): completion handling, polling and sleeping.
8. `fp_connect` (`linux/fastusb.c:194`): section, handshake; its failure
   messages tell the user what to fix.
9. `fasttest` (`linux/fasttest.c:234`).

## Interactions

- [Agent core](agent-core.md): `op_fastpath` dispatch, `agent_attach_begin`
  / `agent_attach_end`, `agent_allowed`, `agent_emulated`, `agent_vm_id`
  (`agent/core.h`), `owner_complete` in `session_complete`.
- [VBoxUSB backend](vbox-backend.md): `vbox_list` / `vbox_device_create`
  enumerate devices for the list and for opens; `device_t.dev_desc` comes
  from its hub query.
- [Windows GUI](gui.md): shows fast-path sessions; unticking ends them.
- [WSL tools](linux-tools.md): `wsl2usb fastpath` mounts WSLg's share at
  `/mnt/wsl2usb-shm` (`WSL2USB_SHM_DIR` overrides it for the library).
- [Bench](bench.md): the shared-memory mechanism and its raw numbers.
- External: WSLg's `wslg` virtio-fs share, WinUSB, UHD (through libusb).

## How to Test

In WSL from the repository root, with the patched modules loaded and no
other agent or GUI running:

```sh
make                                     # zero warnings
sudo ./linux/wsl2usb fastpath            # mounts the share, prints the LD_LIBRARY_PATH to use
./agent/wsl2usb-agent.exe --vmid "$(wslinfo --vm-id -n)" --emulate &
LD_LIBRARY_PATH=$PWD/linux/fastpath ./linux/fasttest       # ends with PASS
sudo ./linux/wsl2usb attach emu-1 && sudo ./linux/fasttest # the same checks on the real libusb
```

UHD: `LD_LIBRARY_PATH=$PWD/linux/fastpath uhd_find_devices --args type=b200`
prints `No UHD Devices Found` (exit 1, UHD's code for no match) when only the
emulated device is offered; the agent logs `fast path: serving ...` and
`client disconnected`. Without `--args type=b200`, UHD also probes the network
for Ethernet USRPs, which hung past 30 s on this WSL setup with the real
libusb too.

WinUSB, on hardware (not yet run): start the agent with
`--allow 2500:0020 --allow 04b4:00f3` (no administrator rights needed), then
`LD_LIBRARY_PATH=$PWD/linux/fastpath uhd_find_devices --args type=b200`
should list the B210 and the agent should log `opened on WinUSB`.

Gaps: no test drives the agent with malformed requests; no hardware run of
the WinUSB backend; no test for interrupt transfers or `ADD_ZERO_PACKET`.

## Review and Refactor Guide

- **Protocol changes:** bump `FP_VERSION`, keep the size asserts true, and
  change both sides together; the agent refuses other versions.
- **New request types:** every one except a cancel must produce exactly one
  completion, or the client's slot table leaks.
- **Agent-side checks:** anything read from the section is untrusted; copy,
  then check; keep the outstanding-transfer limit.
- **Drop-in library:** callbacks only run inside event handling; never hold
  `g.lock` while calling into the application; keep the exported surface a
  superset of what UHD imports (`nm -D --undefined-only libuhd.so.4.8.0`).
- **Forbidden coupling:** the fast path must not bypass the allowlist or the
  attach table.

## Open Gaps / Roadmap

- Run the WinUSB backend on the B210: `uhd_find_devices`, `uhd_usrp_probe`,
  then `benchmark_rate` at 61.44 MS/s full duplex once the board's FPGA power
  problem is fixed.
- Devices that are not on WinUSB could use the VBoxUSB backend through the
  fast path; `fp_open` refuses them today.
- WinUSB's RAW_IO pipe policy is not used; it may matter for B210 rates.
- A malformed-request test for the agent.
- USB/IP over shared memory (root Roadmap) is still a proposal.
