---
eatmycode_version: "1.2.0"
---

# Fast path

## Goal

Owns the libusb fast path. Programs in WSL that use libusb (UHD for the B210
first) reach USB devices on Windows through shared memory, instead of usbfs,
`vhci_hcd` and USB/IP. The pieces:

- **The drop-in `libusb-1.0.so.0`.** `wsl2usb up` makes it the distribution's
  libusb, so every libusb program uses it.
- **The shared-section protocol.**
- **The agent's fast path server.**
- **A WinUSB backend.** It drives a device on its own Windows driver without
  capturing it.
- **The libusb conformance and speed test.**

Not owned:

- `wsl2usb up`, `native` and `uninstall`, which install, bypass and remove the
  library: [WSL tools](linux-tools.md).
- The USB/IP path: [agent core](agent-core.md), [WSL tools](linux-tools.md).
- The shared-memory mechanism itself, documented in [bench](bench.md).
- The allowlist and the attach table: [agent core](agent-core.md).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`in progress`: everything is verified except the WinUSB backend, which has
not run on hardware yet. The B210 was stuck at "Device Descriptor Request
Failed" and needs a replug.

Verified on 2026-12-06 with the emulated device, unelevated. The last two
library changes came after that run and were checked only against the running
GUI: an empty device list after a lost connection, and `secure_getenv` for
`WSL2USB_SHM_DIR`, whose override was honored.

**Conformance:** `linux/fasttest` passes on the fast path and, for comparison,
on the real libusb over USB/IP. It checks:

- descriptors, including the configuration descriptor, its endpoints and
  their SuperSpeed companions, `libusb_get_max_packet_size` and port numbers;
- a string read and a control stall;
- bulk data integrity;
- a 30 ms timeout and cancelling pending transfers;
- the event lock API, and interrupting an idle event handler.

**Speed**, fast path against USB/IP with the same program. The emulated device
answers instantly, so this measures the software path only.

| Measurement | Fast path | USB/IP |
| --- | --- | --- |
| Control round trip, p50 | 0.3 µs | 141.5 µs |
| Bulk IN | 36 GB/s | 486 MB/s |
| Bulk OUT | 80-83 GB/s | 264 MB/s |
| Full duplex, each way | 32.5 GB/s | 325 MB/s |

**As the system default:**

- After `wsl2usb up`, `ldd` shows `fasttest` and `libuhd` resolving
  `libusb-1.0.so.0` to `/usr/local/lib/wsl2usb`.
- `fasttest` passes without `LD_LIBRARY_PATH`.
- `lsusb` lists the offered devices, and `lsusb -v` prints their parsed
  configuration.
- With no agent, the library loads, lists no devices after 0.5 s and prints
  one line saying why.
- `linux/test/up-smoke.sh` passes.

**UHD 4.8:** `uhd_find_devices --args type=b200` runs on the drop-in library,
opens a fast path session and reports no B200.

**GUI:**

- A fast path client shows as "Attached to WSL (fast path)".
- Unticking the device ended the session within 4 ms, and the client's
  transfers failed with `LIBUSB_TRANSFER_NO_DEVICE`.

**Idle cost:** a client idling in UHD's event loop for 3 s used 6 ms of CPU;
the agent's CPU counter did not move.

## Code Structure

| File | Role |
| ---- | ---- |
| `common/fastpath_proto.h` | Handshake, section layout, request/completion formats, device table with configuration descriptors, status and error numbers. |
| `agent/fastpath.c` | Server: maps the section and serves one client per connection thread. |
| `agent/dev_winusb.c` | WinUSB backend (`device_ops`) for devices on Windows' WinUSB driver. |
| `linux/fastusb.c` | The drop-in `libusb-1.0.so.0`, built to `linux/fastpath/`; `wsl2usb up` copies it to `/usr/local/lib/wsl2usb/`. |
| `linux/fasttest.c` | libusb conformance and speed test against the emulated device; runs on either libusb. |
| `linux/Makefile` | Fails the library's build if it lacks a function the system's libusb exports (`linux/Makefile:15`). |

## Language and Conventions

- **Language:** C (gnu11).
- **ABI:** the drop-in library compiles against the system's `libusb.h`
  (`libusb-1.0-0-dev`), so the compiler checks every exported signature and
  struct against libusb's ABI. It exports unversioned symbols under SONAME
  `libusb-1.0.so.0`, like libusb. The build compares its exports with the
  system library's (`linux/Makefile:15`): both have 99 functions on libusb
  1.0.28.
