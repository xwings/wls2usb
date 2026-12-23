---
eatmycode_version: "1.2.0"
---

# wsl2usb

## Mission and Constraints

- **Purpose:** forward USB devices plugged into a Windows host to its WSL2
  VM with low latency and enough bandwidth for a USRP B210 doing 5G network
  emulation (246 MB/s each way at once), and any other USB device
  (`README.md`).
- **Mechanism:** two paths.
  - *USB/IP*, for any device: the protocol travels over a Hyper-V socket
    (`AF_HYPERV` on Windows, `AF_VSOCK` in WSL), not TCP. In WSL the kernel's
    `vhci_hcd` owns the data path; on Windows a native agent serves USB/IP
    and captures devices through usbipd-win's signed VBoxUSB drivers.
  - *Fast path*, the default for libusb programs such as UHD: a drop-in
    `libusb-1.0.so.0`, installed as the distribution's libusb by
    `wsl2usb up`, hands libusb calls to the agent through memory both sides
    map (WSLg's shared-memory share). The agent drives the device on its own
    Windows WinUSB driver, so there is no capture.
- **Observable behavior:** in WSL, `linux/wsl2usb up` (one command: sets the
  distribution up, starts the GUI on Windows if no agent answers, lists the
  offered devices), then any libusb program reaches the offered devices;
  `wsl2usb up <container>` does the same for a running, privileged Docker
  container; `wsl2usb list|attach|detach|status|native|uninstall`. On Windows,
  `agent/wsl2usb-agent.exe` (console, allowlist from flags) or
  `wsl2usb-gui.exe` (a window with a checkbox per device; after `up` also in
  the Start menu). Both serve both paths.
- **Platforms (observed, not a support matrix):** Windows 11 Pro build 26300
  x64, WSL 2.6.2, WSL kernel 6.6.87.2-microsoft-standard-WSL2, usbipd-win
  installed for its drivers. Nothing else has been tested.
- **Non-goals in code:** no TCP transport (mirrored TCP stalls 25-133 ms,
  `bench/`); no PCI/DDA passthrough (hypervisor refuses it on Windows 11 Pro,
  `dda/dda-probe.ps1`); no Windows service or autostart yet; no own kernel
  driver on Windows.
- **Hard limits:**
  - hv_sock fails `recv(MSG_WAITALL)` above 16 KiB, so stock `usbip-core`
    cannot carry large URBs; the patched module is mandatory
    (`kernel/usbip-vsock.patch`).
  - The WSL VM ID changes on every WSL restart; the Windows listener must
    bind to the current one (`agent/agent.c:373`, `agent/gui.c:537`).
  - Capturing a device needs administrator rights on Windows
    (`agent/dev_vbox.c:768`).
  - `vhci_hcd` before Linux 6.12 has no SuperSpeed+; devices are reported as
    SuperSpeed (`agent/dev_vbox.c:222`).
  - Docker's default seccomp profile refuses `socket(AF_VSOCK)` (`EPERM`,
    Docker 29.10.2), so the fast path needs a container that allows it; a
    privileged one does and can also mount the share (`linux/wsl2usb.c:689`).
  - Containers bring their own glibc, as old as 2.27 (Ubuntu 18.04), so the
    fast path library may need no newer glibc version; the build checks
    (`linux/Makefile:22`).
- **Safety rule:** only devices the user chose are offered to WSL, because
  attaching unloads the device's Windows driver (keyboards, mice)
  (`agent/agent.c:6-7`).
- **Licensing:** the VBoxUSB capture sequence and IOCTL interface follow
  usbipd-win (GPL-3.0-only); the kernel patch is against GPL-2.0 code.

## Languages and Toolchain

| Area | Language | Build | Evidence |
| ---- | -------- | ----- | -------- |
| `agent/` | C (gnu11), Win32 | `x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=gnu11 -static`, `x86_64-w64-mingw32-windres` | `agent/Makefile` |
| `linux/` | C (gnu11), bash | `gcc -O2 -Wall -Wextra -std=gnu11`; the fast path library with `-fPIC -shared -Wl,-soname,libusb-1.0.so.0` against `libusb.h`, and build checks that it exports every function of the system's libusb and needs no glibc newer than 2.27 | `linux/Makefile` |
| `common/` | C headers (both compilers) | included by `agent/` and `linux/` | `common/usbip_proto.h`, `common/fastpath_proto.h` |
| `kernel/` | kernel C patch, bash | kernel kbuild, `CC` defaults to `gcc-12` | `kernel/build-modules.sh:22` |
| `bench/` | C | `gcc -O2 -Wall -pthread`, MinGW `-O2 -Wall -static` | `bench/Makefile` |
| `dda/` | Windows PowerShell 5.1 | none | `dda/dda-probe.ps1` |

