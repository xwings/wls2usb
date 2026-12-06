---
eatmycode_version: "1.2.0"
---

# Windows agent core

## Goal

Owns the Windows side's USB/IP server: the allowlist, the operation phase
(device list and import), the table of attached devices, the per-connection
URB session, the Hyper-V socket listener, the console front end
(`wsl2usb-agent.exe`) and the emulated test device. It also dispatches fast
path clients to [fast path](fastpath.md), which owns everything after the
handshake. Not owned here: capturing
real devices and their USB I/O ([VBoxUSB backend](vbox-backend.md)), the
window and WSL VM lookup ([Windows GUI](gui.md)), the wire format
([USB/IP protocol](protocol.md)). No roadmap milestone IDs exist.

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done`. Verified 2026-12-06 after the core was split out of the console
`main.c`: emulated device listed, attached and benchmarked (500 MB/s bulk IN,
284 MB/s each way full duplex, p50 control round trip 142 µs); imports
refused for an unlisted device ("not in the allowlist"), a second attach
("already attached") and `emu-1` without `--emulate` ("no such device").
Runtime allowlist replacement, used by the GUI, is covered by
`agent/test/gui-smoke.sh`. Real-device sessions were verified with a B210
(`README.md` Status).

## Code Structure

| File | Role |
| ---- | ---- |
| `agent/agent.h` | Core API for the two front ends. |
| `agent/core.h` | Internals shared by the core's modules (`agent.c`, `fastpath.c`): attach table, allowlist check, emulated device, VM ID, fast path entry points. |
| `agent/agent.c` | Logging, allowlist, attached-device table, operation phase, listener and accept loop. |
| `agent/main.c` | Console front end: flags to allowlist, `--idle-exit`. |
| `agent/session.c` | URB phase: `CMD_SUBMIT`/`CMD_UNLINK` to the backend, ordered `RET_*` replies. |
| `agent/device.h` | Backend interface (`urb_t`, `device_t`, `device_ops`), `LNX_*` and `ST_*` codes. |
| `agent/dev_emu.c` | Emulated SuperSpeed loopback device `1209:0001` for tests and benchmarks; EP2 IN holds transfers until cancelled. |
| `agent/Makefile` | Builds `wsl2usb-agent.exe`, `wsl2usb-gui.exe` and `test/guictl.exe`. |

## Language and Conventions

C (gnu11) cross-compiled with MinGW-w64, static, `-Wall -Wextra`
(`agent/Makefile:5`); Winsock 2, Win32 threads, critical sections and
`Interlocked*`. Follows the root style. Diagnostics go through `LOG()`
(`agent/device.h`, `agent/agent.c:54`), which timestamps the line, writes
stderr and calls `agent_log_hook`. Reuse `recv_exact`/`send_exact`
(`agent/agent.c:196-220`) for the operation phase and the contract comments
in `agent/device.h:1-10` and `struct device_ops` when touching backends.

## Design and Invariants

- **Allowlist:** `agent_allowlist_t` (`agent/agent.h:15-22`) holds "all",
  VID:PID entries (`AGENT_ANY_PID` = any product) and bus IDs. The console
  agent sets it once; the GUI replaces it on every change.
  `agent_set_allowlist` (`agent/agent.c:117`) swaps it under `g_lock` and
  shuts down the socket of every attached device it no longer allows, once per
  session (`ending`, `agent/agent.c:44`). Entry matching is
  `agent_id_matches` (`agent/agent.c:84`), shared with the GUI.
- **Attach bookkeeping:** `agent_attach_begin` (`agent/agent.c:132`) checks
  the allowlist and whether the bus ID is busy under the same lock, then
  records bus ID, VID:PID, speed, name, socket and whether it is a fast path
  open. `agent_attach_end` (`agent/agent.c:164`) frees the slot after the
  backend's `close`. Both call `agent_change_hook`. USB/IP imports and fast
  path opens share the table, so one device cannot be in both.
- **Socket lifetime:** `conn_thread` closes the socket only after
  `op_import` or `op_fastpath` returns, which is after `agent_attach_end`
  (`agent/agent.c:332-352`), so a socket found in the table can be shut down
  from another thread.
- **Emulated device:** a singleton that obeys the allowlist like real devices.
  The console agent allows bus ID `emu-1` when `--emulate` is given, keeping
  its "always offered" behavior (`agent/main.c:70-76`). EP2 IN holds every
  transfer until it is cancelled or the session detaches, so tests can check
  timeouts and cancellation on both paths (`agent/dev_emu.c:146-219`).
- **URB owners:** a URB from a USB/IP session completes through the
  session's ordered reply queue; a URB with `owner_complete` set (fast path)
  goes to that function instead (`agent/session.c:201-204`). Backends call
  `session_complete()` either way.
- **Session rules** (`agent/session.c:1-12`): replies leave in per-endpoint
  submission order; each URB gets exactly one of `RET_SUBMIT` or
  `RET_UNLINK(-ECONNRESET)`; queueing, table removal and sending share one
  lock. Requests above 64 MiB, more than 1024 ISO packets or endpoints above
  15 end the session (`agent/session.c:23-24`, `agent/session.c:244-249`).
  Teardown waits 15 s for completions and leaks the session state if a URB
  never completes, rather than freeing memory a late completion would touch
  (`agent/session.c:375-379`).
- **Listener:** binds `AF_HYPERV` to one VM ID and the service GUID
  `<port>-facb-11e6-bd58-64006a7986d3` that vsock port `<port>` maps to
  (`agent/agent.c:373-406`); `agent_serve` returns the Winsock error when
  `accept` fails, including when another thread closed the socket. After a
  successful bind it records the VM ID in WSL's upper-case form for fast path
  section names (`agent/agent.c:401`).
- **Trust boundary:** all socket input from WSL is untrusted. The import bus
  ID is NUL-terminated before use (`agent/agent.c:274`); URB headers are
  validated in `handle_submit` (`agent/session.c:226`); fast path input in
  [fast path](fastpath.md).
- **Threads:** accept loop (main thread or the GUI's listener thread), one
  thread per connection, backend threads. `g_lock` guards the allowlist and
  the table; hooks may run on any thread and must not block.

## Key Types and Entry Points

1. `agent_set_allowlist` (`agent/agent.c:117`): replaces the allowlist; ends
   the sessions of devices it drops (socket `shutdown`, device released
   asynchronously by the session's thread).
2. `op_import` (`agent/agent.c:265`): answers `OP_REQ_IMPORT` with `ST_NODEV`
   (no such device), `ST_NA` (not allowed), `ST_DEV_BUSY` (attached) or the
   backend's `open` status, then runs the session to completion.
3. `op_devlist` (`agent/agent.c:242`): answers `OP_REQ_DEVLIST` with the
   allowed subset of present devices plus the emulated one.
4. `op_fastpath` (`agent/agent.c:317`): reads `fp_hello_t`, maps the section
   through `fastpath_open`, replies `OP_REP_FASTPATH`, serves the client.
5. `agent_listen` / `agent_serve` (`agent/agent.c:373`, `agent/agent.c:408`):
   bind and accept loop. `agent_sessions` (`agent/agent.c:175`): snapshot of
   attached devices for a UI.
6. `session_run` (`agent/session.c:335`): URB phase; returns -1 if some URB
   never completed (the device is then left captured).
7. `handle_submit` (`agent/session.c:226`): parses and validates one
   `CMD_SUBMIT`.
8. `struct device_ops` (`agent/device.h:80`): the backend contract (`open`,
   `submit`, `cancel`, `detach`, `close`).
9. `main` (`agent/main.c:37`): console flags; exits 2 on usage errors, 1 when
   binding or accepting fails.
10. `emu_device_create` (`agent/dev_emu.c:228`): the emulated device.

## Interactions

- [USB/IP protocol](protocol.md): every message the core sends or parses;
  wire structs are big-endian and converted at the edges
  (`agent/agent.c:222-231`).
- [VBoxUSB backend](vbox-backend.md): the core calls `vbox_list`,
  `vbox_device_create`, `vbox_device_free`, `vbox_available` and
  `device_ops`; the backend calls `session_complete`, `session_abort` and
  `urb_in_buffer` back.
- [Windows GUI](gui.md): consumes `agent.h` (allowlist, matching, sessions,
  listen/serve, hooks).
- [Fast path](fastpath.md): `fastpath_open`/`fastpath_serve` from
  `agent/core.h`; uses the attach table, `agent_allowed`, `agent_emulated`
  and `agent_vm_id`.
- [WSL tools](linux-tools.md): `wsl2usb list|attach` speak the operation
  phase; after import the kernel's `vhci_hcd` speaks the URB phase on the same
  socket.
- Integration tests: the emulated-device run below, `linux/fasttest` (both
  paths) and `agent/test/gui-smoke.sh`.

## How to Test

From the repository root in WSL, with the patched modules loaded
([kernel patch](kernel-patch.md)):

```sh
make                                   # zero warnings expected
./agent/wsl2usb-agent.exe --vmid "$(wslinfo --vm-id -n)" --emulate &
./linux/wsl2usb list                   # one row: emu-1 1209:0001 super
sudo ./linux/wsl2usb attach emu-1      # "attached emu-1 ... on vhci port N"
sudo ./linux/usbbench                  # latency and throughput table
sudo ./linux/wsl2usb native ./linux/fasttest   # libusb checks on usbfs incl. EP2 timeout and cancel; PASS
sudo ./linux/wsl2usb attach emu-1      # "agent refused emu-1" (already attached)
sudo ./linux/wsl2usb detach N
taskkill.exe /IM wsl2usb-agent.exe /F
```

Allowlist refusal: start the agent with `--allow 2500:0020` (no
`--emulate`); `wsl2usb list` shows only that VID:PID and attaching any other
bus ID prints `agent refused`; the agent logs `import <busid> refused: not in
the allowlist`. `agent/test/gui-smoke.sh` covers runtime allowlist changes
(see [Windows GUI](gui.md)).

Gaps: no unit tests; ISO transfers, multiple simultaneous sessions and the
15 s drain timeout are not exercised by any test.

## Review and Refactor Guide

- **New flag or allowlist rule:** `agent/main.c:37`, `agent_parse_id`
  (`agent/agent.c:74`), `allowed` (`agent/agent.c:90`), `agent_id_matches`
  (`agent/agent.c:84`); the GUI parses its saved choices with the same
  `agent_parse_id` and matches with `agent_id_matches`.
- **New USB/IP operation:** `conn_thread` dispatch (`agent/agent.c:332`),
  [protocol](protocol.md), and `linux/wsl2usb.c`.
- **Session changes:** keep the ordering/exactly-once rules and the lock
  discipline in `session_complete` (`agent/session.c:195`); re-run usbbench
  for throughput regressions against `README.md`.
- **Forbidden coupling:** backends must not read the allowlist or the table;
  front ends must not reach into `session.c` or backend state.
- **Proposal (not accepted):** `op_devlist` asks the backend for every device's
  descriptors before filtering (`agent/agent.c:246-255`); filtering by
  VID:PID from the instance ID first would avoid touching unlisted devices
  while `linux/autoattach.sh` polls every 0.3 s. Success check: no hub
  descriptor requests for devices that are not offered.

## Open Gaps / Roadmap

- No unit tests; ISO and multi-session paths untested.
- Background service/autostart not started (`README.md`).
- A session whose URBs never complete leaves the device captured until
  replug (`agent/agent.c:305-308`).