- **Windows side:** MinGW, linked with `-lwinusb`.
- **Status and error numbers** on the wire equal libusb's
  (`common/fastpath_proto.h`, checked with `_Static_assert` in
  `linux/fastusb.c:59-66`).

## Design and Invariants

- **System default (decision):**
  - Why the loader configuration: `wsl2usb up` copies the library to
    `/usr/local/lib/wsl2usb` and names that directory in
    `/etc/ld.so.conf.d/00-wsl2usb.conf`, so programs started any way get it,
    including under sudo. `LD_LIBRARY_PATH` would miss sudo, services and
    setuid programs.
  - Why every export: of the 18 libusb users installed on the test machine, 11
    imported functions that the first version lacked, and most are linked
    `BIND_NOW`, so they would not have started. Hence every libusb function is
    exported, and the build checks it.
  - Escape hatch: `wsl2usb native <program>` preloads the system's libusb.
- **Connection:**
  - The library connects at the first `libusb_get_device_list`, not in
    `libusb_init` (`connected`, `linux/fastusb.c:709`).
  - Without the agent or the shared memory, the list is empty, one line on
    stderr says why (`cannot_connect`, `linux/fastusb.c:169`), and another
    attempt waits at least 5 s. The vsock connect timeout is 500 ms instead
    of the kernel's 2 s.
  - A connection, once lost, stays dead until the last `libusb_exit`.
  - Connecting holds the event lock, so no event handler sees a half-made
    connection.
- **Handshake** (`agent/agent.c:317`):
  - The client creates a section on WSLg's share (random name, `fallocate` to
    `FP_SECTION_SIZE`), writes magic and version, connects to vsock port
    3240, and sends `OP_REQ_FASTPATH` plus `fp_hello_t`.
  - The agent opens `Local\WSL\<VM ID>\wslg\<name>`, using the VM ID its
    listener serves (`agent/agent.c:401`), and answers.
  - The connection stays open. It carries wake-up bytes in both directions,
    and closing it ends the session.
  - The section disappears when both sides close it; a closed name no longer
    opens (observed 2026-12-06).
- **Rings** (`common/fastpath_proto.h`, `FP_VERSION` 2):
  - Requests: 1024 × 64 B, written by WSL.
  - Completions: 4096 × 32 B, written by Windows.
  - A 64-entry device table, followed by 4 KiB per entry for its
    configuration descriptor.
  - A 128 MiB data arena that the WSL side allocates from.
  - Every request except `FP_OP_CANCEL` gets exactly one completion. The
    client keeps at most `FP_CPLS` requests outstanding, and the agent ends a
    session that does not (`agent/fastpath.c:290`).
- **Descriptors:**
  - `FP_OP_LIST` fills each entry with the device descriptor, the active
    configuration value, and configuration descriptor 0. The VBoxUSB
    enumeration reads it from the parent hub (`hub_query`; see
    [VBoxUSB backend](vbox-backend.md)); the emulated device supplies its own
    (`agent/fastpath.c:166`).
  - The library copies them into each `libusb_device`. It parses them the way
    libusb does: interfaces in order, alternate settings, endpoints, and the
    class-specific `extra` bytes after each item. Every length is checked,
    because the bytes come from the device (`parse_config`,
    `linux/fastusb.c:965`).
- **Trust:** the WSL side is less trusted.
  - The agent copies each request out of the section before checking it
    (`agent/fastpath.c:424`).
  - It checks data offsets and lengths against the arena, and endpoint
    numbers and transfer types.
  - It never reads back the indices it owns.
  - It accepts only section names of `[A-Za-z0-9._-]`.
  - It gives up on a client that stops taking completions.
  - The client trusts the agent, but not the descriptor bytes the agent
    relays from devices.
- **Polling and sleeping:**
  - Both sides poll for `FP_SPIN_NS` (100 µs) after the last activity. Then
    they announce they sleep (`srv_sleeping` / `cli_sleeping`), fence,
    re-check, and block on the connection.
  - The other side writes a byte when it sees the flag.
  - The fence on both sides is what prevents a lost wake-up
    (`common/fastpath_proto.h`, `fp_fence`).
  - The library also polls an eventfd, which `libusb_interrupt_event_handler`
    writes after setting a flag that the event handler consumes.