- Declared prerequisites (`README.md` Build): `gcc-12 gcc-mingw-w64-x86-64
  flex bison bc libelf-dev libssl-dev libusb-1.0-0-dev` (the last one for
  the fast path's header and `fasttest`). No version pins, lockfiles, CI, or
  package manager.
- Locally observed (2026-12-06): MinGW GCC 14-win32 with mingw-w64 headers
  12.0.0 (provides `computecore.h` and `libcomputecore.a`).
- Windows link libraries: `ws2_32 cfgmgr32 winusb` (both executables),
  plus `comctl32 computecore` and resources for the GUI (`agent/Makefile`).
  Every DLL imported ships with Windows (`computecore.dll` with the Virtual
  Machine Platform that WSL2 needs).

## System Design

```
 WSL2 (Linux)                              Windows
 linux/wsl2usb ──vsock──► listener ─► agent core (agent/agent.c)
   │ hands socket to                        │ allowlist + attached table
   ▼                                        ├──────────────────────┐
 vhci_hcd + patched usbip-core ◄─────► session (agent/session.c)   │
 (kernel/)          USB/IP URBs             │                      │
 libusb program                             │      fast path server (agent/fastpath.c)
   └ linux/fastusb.c ◄═ shared memory ══════╪═════► │ (vsock: handshake, wake-ups)
     (drop-in libusb)  (WSLg share)          ▼       ▼
                     device_ops: dev_vbox.c (VBoxUSB capture) / dev_winusb.c / dev_emu.c
 front ends: agent/main.c (console flags), agent/gui.c (window, HCS VM lookup)
```

- **Subsystems:** USB/IP protocol header, Windows agent core, VBoxUSB
  backend, fast path, Windows GUI, WSL tools, kernel patch, transport bench,
  DDA probe; see the Index for owners.
- **Dependency direction:** front ends (`main.c`, `gui.c`) → agent core
  (`agent.h`; core modules share `agent/core.h`) → session (`session_run`)
  or fast path server (`fastpath.c`) → backend (`struct device_ops`,
  `agent/device.h`). Backends call back only through
  `session_complete()`/`session_abort()`/`urb_in_buffer()`;
  `session_complete()` hands a URB with an `owner_complete` function (fast
  path) to it (`agent/session.c:201`). Backends never read the allowlist;
  front ends use only the backend's read-only queries (`vbox_list`,
  `vbox_available`) and never touch URBs or capture state. `linux/` and
  `agent/` share only `common/`.
- **State ownership:** allowlist and attached-device table: `agent/agent.c`
  under `g_lock` (`agent/agent.c:35-46`). URB tables and reply queues: one
  `struct session` per connection (`agent/session.c:26-39`). Capture state:
  `vbox_t` per device (`agent/dev_vbox.c:87-99`). The GUI's choices:
  `g_rules` in `agent/gui.c:80` and `HKLM\SOFTWARE\wsl2usb` (`Forward`).
  WSL attach records: `/run/wsl2usb/port<N>` (`linux/wsl2usb.c:417-425`).
  Fast path: one `fp_session` per client (`agent/fastpath.c`); the shared
  section belongs to the WSL process, which also allocates its data arena.
  What `wsl2usb up` installs and `wsl2usb uninstall` removes:
  `/usr/local/lib/wsl2usb/libusb-1.0.so.0`, `/etc/ld.so.conf.d/00-wsl2usb.conf`,
  `/usr/local/bin/wsl2usb`, one `/etc/fstab` entry, and on Windows
  `%LOCALAPPDATA%\Programs\wsl2usb\wsl2usb-gui.exe` with a Start-menu entry
  (`linux/wsl2usb.c:543`, `linux/wsl2usb.c:788`, `linux/wsl2usb.c:890`). In a
  container named to `up` (and removed by `uninstall <container>`): the same
  library and loader configuration, root-owned, and the share mounted at
  `/mnt/wsl2usb-shm` until the container stops (`linux/wsl2usb.c:689`,
  `linux/wsl2usb.c:710`).
- **Trust boundaries:** everything arriving from WSL over the socket or
  through a fast path section is untrusted (bus IDs, URB lengths, endpoints,
  ISO descriptors, arena offsets; validated in `agent/session.c:226-250`,
  `agent/agent.c:265-274` and `agent/fastpath.c:280-306`). The elevated GUI
  acts on its saved choices, so they live where only administrators can write
  (`HKLM`, `agent/gui.c:166-222`); device-supplied names are flattened to one
  line (`agent/dev_vbox.c:992-994`); the HCS JSON is parsed with bounded copies
  (`agent/gui.c:423`). The listener binds to one VM ID, never the Hyper-V
  wildcard, so other VMs cannot connect, and WSL lets only SYSTEM and the VM's
  owner bind on its VM. Every libusb program in the distribution, root's
  included, loads the fast path library, so `up` installs a root-owned copy
  rather than pointing the loader at the build tree (in a container too:
  `docker cp` keeps the file's owner, so `up` makes it root's), and the
  library parses device-supplied descriptors with bounds checks
  (`linux/fastusb.c:1003`). Container names reach `docker` only after matching
  Docker's name rule (`linux/wsl2usb.c:647`).
