---
eatmycode_version: "1.2.0"
---

# Windows GUI

## Goal

Owns `wsl2usb-gui.exe`: a window that lists the USB devices plugged into
Windows with a checkbox each, turns the ticked ones (by VID:PID) into the
agent's allowlist, remembers them in `HKLM\SOFTWARE\wsl2usb`, finds the WSL VM
by itself and keeps the Hyper-V socket listener bound to it, asks for
elevation, runs once (a second start shows the first window), and gives
attached devices back to Windows on exit. `wsl2usb up` in WSL starts it and
keeps a copy in `%LOCALAPPDATA%\Programs\wsl2usb` with a Start-menu entry
([WSL tools](linux-tools.md)). Also owns the GUI test tooling in
`agent/test/`. Not owned: USB/IP serving and sessions
([agent core](agent-core.md)), device capture and names
([VBoxUSB backend](vbox-backend.md)), attaching in WSL
([WSL tools](linux-tools.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done`, with untested paths named. Verified 2026-12-06 on the build from
12:15:22:

- `agent/test/gui-smoke.sh` prints `PASS` (unelevated, emulated device):
  a second start exits and leaves the first window serving, offer, attach
  from WSL shows "Attached to WSL", untick frees the vhci port, close asks and
  then frees the port, and the unelevated GUI could not change the saved
  choices (re-run 2026-12-06 after the single-instance change).
- Elevated (through a UAC-approved harness): HCS lookup without `--vmid`
  found the VM and the status line matched `wslinfo --vm-id -n`; ticking
  stored `1209:0001 Emulated loopback device` in `HKLM\SOFTWARE\wsl2usb`
  (`Forward`), a restarted GUI showed it ticked and offered, unticking
  emptied the value.
- Earlier build of the same day, elevated: a B210 ticked, attached from WSL
  (captured in 375 ms), unticked: the session ended and WSL lost the device.
  The release then left the B210 unusable until replugged; that is a
  [VBoxUSB backend](vbox-backend.md) issue.
- Keyboard warning shown for a boot keyboard; "No" leaves it unoffered.

Not yet verified: following a WSL restart (a test cannot restart WSL from
inside WSL), and an elevated start from a `\\wsl.localhost` path after the
UAC prompt (the prompt appeared without the zone warning; nobody approved
it).

## Code Structure

| File | Role |
| ---- | ---- |
| `agent/gui.c` | Window, device table, saved choices, WSL VM lookup, listener lifecycle, self-elevation, close sequence. |
| `agent/gui.rc` | Embeds the manifest as resource 1, type 24. |
| `agent/gui.manifest` | `asInvoker`, Common Controls 6, system DPI awareness. |
| `agent/test/guictl.c` | Drives a running GUI from scripts (rows, tick, wait, status, dialogs, close). |
| `agent/test/gui-smoke.sh` | Hardware-free, UAC-free end-to-end GUI test. |

## Language and Conventions

C (gnu11) Win32 with `UNICODE` defined (`agent/gui.c:22-23`); wide APIs at
the boundary, UTF-8 inside. No resource dialogs: controls are created in code
(`agent/gui.c:611`) and laid out in `layout` (`agent/gui.c:667`), scaled by
system DPI through `S()` (`agent/gui.c:95`). Root style rules apply.
Cross-thread communication only through `PostMessageW` with malloc'd strings
that the UI thread frees (`agent/gui.c:99-141`). VID:PID matching reuses
`agent_id_matches` from the core (`agent/gui.c:145-151`).

## Design and Invariants

- **Threads:** the UI thread owns the controls, `g_rules` and `g_rows`; the
  watch thread owns `g_ls`, `g_ls_thread` and `g_ls_vmid`
  (`agent/gui.c:89-93`); core hooks run on any thread and only post
  messages.
- **Saved choices** (`agent/gui.c:166-222`): `HKLM\SOFTWARE\wsl2usb`, value
  `Forward`, `REG_MULTI_SZ` with one `VID:PID name` (or `VID:*`) per string.
  HKLM because only administrators may change which devices the elevated GUI
  hands to WSL; a file in the user's profile could be rewritten by any program
  the user runs, which would then attach the device from WSL. An unelevated GUI
  reads the choices but cannot save them (logged as "needs administrator
  rights"); the manifest disables registry virtualization, so that write
  cannot land in a per-user copy. Every change is saved, then applied with
  `agent_set_allowlist`, which ends sessions of devices no longer offered
  (`agent/gui.c:270-271`).
- **Rows:** attached devices come from `agent_sessions` (Windows hides them
  while captured), present ones from `vbox_list`, plus `emu-1` with
  `--emulate`; sorted by bus ID (`agent/gui.c:297-352`). Checkbox = choice;
  State = "Windows", "Offered to WSL", "Attached to WSL", "Attached to WSL
  (fast path)" or "Returning to Windows" (`agent/gui.c:408-411`). Unticking
  ends fast path sessions the same way as USB/IP ones: the device was
  released 4 ms after the untick while a client streamed (2026-12-06).
- **Ticks:** `LVN_ITEMCHANGED` posts `WM_APP_TOGGLE` with the VID:PID, never
  a row index, because a refresh may rebuild the list first
  (`agent/gui.c:735-746`); notifications caused by `refresh_list` are ignored
  through `g_refreshing`. Unticking removes every rule matching the device,
  including a `VID:*` (`agent/gui.c:262-267`). Ticking a device with a boot
  keyboard or mouse interface asks first (`agent/gui.c:241-252`).
- **Refresh:** device changes (`DBT_DEVNODES_CHANGED`), session changes and
  ticks refresh at most `REFRESH_MS` after the first event
  (`agent/gui.c:369-378`). Restarting the timer on each event starved the
  list for 20 s while a B210 kept failing to enumerate (2026-12-06).
- **WSL VM lookup** (`wsl_vms`, `agent/gui.c:467`): `HcsEnumerateComputeSystems`
  over all compute systems, keeping objects with `Owner` `"WSL"` and
  `SystemType` `"VirtualMachine"`, and taking `RuntimeId` (upper-cased like
  `wslinfo --vm-id`). Observed document, elevated, 2026-12-06:
  `[{"Id":"5B6A8FA9-…","SystemType":"VirtualMachine","Owner":"WSL","RuntimeId":"5b6a8fa9-…","State":"Running"}]`.
  Unelevated, HCS fails with `0x8037011B` (`HCS_E_ACCESS_DENIED`).
- **Listener lifecycle** (`watch_thread`, `agent/gui.c:537`): every 2 s; stops
  the listener when its VM is gone or its accept loop ended; binds to the
  first VM that accepts; retries a VM that failed only after 10 s; keeps the
  current listener when a lookup fails. Closing the socket from the watch
  thread ends the listener's `accept` (`agent/gui.c:524-534`). WSL lets only
  SYSTEM and the VM's owning user bind Hyper-V sockets on its VM
  (`D:P(A;;FA;;;SY)(A;;FA;;;<user SID>)`, microsoft/WSL
  `HcsVirtualMachineBackend.cpp`), so with several users' WSL VMs running the
  GUI can only bind its own user's.
- **One instance** (`show_running`, `agent/gui.c:759`): only one GUI can
  serve the VM, so a start that finds a `wsl2usb` window restores and raises
  it and exits 0. The check runs before elevating, so a second start costs no
  UAC prompt; two starts within the same moment can still both pass it.
- **Elevation** (`relaunch_elevated`, `agent/gui.c:772`): the manifest is
  `asInvoker` because WSL interop cannot start a `requireAdministrator`
  program (it failed with "Invalid argument"); the GUI relaunches itself with
  `ShellExecuteExW("runas")` and `SEE_MASK_NOZONECHECKS`, which suppresses the
  "Open File - Security Warning" shown for `\\wsl.localhost` paths.
  `--no-elevate` skips this for tests.
- **Close** (`begin_close`, `agent/gui.c:592`): asks if devices are attached,
  empties the agent allowlist (not the saved choices), ignores ticks still
  queued (`agent/gui.c:707-711`), and destroys the window when no session
  remains or after 30 s.
- **Trust:** the HCS JSON is parsed with bounded copies, honoring escapes
  (`agent/gui.c:423-464`); device names are single-line
  ([VBoxUSB backend](vbox-backend.md)); saved entries that do not parse are
  logged and dropped (`agent/gui.c:186-190`).

## Key Types and Entry Points

1. `WinMain` (`agent/gui.c:797`): flags `--vmid`, `--emulate`, `--no-elevate`;
   exits 0 when another instance runs, 2 on bad flags, 1 if elevation,
   Winsock or the watch thread fail.
2. `wnd_proc` (`agent/gui.c:682`): all UI events and app messages.
3. `toggle` (`agent/gui.c:224`): applies a tick; saves and applies rules.
4. `refresh_list` / `collect_rows` (`agent/gui.c:380`, `agent/gui.c:313`).
5. `watch_thread` (`agent/gui.c:537`) and `wsl_vms` (`agent/gui.c:467`).
6. `begin_close` (`agent/gui.c:592`).
7. `show_running` / `relaunch_elevated` (`agent/gui.c:759`,
   `agent/gui.c:772`).
8. `load_rules` / `save_rules` (`agent/gui.c:170`, `agent/gui.c:196`).
9. `guictl` (`agent/test/guictl.c:191`): `rows`, `tick`, `wait`, `status`,
   `dialog`, `answer`, `close`; exit 1 on a failed check, 2 on usage or
   when no GUI window exists.

## Interactions

- [Agent core](agent-core.md): `agent_init`, `agent_set_allowlist`,
  `agent_sessions`, `agent_listen`/`agent_serve`, `agent_enable_emulation`,
  `agent_id_matches`, `agent_log_hook`, `agent_change_hook`.
- [VBoxUSB backend](vbox-backend.md): `vbox_list`, `vbox_device_free`,
  `vbox_available` (read-only queries), `device_t.desc`, interface classes.
- [WSL tools](linux-tools.md): `wsl2usb up` starts the GUI (unelevated, so it
  asks for UAC itself) and waits for its listener; the user (or
  `autoattach.sh`) attaches what the GUI offers. The GUI never runs commands
  in WSL.
- External: `computecore.dll` (HCS), `comctl32.dll` v6, UAC, the registry.
- `guictl` uses `FindWindowW(L"wsl2usb")` and ListView messages with memory
  allocated in the GUI process, so it must run at the GUI's integrity level
  (`agent/test/guictl.c:26-60`).

## How to Test

Automated, from the repository root in WSL, with the modules loaded, sudo,
and no agent or GUI running:

```sh
agent/test/gui-smoke.sh     # last line: PASS
```

It builds what it needs and runs the GUI with
`--no-elevate --emulate --vmid "$(wslinfo --vm-id -n)"`.

Manual, elevated (approve UAC): run `./agent/wsl2usb-gui.exe` without
`--vmid`; the status line reads `Serving WSL VM <ID> (vsock port 3240)` with
the same ID as `wslinfo --vm-id -n`. Tick a device and check
`reg.exe query 'HKLM\SOFTWARE\wsl2usb' /v Forward`; restart the GUI and the
device is still ticked. Attach it from WSL and untick it: WSL's
`./linux/wsl2usb status` reports `no devices attached`. To script an
elevated GUI, run `guictl.exe` elevated too.

Pitfalls seen 2026-12-06:

- While any Windows process holds `agent/wsl2usb-gui.exe` open through
  `\\wsl.localhost` (a running GUI, or a pending UAC prompt for it), new
  launches from WSL run the old image even after `make`. The GUI's first log
  line shows its build time; the smoke test's last step fails on an old build.
- PowerShell UI Automation does not expose this ListView (it shows a "Pane");
  use `guictl`.

Gaps: WSL restart following; multiple WSL VMs; the input-device warning has
no automated test (needs a HID device); persistence is checked only in
elevated manual runs; layout at high DPI not checked.

## Review and Refactor Guide

- **UI changes:** keep the threading rule (only the UI thread touches
  controls and rules); run `gui-smoke.sh`, and update `guictl` if columns or
  state texts change (the smoke test matches them literally).
- **VM lookup changes:** keep binding to a specific VM ID, never the Hyper-V
  wildcard. Re-test elevated without `--vmid`.
- **Saved choices:** keep them in an administrator-only location; extend the
  `Forward` format compatibly so existing values still load.
- **Forbidden coupling:** no URB or capture logic in `gui.c`; go through
  `agent.h`, plus the backend's read-only `vbox_list`/`vbox_available`.

## Open Gaps / Roadmap

- Following a WSL restart is untested.
- Elevated start from a `\\wsl.localhost` path not yet confirmed; `wsl2usb up`
  starts the copy on the Windows drive instead.
- Device enumeration runs on the UI thread; a slow hub IOCTL stalls the
  window.
- No tray icon or autostart (`README.md`: background service not started).