- **Session end:**
  - The agent notices a closed connection with a non-blocking `recv` every
    10 ms while busy and after every sleep. This includes its own
    `shutdown()` from `agent_set_allowlist` (GUI untick), which `select()`
    alone does not report (`agent/fastpath.c:452`).
  - Teardown aborts each device's transfers, waits up to 15 s, closes the
    device and frees its slot in the attach table.
- **Devices:**
  - The device list and every open go through the allowlist, like USB/IP
    imports.
  - Opens take a slot in the attach table, so the GUI shows them
    (`agent_attach_begin(..., fast = 1)`, `agent/fastpath.c:229`).
  - Bus IDs name devices. A device on WinUSB opens with the WinUSB backend,
    and the emulated one as itself. Any other device is refused with
    `LIBUSB_ERROR_NOT_SUPPORTED`: use USB/IP and `wsl2usb native`.
- **URBs:**
  - Requests become `urb_t`s for the normal backends, with no session and
    `owner_complete = fp_urb_done` (`agent/fastpath.c:111`,
    `agent/session.c:201`).
  - IN data lands directly in the arena, unless a backend answered from its
    own buffer, which is then copied.
- **Timeouts and cancel:**
  - The agent keeps transfer deadlines, checked every 1 ms when any exist, and
    cancels expired transfers through the backend. They complete as
    `TIMED_OUT`; cancelled ones complete as `CANCELLED`.
  - The WinUSB backend cancels one request with `CancelIoEx` on its
    `OVERLAPPED`. A request that is not issued yet is cancelled right after it
    is (`agent/dev_winusb.c:231`).
- **WinUSB backend:**
  - It finds the interface path through the GUIDs the driver package
    registers (`DeviceInterfaceGUIDs`) and opens it shared.
  - It maps each endpoint to the interface that owns it.
  - It maps `CLEAR_FEATURE(ENDPOINT_HALT)` to `WinUsb_ResetPipe`, and treats
    `ERROR_GEN_FAILURE` as a stall.
  - It needs no administrator rights and no driver swap. Another Windows
    program holding the device gives `LIBUSB_ERROR_BUSY`.
- **libusb semantics in the drop-in library:**
  - One thread at a time handles events and runs the callbacks.
  - Synchronous calls handle events themselves when no other thread does
    (`linux/fastusb.c:587`).
  - The lower-level event API (`libusb_lock_events`, `libusb_wait_for_event`,
    …) maps onto the same locks.
  - Transfer data is copied once each way between the caller's buffer and the
    arena.
- **Not provided:**
  - These calls fail the way libusb does where a platform lacks them
    (`linux/fastusb.c:1677`): isochronous and bulk-stream transfers, hotplug,
    poll fds, BOS descriptors, `libusb_dev_mem_alloc` and
    `libusb_wrap_sys_device`.
  - Also missing: alternate settings other than 0, configurations other than
    1, and descriptors of configurations other than index 0.
  - `libusb_reset_device` does no real bus reset; it aborts outstanding
    transfers.
  - Claims are not checked: a claim always succeeds.

## Key Types and Entry Points

1. `fp_req_t`, `fp_cpl_t`, `fp_ctl_t`, `fp_dev_t`, `fp_hello_t`
   (`common/fastpath_proto.h`): the wire contract.
2. `fastpath_open` / `fastpath_serve` (`agent/fastpath.c:473`,
   `agent/fastpath.c:521`): map and serve a client; serve frees the session.
3. `fp_submit` (`agent/fastpath.c:280`): request → URB; rejects malformed
   requests with `FP_ST_ERROR`.
4. `fp_list` / `fp_open` (`agent/fastpath.c:188`, `agent/fastpath.c:204`):
   device table with descriptors; allowlist, backend choice, attach table.
5. `winusb_device_create` (`agent/dev_winusb.c:327`) and `wusb_submit`
   (`agent/dev_winusb.c:169`).
6. `connected` and `libusb_get_device_list` (`linux/fastusb.c:709`,
   `linux/fastusb.c:722`): lazy connection, device copies.
7. `parse_config` / `libusb_get_config_descriptor` (`linux/fastusb.c:965`,
   `linux/fastusb.c:1007`): descriptor parsing.
8. `libusb_submit_transfer` (`linux/fastusb.c:1319`): arena allocation, copy,
   request.
9. `handle_events` and `wait_done` (`linux/fastusb.c:523`,
   `linux/fastusb.c:587`): completion handling, polling and sleeping.