- **Cross-cutting invariants:**
  - The allowlist decides what WSL can list, import or open through the
    fast path, and it is checked under the same lock that records the attach
    (`agent_attach_begin`, `agent/agent.c:132`). Replacing it ends sessions
    it no longer allows, USB/IP and fast path alike (`agent/agent.c:117`).
  - Each URB gets exactly one reply, sent in per-endpoint submission order
    (`agent/session.c:1-12`); each fast path request except a cancel gets
    exactly one completion.
  - A session's socket stays open while its bus ID is in the attached table,
    so `shutdown()` from another thread is safe (`agent/agent.c:43`).
  - A captured device is released (driver restored, port cycled) when its
    session ends, unless it was unplugged (`agent/dev_vbox.c:900`).
- **Decisions with evidence:** Hyper-V socket instead of TCP (`bench/`,
  README numbers); usbipd-win's VBoxUSB drivers instead of a custom driver
  (signed, HVCI compatible; `agent/dev_vbox.c:1-11`); HCS lookup of the WSL
  VM in the GUI because WSL names its compute system owner `"WSL"` with
  `RuntimeId` equal to the VM ID (microsoft/WSL `WslCoreVm.cpp`,
  `HcsVirtualMachineBackend.cpp`; observed HCS document in
  [GUI](ARCHITECTURE/gui.md)); the fast path on WSLg's shared memory because
  it measured 0.07 µs round trips and tens of GB/s against 48.7 µs and
  ~0.3 GB/s for the Hyper-V socket ([bench](ARCHITECTURE/bench.md)); the fast
  path as the distribution's libusb through `/etc/ld.so.conf.d` rather than
  `LD_LIBRARY_PATH` (which misses sudo and services), exporting every libusb
  function, because 11 of the 18 libusb users installed on the test machine
  imported functions its first version lacked and most are linked `BIND_NOW`
  ([fast path](ARCHITECTURE/fastpath.md)).

## Runtime and Data Flow

1. **WSL setup:** `wsl2usb up` (`linux/wsl2usb.c:840`) checks the
   distribution and, through sudo only when something is missing or stale,
   installs the fast path library as the distribution's libusb, links
   `wsl2usb` into PATH and mounts WSLg's share at `/mnt/wsl2usb-shm` (also via
   `/etc/fstab`). For each container named (`up <container>`), it then
   mounts the share in it and copies the library and its loader
   configuration in (`linux/wsl2usb.c:689`). It copies the GUI to
   `%LOCALAPPDATA%\Programs\wsl2usb`, starts it if no agent answers (UAC),
   and lists the offered devices. For USB/IP, `wsl2usb attach` loads `usbip-core.ko` and `vhci-hcd.ko` built by
   `kernel/build-modules.sh` when needed; the patched core exposes
   `/sys/module/usbip_core/parameters/wsl2usb_vsock`, which `attach` checks
   (`linux/wsl2usb.c:357-369`).
2. **Windows start:** console: `main()` parses flags into an
   `agent_allowlist_t`, binds the Hyper-V socket to `--vmid`, runs the accept
   loop on the main thread (`agent/main.c:37`). GUI: `WinMain` relaunches
   itself through UAC (unless a GUI window exists: then it raises that one and
   exits), loads the saved choices from HKLM, applies them as the
   allowlist, and starts a watch thread that looks up the WSL VM every 2 s and
   (re)binds the listener (`agent/gui.c:797`, `agent/gui.c:537`).
3. **List:** `wsl2usb list` connects to vsock CID 2 port 3240, sends
   `OP_REQ_DEVLIST`; `op_devlist` enumerates present USB devices
   (CfgMgr32 + parent hub IOCTLs) and returns the allowed ones
   (`agent/agent.c:242`).
4. **Attach:** `wsl2usb attach <busid>` sends `OP_REQ_IMPORT`; `op_import`
   claims the bus ID (`attach_begin`), captures the device (`vbox_open`:
   remove Windows driver, add a VBoxUSBMon filter, cycle the port, claim the
   VBoxUSB stub), replies, and runs `session_run`; WSL writes
   `"port fd devid speed"` to `vhci_hcd`'s `attach` file so the kernel owns
   the socket (`agent/agent.c:265`, `linux/wsl2usb.c:398-415`).
5. **URBs:** `session_run` reads `CMD_SUBMIT`/`CMD_UNLINK`, the backend issues
   `SUPUSB_IOCTL_SEND_URB` on an I/O completion port, completions go back in
   order (`agent/session.c:335`, `agent/dev_vbox.c:583`).
