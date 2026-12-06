---
eatmycode_version: "1.2.0"
---

# VBoxUSB backend

## Goal

Owns real USB devices on Windows: enumerating them with their bus IDs and
display names, capturing one from its Windows driver onto usbipd-win's
VBoxUSB driver, forwarding URBs to it with overlapped I/O on an I/O completion
port, and releasing it back to Windows. Not owned: deciding which devices may
be captured ([agent core](agent-core.md) allowlist), URB ordering and replies
(`agent/session.c`), the UI ([Windows GUI](gui.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done` for what has been tried on hardware: enumeration; capture of a B210
(0.36-0.47 s in `README.md`, 375 ms on 2026-12-06 through the GUI); control
transfers including UHD firmware upload and EEPROM reads; release. Bulk
streaming on real hardware is not yet tested (`README.md`). On 2026-12-06,
releasing a B210 that ran UHD firmware at high speed (`2500:0020`, bus ID
`7-3`) left it at "Unknown USB Device (Device Descriptor Request Failed)"
until replugged; the same state was seen on 2026-12-05 after an FX3 reset.

## Code Structure

| File | Role |
| ---- | ---- |
| `agent/dev_vbox.c` | VBoxUSB/VBoxUSBMon IOCTL definitions, CfgMgr32 and hub helpers, enumeration, capture/release, URB I/O. |

## Language and Conventions

C (gnu11, MinGW-w64), CfgMgr32 (`CM_*W`), hub IOCTLs from `usbioctl.h`,
overlapped `DeviceIoControl` with an I/O completion port. Wide strings at the
Win32 boundary, UTF-8 in `device_t` (`agent/dev_vbox.c:1003`). The capture and
release sequence and the IOCTL structures follow usbipd-win (GPL-3.0-only),
named in the file header (`agent/dev_vbox.c:1-11`); layout is pinned by
`_Static_assert`s (`agent/dev_vbox.c:79-81`).

## Design and Invariants

- **Bus IDs:** `<hub>-<port>` from the device's `LocationInfo`
  (`Port_#0003.Hub_#0002` → `2-3`), the scheme usbipd-win uses
  (`agent/dev_vbox.c:130`). Enumeration skips composite children (`&MI_`),
  VBoxUSB stubs (`80EE:CAFE`) and hubs (`agent/dev_vbox.c:292-312`), so a
  captured device disappears from `vbox_list` while its session runs.
- **Device info:** from the parent hub's view of the port, not from the
  device's driver: speed (SuperSpeed+ reported as SuperSpeed for `vhci_hcd`),
  descriptor fields, the raw 18-byte device descriptor (`device_t.dev_desc`)
  and configuration descriptor 0 up to 4 KiB (`device_t.cfg_desc`,
  `cfg_len`), both for the [fast path](fastpath.md)'s device list, and
  interface classes parsed from the configuration descriptor for display
  (`agent/dev_vbox.c:188-265`). This sends a GET_DESCRIPTOR request to every
  listed device. The fast path also uses this enumeration to find the
  devices it opens with the WinUSB backend.
- **Display name** (`device_name`, `agent/dev_vbox.c:272`): Windows' name when
  a vendor driver package (`oem*.inf`) supplied it, otherwise the product
  string the device reports, because inbox drivers give generic names ("USB
  Composite Device"). Observed 2026-12-06: the B210's own string is
  "WestBridge" while its `oem41.inf` name is "Ettus Research LLC B200/B210".
  Control characters become spaces (`agent/dev_vbox.c:992-994`): the device
  chooses the string, and it ends up in logs and the GUI's saved choices.
- **Capture** (`vbox_open`, `agent/dev_vbox.c:923`): remove the device's
  driver stack (`CM_Query_And_Remove_SubTreeW`, vetoed if Windows is using
  it), add a VBoxUSBMon capture filter matching VID/PID/revision/class and
  port, cycle the port, wait up to 10 s for the `80EE:CAFE` stub, claim it,
  start the completion thread, register a removal notification last.
- **Release** (`release`, `agent/dev_vbox.c:900`): stop I/O, remove the stub,
  drop the filter, cycle the port so the Windows driver binds again; when the
  device already left the bus (unplug or self re-enumeration such as a B210
  firmware load) only drop the filter.
- **URBs:** control requests that change driver state (SET_CONFIGURATION,
  SET_INTERFACE, CLEAR_FEATURE(HALT)) go through dedicated IOCTLs
  synchronously (`agent/dev_vbox.c:592-612`); other control transfers carry
  the setup packet in front of the data (`XFER_MSG`); ISO URBs are split into
  requests of at most 8 packets with 16-bit offsets
  (`agent/dev_vbox.c:524`). Remote wakeup is hidden from the configuration
  descriptor, as usbipd-win does (`agent/dev_vbox.c:481`).
- **Cancel:** VBoxUSB can only abort a whole endpoint, so unlinks are counted
  and the endpoint is aborted once every pending URB on it was unlinked
  (usbipd-win's holdoff, `agent/dev_vbox.c:663`).
- **Device gone:** Win32 errors meaning "not connected" and the CfgMgr
  removal callback end the session at once (`agent/dev_vbox.c:405`,
  `agent/dev_vbox.c:685`), so WSL drops the old device before a re-enumerated
  one appears. A URB without a session (fast path) only reports `-ENODEV`
  (`agent/dev_vbox.c:413`).
- **Concurrency:** one completion thread per captured device at
  `THREAD_PRIORITY_TIME_CRITICAL`; synchronous IOCTLs use an event with the
  low bit set so they never post to the port (`agent/dev_vbox.c:371`); the
  removal callback must not be unregistered from inside itself
  (`agent/dev_vbox.c:718-725`).
- **Privileges:** removing the driver stack, the VBoxUSBMon filter and port
  cycling need administrator rights; listing does not.

## Key Types and Entry Points

1. `vbox_list` (`agent/dev_vbox.c:330`): present devices with info and names;
   caller frees each with `vbox_device_free`.
2. `vbox_device_create` (`agent/dev_vbox.c:351`): the device at a bus ID, or
   NULL.
3. `vbox_open` (`agent/dev_vbox.c:923`): capture; returns `ST_OK`,
   `ST_NODEV`, `ST_DEV_BUSY` (Windows veto) or `ST_DEV_ERR`.
4. `vbox_submit` (`agent/dev_vbox.c:583`): starts one URB; always leads to one
   `session_complete`.
5. `vbox_cancel` (`agent/dev_vbox.c:663`): unlink handling.
6. `release` (`agent/dev_vbox.c:900`) via `vbox_close`
   (`agent/dev_vbox.c:969`): gives the device back.
7. `hub_query` (`agent/dev_vbox.c:188`): speed, descriptor and interface data.
8. `device_name` (`agent/dev_vbox.c:272`): display name rule.
9. `vbox_t` (`agent/dev_vbox.c:87`): per-device capture state.
10. `vbox_available` (`agent/dev_vbox.c:358`): whether VBoxUSBMon is installed.

## Interactions

- [Agent core](agent-core.md): called through `device_ops` and the
  `vbox_*` functions declared in `agent/device.h:119-122`; calls
  `session_complete`, `session_abort`, `urb_in_buffer` back.
- [Windows GUI](gui.md): calls `vbox_list` for its table and uses
  `device_t.desc` and the interface classes (keyboard/mouse warning).
- External: usbipd-win's VBoxUSB and VBoxUSBMon drivers (major version 5,
  `agent/dev_vbox.c:43-44`), the Windows USB hub driver.

## How to Test

Needs real hardware, usbipd-win installed, and an elevated agent (the GUI
elevates itself). From WSL with the modules loaded:

```sh
./agent/wsl2usb-gui.exe          # approve UAC, tick the device
sudo ./linux/wsl2usb attach 7-3  # "attached 7-3 (2500:0020, high speed) on vhci port 0"
sudo lsusb -v -d 2500:0020       # descriptors read through the forwarded device
```

Untick the device in the GUI: WSL's `./linux/wsl2usb status` shows `no
devices attached`; the agent log shows `released 7-3`; Windows lists the
device again (`powershell.exe Get-PnpDevice -PresentOnly`). Agent log lines to
expect during capture: `capture 7-3: unloading Windows driver`, `filter
added, re-enumerating`, `claimed on VBoxUSB in N ms`. Listing alone works
unelevated (`./agent/wsl2usb-agent.exe --vmid ... --allow-all` then
`./linux/wsl2usb list`).

Gaps: no automated test; bulk streaming, ISO and the holdoff cancel path are
untested on hardware.

## Review and Refactor Guide

- **Capture/release changes:** compare with usbipd-win's `ConnectedClient.cs`
  and `RestartingDevice.cs`; test capture and release on a real device and
  check it returns to its Windows driver.
- **Release port cycle:** the B210 failure above starts from `restart`
  (`agent/dev_vbox.c:839`); any fix must keep devices that do re-enumerate
  normally working and must not cycle a device that already left the bus.
- **Enumeration cost:** `hub_query` talks to every device on every list; see
  the root Roadmap proposal before adding more per-device queries.
- **Forbidden coupling:** no allowlist logic here; the agent core decides.

## Open Gaps / Roadmap

- B210 left at "Device Descriptor Request Failed" after release (2026-12-05,
  2026-12-06); needs investigation of the release port cycle for FX3 devices.
- Bulk streaming at B210 rates on real hardware not yet measured.
- ISO transfers untested on hardware.