10. `fasttest` (`linux/fasttest.c:310`).

## Interactions

- [Agent core](agent-core.md): `op_fastpath` dispatch, `agent_attach_begin`
  / `agent_attach_end`, `agent_allowed`, `agent_emulated`, `agent_vm_id`
  (`agent/core.h`), and `owner_complete` in `session_complete`.
- [VBoxUSB backend](vbox-backend.md): `vbox_list` / `vbox_device_create`
  enumerate devices for the list and for opens. `device_t.dev_desc`,
  `cfg_desc` and `cfg_len` come from its hub query.
- [Windows GUI](gui.md): shows fast path sessions; unticking ends them.
- [WSL tools](linux-tools.md):
  - `wsl2usb up` installs the library as the distribution's libusb and mounts
    the share at `/mnt/wsl2usb-shm` (`WSL2USB_SHM_DIR` overrides it for the
    library).
  - `wsl2usb native` bypasses the library; `uninstall` removes it.
- [Bench](bench.md): the shared-memory mechanism and its raw numbers.
- External: WSLg's `wslg` virtio-fs share, WinUSB, the system's libusb (ABI
  and export list), and UHD (through libusb).

## How to Test

Run in WSL from the repository root, with `make modules` done and no other
agent or GUI running:

```sh
make                                         # zero warnings; fails if an export is missing
./agent/wsl2usb-agent.exe --vmid "$(wslinfo --vm-id -n)" --emulate &
LD_LIBRARY_PATH=$PWD/linux/fastpath ./linux/fasttest      # the build in this tree; ends with PASS
./linux/wsl2usb up && ./linux/fasttest                     # installed as the default libusb; PASS
sudo ./linux/wsl2usb attach emu-1 && sudo ./linux/wsl2usb native ./linux/fasttest   # real libusb, USB/IP
linux/test/up-smoke.sh                       # with no agent running: install, default, native, uninstall
```

**UHD:** `uhd_find_devices --args type=b200` prints `No UHD Devices Found`
(exit 1, UHD's code for no match) when only the emulated device is offered.
The agent logs `fast path: serving ...` and `client disconnected`. Without
`--args type=b200`, UHD also probes the network for Ethernet USRPs, which hung
past 30 s on this WSL setup with the real libusb too.

**WinUSB, on hardware (not yet run):**

1. Start the agent with `--allow 2500:0020 --allow 04b4:00f3` (no
   administrator rights needed).
2. Run `uhd_find_devices --args type=b200`. It should list the B210, and the
   agent should log `opened on WinUSB`.

**Gaps:**

- No test drives the agent with malformed requests.
- No hardware run of the WinUSB backend.
- No test for interrupt transfers, `ADD_ZERO_PACKET`, or descriptors of
  devices with several alternate settings or association descriptors.

## Review and Refactor Guide

- **Protocol changes:** bump `FP_VERSION`, keep the size asserts true, and
  change both sides together; the agent refuses other versions.
- **New request types:** every one except a cancel must produce exactly one
  completion, or the client's slot table leaks.
- **Agent-side checks:** anything read from the section is untrusted. Copy,
  then check, and keep the outstanding-transfer limit.
- **Drop-in library:**
  - The library is every libusb program's libusb once `up` ran, so keep
    `libusb_init` cheap and silent.
  - A new libusb release with new functions fails the build until they exist
    here; implement them or fail them like libusb does.
  - Callbacks only run inside event handling. Never hold `g.lock` while
    calling into the application.
  - Descriptor parsing must stay bounds-checked.
- **Forbidden coupling:** the fast path must not bypass the allowlist or the
  attach table.

## Open Gaps / Roadmap

- Run the WinUSB backend on the B210: `uhd_find_devices`, `uhd_usrp_probe`,
  then `benchmark_rate` at 61.44 MS/s full duplex, once the board's FPGA power
  problem is fixed.
- Devices that are not on WinUSB could use the VBoxUSB backend through the
  fast path; `fp_open` refuses them today.
- Alternate settings: WinUSB has `WinUsb_SetCurrentAlternateSetting`; the
  agent has no request for it yet (dfu-util, audio and video devices need
  it).
- WinUSB's RAW_IO pipe policy is not used; it may matter for B210 rates.
- A malformed-request test for the agent.
- USB/IP over shared memory (root Roadmap) is still a proposal.