6. **Teardown:** WSL detaches, or the agent shuts the socket down (GUI
   untick or close via `agent_set_allowlist`, Windows removal notification
   in `removal_cb`); `session_run` aborts endpoints, waits up to 15 s for
   outstanding URBs, then `close` releases the device and `attach_end` frees
   the slot (`agent/agent.c:303-313`).
7. **Fast path:** any libusb program loads the installed library (or the
   tree's build with `LD_LIBRARY_PATH=linux/fastpath`). At its first device
   list the library creates a section on the share and connects with
   `OP_REQ_FASTPATH` (`agent/agent.c:317`); without an agent, or with the
   share not mounted (checked with `statfs`, `linux/fastusb.c:242`), it lists
   nothing.
   The device list carries each device's descriptors. From then on its libusb calls
   are requests in the section; the agent opens allowed devices on WinUSB (no
   capture), runs transfers through the backends, and posts completions; the
   program's event handling runs the callbacks
   ([fast path](ARCHITECTURE/fastpath.md)).
- **Threads (Windows):** accept loop; one thread per connection; per
  captured device an IOCP completion thread at `THREAD_PRIORITY_TIME_CRITICAL`
  (`agent/dev_vbox.c:876`) and CfgMgr removal callbacks; GUI: UI thread,
  watch thread, listener thread; per fast path client its connection thread
  polls while busy, and each WinUSB device has a completion thread.
  Cross-thread GUI updates only go through `PostMessageW`
  (`agent/gui.c:99-141`).
- **Configuration:** console flags (`agent/main.c:1-9`); GUI flags
  `--vmid --emulate --no-elevate` (`agent/gui.c:12`); `HKLM\SOFTWARE\wsl2usb`; vsock port
  3240 (`common/usbip_proto.h:35`); in WSL, what `up` installs (State
  ownership above) and `WSL2USB_SHM_DIR` for the library's share.
- **Failure and recovery:** unplug or self re-enumeration (B210 firmware
  load) → removal callback ends the session without cycling the port
  (`agent/dev_vbox.c:685`, `agent/dev_vbox.c:904-910`); URBs that never
  complete → the session state is leaked on purpose rather than freed under a
  late completion (`agent/session.c:375-379`); listener failure → console
  exits 1, GUI rebinds within 2 s (`agent/gui.c:559`).

## Workspace Map

| Path | Contents | Edit rules |
| ---- | -------- | ---------- |
| `agent/` | Windows agent sources, `Makefile`, GUI resources | source of truth |
| `agent/test/` | GUI smoke test and its window driver | test tooling |
| `linux/` | WSL tools, `autoattach.sh`, the fast path library (`fastusb.c`) and its test (`fasttest.c`) | source of truth |
| `linux/test/` | `up-smoke.sh`: `wsl2usb up`/`native`/`uninstall` smoke test | test tooling; changes system files and restores them |
| `common/usbip_proto.h`, `common/fastpath_proto.h` | wire formats shared by both sides | change both sides together |
| `kernel/` | `usbip-vsock.patch`, `build-modules.sh` | patch applies with `-p4` to `drivers/usb/usbip` |
| `bench/` | transport benchmark | research tool |
| `dda/` | DDA feasibility probe | research tool, changes the host with `-Go` |
| `build/` | kernel source, objects, built modules | generated by `make modules`; never edit; ignored |
| `*.exe`, `linux/wsl2usb`, `linux/usbbench`, `linux/fasttest`, `linux/fastpath/`, `bench/hvbench-client`, `bench/shmbench-client`, `agent/gui-res.o` | build outputs | regenerate with `make`; ignored (`.gitignore`) |
| `README.md` | human build/run guide and status | update with user-visible changes |

No tests directories beyond `agent/test/` and `linux/test/`, no migrations,
no vendored code. Outside the tree, `wsl2usb up` installs into
`/usr/local`, `/etc` and `%LOCALAPPDATA%`, and into the containers it is
given (State ownership above).

## Coding Style and Code Design

- **Formatting:** no formatter or linter config exists. Observed and
  consistent: 4-space indent, K&R braces, lines up to ~120 columns,
  `snake_case`, `g_` prefix for file globals, `UPPER_CASE` macros, a header
  comment per file stating purpose and usage, `/* ---- section ---- */`
  separators, comments that explain why (`agent/session.c:1-12`).
- **Warnings:** all C builds use `-Wall -Wextra` (bench: `-Wall`) and build
  with zero warnings; keep it that way.
- **Errors:** USB/IP status fields carry negated Linux errno values
  (`LNX_*`, `agent/device.h:20-32`); import replies use `ST_*`
  (`agent/device.h:38-44`); Windows-side failures are logged with `LOG()`
  (`agent/device.h:129`) and mapped, not propagated as Win32 codes; WSL tools
  print to stderr and exit non-zero.
- **Strings on Windows:** wide (`W`) APIs at Win32 boundaries, UTF-8 inside
  (device names, logs, saved choices) (`agent/dev_vbox.c:1003`,
  `agent/gui.c:106`).
- **Reuse before writing:** `recv_exact`/`send_exact` (`agent/agent.c:196`),
  `prop_string` for device properties (`agent/dev_vbox.c:119`),
  `agent_parse_id` and `agent_id_matches` for VID:PID syntax and matching
  (`agent/agent.c:74`, `agent/agent.c:84`), `LOG()`.
- **Abstractions:** one interface, `struct device_ops`
  (`agent/device.h:80`); no other indirection layers. Fixed-size arrays with
  explicit bounds (`AGENT_MAX_DEVICES`, `AGENT_MAX_ALLOW`) instead of dynamic
  containers outside the URB path.
- **Unenforced/inconsistent:** `bench/hvbench_*` builds with `-Wall` without `-Wextra`;
  nothing checks formatting.

## Verification and Review Map

| Command (repo root unless noted) | Proves | Prerequisites |
| -------------------------------- | ------ | ------------- |
| `make` | agent, GUI, WSL tools build with zero warnings; the fast path library exports every function of the system's libusb and needs no glibc version newer than 2.27 (the build fails otherwise) | MinGW-w64, gcc, `libusb-1.0-0-dev` |
| `make modules` | patched modules for `uname -r`, vermagic checked | kernel build deps, network on first run |
| `sudo ./linux/wsl2usb attach emu-1` with no usbip module loaded (agent running) | `attach` loads the patched modules; `cat /sys/module/usbip_core/parameters/wsl2usb_vsock` prints `1` | `make modules` |
| `./agent/wsl2usb-agent.exe --vmid "$(wslinfo --vm-id -n)" --emulate &` then `./linux/wsl2usb list`, `sudo ./linux/wsl2usb attach emu-1`, `sudo ./linux/usbbench` | console agent, protocol, vhci path; numbers comparable to README | `make modules` |
| `agent/test/gui-smoke.sh` | GUI: a second start leaves the first window serving, offer, attach, untick ends the session, close gives devices back, unelevated GUI cannot change saved choices; prints `PASS` | `make modules`, sudo, no agent or GUI running |
| `linux/test/up-smoke.sh` | `wsl2usb up` sets the distribution up and is a no-op the second time, libusb programs use the fast path by default, without an agent they load and list nothing, `attach` loads the modules, `native` runs on the system's libusb, `uninstall` restores it; with Docker also the library on glibc 2.27, `up`/`uninstall <container>`, a restarted and an unprivileged container; prints `PASS` | `make modules`, sudo, no agent or GUI running, WSLg; Docker for the container steps (pulls `ubuntu:18.04` and this distribution's image once) |
| agent with `--emulate`, then `LD_LIBRARY_PATH=$PWD/linux/fastpath ./linux/fasttest` (or `./linux/fasttest` after `wsl2usb up`) | fast path: libusb semantics (descriptors, transfers, timeouts, cancel, event API) and speed; prints `PASS` | GUI apps enabled in WSL (WSLg), share mounted (`wsl2usb up`) |
| `sudo ./linux/wsl2usb attach emu-1 && sudo ./linux/wsl2usb native ./linux/fasttest` | the same checks on the real libusb over USB/IP (baseline) | `make modules` |
| `make -C bench stream` | raw transport throughput and stalls | none |

- No unit tests and no CI. Hardware behavior (VBoxUSB capture, release,
  streaming) is verified manually with a B210 and recorded in `README.md`.
- **Stale binaries:** while a Windows process holds an `.exe` from the WSL
  tree open through `\\wsl.localhost` (a running GUI or agent, or a pending
  UAC prompt for it), new launches from WSL run the old image even after
  `make`. Check the build time in the first log line.
- **Change → check:** `common/usbip_proto.h` → both builds plus the
  emulated-device run; `agent/agent.c` or `agent/session.c` → emulated-device
  run and `gui-smoke.sh`; `agent/gui.c` → `gui-smoke.sh` plus an elevated
  run without `--vmid` (HCS lookup); `agent/dev_vbox.c` → capture/release of
  a real device; `kernel/` → `make modules`, load, emulated-device run;
  `agent/fastpath.c`, `common/fastpath_proto.h` or `linux/fastusb.c` →
  `fasttest` on both libusbs and `up-smoke.sh`; `agent/dev_emu.c` →
  `fasttest` on both (descriptors, EP2 timeout and cancel);
  `agent/dev_winusb.c` → a WinUSB device on hardware; `linux/wsl2usb.c` →
  `up-smoke.sh` (with Docker), and `wsl2usb up` with no agent running (starts
  the GUI through UAC).
- **Coverage gaps:** HCS lookup, saved choices in HKLM and WSL-restart
  rebinding (need elevation; restart untested); VBoxUSB and WinUSB backends
  without hardware (WinUSB receive streaming ran on a B210, transmit did not);
  isochronous transfers; `wsl2usb` argument parsing; the `/etc/fstab` mount
  across a WSL restart; multi-device sessions; malformed fast path requests;
  containers under Podman.

## Roadmap

Status from `README.md` and tests run on 2026-12-06 and 2026-12-21:

- **Done:** kernel fix; agent and Hyper-V socket transport; emulated
  SuperSpeed device; device enumeration; VBoxUSB capture, control transfers
  and release on a B210; Windows GUI (HCS lookup, forward/unforward,
  smoke test, single instance); libusb fast path over WSLg's shared memory
  (verified with the emulated device and UHD discovery), installed as the
  distribution's default libusb by the one command `wsl2usb up`, with
  configuration descriptors and every libusb function
  ([WSL tools](ARCHITECTURE/linux-tools.md), `linux/test/up-smoke.sh`); the
  fast path in Docker containers (`wsl2usb up <container>`, 2026-12-21).
- **In progress:** the fast path's WinUSB backend on the B210. Firmware load,
  re-enumeration and discovery work (UHD 4.8 in WSL, UHD 4.4 in a container,
  2026-12-21). On a second board (2026-12-22) the FPGA load, codec init and
  receive streaming at 61.44 MS/s with no drops work too, with bulk IN pipes
  on WinUSB's `RAW_IO` policy; transmit streaming is untested
  ([fast path](ARCHITECTURE/fastpath.md) Open Gaps). The first board never
  got past the FPGA load or codec init, natively on Windows too.
- **Open, accepted in README Status:** transmit streaming on real B210 hardware;
  auto-attach across the B210 firmware re-enumeration on hardware;
  background service/autostart (not started); the `/etc/fstab` mount of the
  shared memory across a WSL restart (untested; `up` mounts it if missing).
- **Open, found 2026-12-06:** releasing a B210 that runs UHD firmware at high
  speed left it at "Device Descriptor Request Failed" until replugged (also
  seen 2026-12-05 after an FX3 reset); release cycles the port
  (`agent/dev_vbox.c:839`). Owner: [VBoxUSB backend](ARCHITECTURE/vbox-backend.md).
- **Proposal (not accepted): USB/IP over shared memory.** The libusb fast
  path uses WSLg's shared memory only for libusb programs. Kernel-driver
  devices still go through USB/IP, whose Hyper-V socket carries ~0.3 GB/s
  (48.7 µs round trip) against 55-79 GB/s (0.07 µs) for shared memory
  ([bench](ARCHITECTURE/bench.md)). Keep `vhci_hcd`, hand it one end of an
  in-guest `AF_UNIX` socket pair and relay the other end through shared
  memory to the agent. That removes the transport cap for every device,
  while `vhci`/usbfs/agent thread wake-ups remain: a control round trip
  through the full stack was 142 µs against 48.7 µs of raw transport.
  Owners: [agent core](ARCHITECTURE/agent-core.md),
  [WSL tools](ARCHITECTURE/linux-tools.md). Success check: `usbbench` over
  USB/IP above 1 GB/s each way with the emulated device.
- **Proposals (not accepted):** `op_devlist` (and the fast path's device
  list) sends a configuration descriptor request to every USB device on each
  list and
  `linux/autoattach.sh` lists every 0.3 s; filtering by VID:PID from the
  instance ID before `hub_query` would avoid touching devices that are not
  offered. Success check: autoattach running does not issue requests to
  unlisted devices (hub IOCTL count).

## Development Loop

Frame → Write → Prove → Review → Gate. Findings return to Write;
uncertainty that changes the plan returns to Frame.

Use one subagent per role when available, otherwise distinct labeled
passes. Tester and Verifier report findings and never edit; Coder repairs.

| Role | Stages | Handoff |
| ---- | ------ | ------- |
| Planner | Frame | Goal, observable checks, assumptions, affected files/owners, and plan. |
| Coder | Write | Planned changes or repairs to named findings. |
| Tester | Prove | Commands, results, and behavioral/structural evidence. |
| Verifier | Review + Gate | Evidence-backed findings or verified completion. |

### The loop

1. **Frame:** Inspect the request, code, docs, and conventions before
   planning. Give the goal and each plan step an observable check. When
   using eatmycode, run its Version and Freshness Gate before trusting
   architecture; include versions, migration scope, Index/agent-file
   changes, and verification commands in architecture plans. Resolve
   uncertainty from evidence and record the narrowest supported assumptions.
   Only Planner may ask one focused question, when a required decision
   cannot be discovered or safely inferred and guessing changes the result.
2. **Write:** Apply Coding Discipline. Make the planned change; for a
   repair, address only named findings. Update affected architecture with
   changes to its documented contracts.
3. **Prove:** Run relevant tests and structural checks, retaining observable
   evidence. For architecture work under eatmycode, apply its Architecture
   Verification. Failures and missing, duplicate, or obsolete coverage
   become Coder findings. Re-run affected checks after repairs; never send
   a red result to Review.
4. **Review:** Apply every Review Check as a separate pass over full affected
   files. Use an independent agent or isolated pass for Fit, Dependencies,
   and Security when available. Return findings to Coder, then re-prove
   and re-review the repairs.
5. **Gate:** Confirm completion only when the Definition of Done passes.
   Return unmet criteria to the responsible stage; continue until resolved.
   If an external constraint prevents verification, state the missing
   evidence and remaining work without claiming completion or readiness.

Handoffs are automatic. Continue without pauses for plan approval,
permission to continue, or review/reporting ceremonies. Finish with the
harness's normal concise completion handoff.

### Definition of Done

- **Correctness:** The goal and named checks pass. Tests cover claimed
  behavior; bug fixes have a reproducing regression test. The project
  builds and tests from a fresh clone without local-only dependencies.
  Owning modules' **How to Test** commands pass with evidence.
- **Review:** Every Review Check ran and its completion threshold passes.
- **Contract:** Docs reflect source and let an agent locate owners,
  constraints, and verification commands. When using eatmycode, architecture
  satisfies its Output Contract, verification, and version rules. Public
  names, signatures, errors, and recovery are intelligible. Breaking
  changes, deprecations, dependencies, licenses, and attribution are handled;
  commit or PR text, when present, explains why.
- **Scope:** Changed lines serve the goal and follow Coding Discipline;
  no debugging remnants, commented-out code, secrets, tokens, or local paths
  remain. Test edits follow the inventory and coverage rules below.

### Iterating without thrashing

- Each repair pass targets a named finding; nits alone do not trigger one.
- Two no-change passes force Gate re-evaluation. If Done still fails,
  return the surviving evidence to Frame.
- Three passes against the same finding return to Frame for a new approach.
- Never widen scope to satisfy a finding. Record coding follow-ups under
  **Open Gaps / Roadmap** and keep non-coding work outside architecture.

## Coding Discipline

- Implement only the goal. Prefer the simplest approach that passes its
  checks; simplify code materially larger than the problem.
- Match local style. Avoid speculative features, flexibility, single-use
  abstractions, and checks for impossible conditions.
- Keep edits surgical: no unrelated refactoring, reformatting, or cleanup.
  Remove imports, variables, and functions made unused by this change;
  leave pre-existing dead code alone unless requested.
- Make success concrete: validation rejects invalid input in a named test;
  a regression test fails before a bug fix and passes after; behavior tests
  pass before and after a refactor.

### Before editing tests

Before any test edit, including during Write, inventory the whole suite:
enumerate every test file and case name, then read in full tests whose
subject, fixtures, or assertions touch the change. Use a subagent for broad
inventory when supported. Plan all additions, changes, merges, and removals
from that evidence, citing `file:line`, before executing the test edits.

- **Reuse first:** Extend the test owning the behavior or sharing its
  setup, fixtures, and subject. Add a function/file only if no existing
  owner fits or merging would obscure which case failed.
- **Add only required coverage:** A bug fix needs its regression test;
  a capability needs a test of its claimed behavior. Avoid duplicates.
- **Retire only what changed:** Remove tests of deleted behavior and merge
  new duplicates, citing surviving coverage. Record unrelated suspected
  redundancy under **Open Gaps / Roadmap**.
- **Preserve coverage:** Never delete or weaken tests to turn red green.
  Removal needs evidence that behavior is gone or covered elsewhere;
  coverage of claimed behavior must not decrease.

## Review Checks

Run every check against every change before confirming a code edit is
complete, even when no commit or merge is requested. Keep checks separate.

- **Evidence or no finding:** Cite `file:line` for every finding.
- **Repository authority:** Demand only conventions supported by the tree.
- **Full context:** Read affected files, not only hunks; context can expose
  unreachable code, unused parameters, or hidden duplication.
- **Code and impact:** Review the change, never the author or how it was made.

### 1. Style and Naming

Check indentation and local conventions; leave machine-checkable formatting
to existing formatters/linters and never demand unrelated reformatting.
Mixed indentation is `major`; a consistent new file with the wrong local
indent is `nit`. Compare names with nearby precedents. If the repository
is inconsistent, demand nothing. A local naming mismatch is `nit`; an
inconsistent public name is `major`.

### 2. Duplication

Search distinctive constants, errors, fields, and call sequences, beyond
symbol names, for the same job. Cite both sites and a remedy. Cross-layer
duplication is `major`; small local repetition is `nit`. Similar code with
meaningfully different branches is not duplication.

### 3. Quality

Require followable control flow, errors handled where they occur, and
proportionate abstractions. Swallowed errors, inappropriate prints,
unexplained magic values, and dead branches are `major`. Remove unrequested
configurability, one-caller wrappers, filler comments, debugging remnants,
and unrelated formatting. Missing tests belong to Prove.

### 4. Fit

Read the root architecture and owning module before the diff. Check
language/toolchain constraints, conventions, scope, layering, ownership,
invariants, public-API growth, compatibility, and performance claims against
source. A layering violation or unjustified public API is `major`.
Architectural/public-behavior changes need matching docs in the same change.

### 5. Dependencies

Check manifests/imports, maintenance, supply-chain risk, advisories,
install-time behavior, license, transitive cost, and standard-library
alternatives. An unjustified top-level dependency is `major`; a live
advisory or abandoned upstream is `blocker`. Incomplete evidence does not pass.

### 6. Security

Check defects and widened exposure: unsafe memory access, unchecked sizes
or offsets, integer overflow, traversal, unsafe deserialization, command
construction, committed secrets, and unbounded untrusted input. Trace input
to impact; without a reachable path there is no finding. A real defect is
`major`; a trust-boundary break is `blocker`. Describe fixes without exploit
steps.

### Severity and the completion threshold

| Severity | Effect |
| -------- | ------ |
| `blocker` | Must not confirm completion or merge. |
| `major` | Must be resolved before confirming completion or merging. |
| `nit` | Apply or consciously decline. |
| `info` | Context or a question; no action implied. |

Confirm completion or merge only with no `blocker` or unresolved `major`.
A check that did not run does not pass; explain evidence-backed
inapplicability. Findings feed Write and Gate directly.

## Index

| Subsystem | Owner | Source paths | Responsibility | Go there when | Partners |
| --------- | ----- | ------------ | -------------- | ------------- | -------- |
| USB/IP protocol | [protocol](ARCHITECTURE/protocol.md) | `common/usbip_proto.h` | Wire structs, opcodes, speeds, vsock port | Changing a message, the port or the version | agent core, WSL tools, kernel |
| Windows agent core | [agent core](ARCHITECTURE/agent-core.md) | `agent/agent.{c,h}`, `agent/core.h`, `agent/main.c`, `agent/session.c`, `agent/device.h`, `agent/dev_emu.c`, `agent/Makefile` | Allowlist, device list/import, attached table, URB sessions, listener, console agent, emulated device | Allowlist rules, CLI flags, URB ordering or throughput, new operations | protocol, VBoxUSB backend, GUI, WSL tools |
| VBoxUSB backend | [VBoxUSB backend](ARCHITECTURE/vbox-backend.md) | `agent/dev_vbox.c` | Enumeration and names, capture/release, URB I/O for real devices | A device fails to capture, release or transfer; display names | agent core, GUI |
| Fast path | [fast path](ARCHITECTURE/fastpath.md) | `common/fastpath_proto.h`, `agent/fastpath.c`, `agent/dev_winusb.c`, `linux/fastusb.c`, `linux/fasttest.c` | libusb programs in WSL served through WSLg's shared memory (the distribution's default libusb); descriptors; WinUSB devices without capture | UHD/libusb behavior or speed, the drop-in library and its exports, the WinUSB backend | agent core, VBoxUSB backend, GUI, WSL tools, bench |
| Windows GUI | [GUI](ARCHITECTURE/gui.md) | `agent/gui.c`, `agent/gui.rc`, `agent/gui.manifest`, `agent/test/` | Device picker, saved choices (HKLM), WSL VM lookup and listener, elevation, single instance, close | Window behavior, saved choices, VM discovery, GUI tests | agent core, VBoxUSB backend, WSL tools |
| WSL tools | [WSL tools](ARCHITECTURE/linux-tools.md) | `linux/` (except the fast path's files), `linux/test/` | `wsl2usb up`/uninstall/native (setup on both sides and in Docker containers), list/attach/detach/status, module loading, `autoattach.sh`, `usbbench` | Setting WSL or a container up, the one command, attaching in WSL, vhci sysfs, usbfs benchmarks | protocol, kernel patch, agent core, fast path, GUI |
| Kernel patch | [kernel patch](ARCHITECTURE/kernel-patch.md) | `kernel/` | vsock-safe `usbip_recv()`, module build for the running kernel | New WSL kernel, module load or vermagic errors | WSL tools |
| Transport bench | [bench](ARCHITECTURE/bench.md) | `bench/` | TCP vs Hyper-V socket measurements | Transport performance questions | none |
| DDA probe | [DDA probe](ARCHITECTURE/dda-probe.md) | `dda/` | PCI passthrough feasibility check | Real controller passthrough questions | none |
