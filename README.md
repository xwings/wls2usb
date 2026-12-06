# wsl2usb

USB devices from Windows into WSL2 with low latency and full bandwidth. Built
for a USRP B210 doing 5G network emulation, aimed at any USB device.

Real USB controller passthrough is not possible on Windows 11 Pro: the
hypervisor refuses device assignment (`0xC035001E`, tested with `dda/dda-probe.ps1`).
wsl2usb offers two other ways in:

- **USB/IP over a Hyper-V socket**, for any device and any Linux driver. USB
  requests travel over the VMBus channel between Windows and the WSL VM, with
  no TCP/IP, firewall, or networking mode involved.
- **The fast path**, for programs that use libusb (UHD, SoapySDR drivers,
  ...). A drop-in `libusb-1.0.so.0` hands each libusb call to the Windows agent
  through memory that both sides map, borrowed from WSLg. The agent runs the
  transfer on the device's own Windows WinUSB driver, so the device is not
  captured and its driver is not swapped. A request and its answer cross
  between WSL and Windows in under a microsecond.

```
 WSL2 (Linux)                                   Windows
 ┌───────────────────────────────┐  Hyper-V    ┌──────────────────────────────────┐
 │ app (any Linux driver/libusb) │  socket     │ wsl2usb-agent.exe / -gui.exe     │
 │ usbfs / USB core              │  (VMBus)    │ (native C, I/O completion ports) │
 │ vhci-hcd + patched usbip-core ◄─────────────► USB/IP server                    │
 │                               │             │                                  │
 │ libusb app (UHD, ...)         │  shared     │                                  │
 │ linux/fastpath/libusb-1.0.so.0◄═════════════► fast path server                 │
 └───────────────────────────────┘  memory     │  ├ emulated test device          │
                                    (WSLg)     │  ├ WinUSB backend (no capture)   │
                                               │  └ VBoxUSB backend (captures via │
                                               │    usbipd-win's signed drivers)  │
                                               └──────────────────────────────────┘
```

## Status

| Piece | State |
|---|---|
| Kernel fix (`kernel/`) | built for 6.6.87.2, loaded, verified |
| Agent + Hyper-V socket transport | verified end to end |
| Emulated SuperSpeed device | verified (numbers below); EP2 holds transfers for timeout and cancel tests |
| VBoxUSB backend (real devices) | verified on a B210: capture in 0.36-0.47 s, control transfers (UHD firmware upload, EEPROM), release; **bulk streaming not yet tested**; on 2026-12-06 a release left the B210 at "Device Descriptor Request Failed" until replugged |
| Device enumeration | verified on real hardware |
| Auto-attach / re-enumeration (B210 firmware load) | `linux/autoattach.sh` follows the B210 to SuperSpeed after its firmware load; the agent now ends a session as soon as Windows reports the device removed (written, not yet tested on hardware) |
| Windows GUI (`wsl2usb-gui.exe`) | verified: finds the WSL VM by itself, forwards/unforwards the emulated device and a B210 (capture 375 ms; unticking ended the WSL session), smoke test `agent/test/gui-smoke.sh`; following a WSL restart not yet tested |
| Fast path (libusb over shared memory) | verified with the emulated device: `linux/fasttest` passes the same checks as the real libusb, UHD 4.8 runs on it (`uhd_find_devices --args type=b200`), the GUI shows and ends its sessions |
| Fast path WinUSB backend (real devices without capture) | written, **not yet run on hardware** (the B210 needs a replug) |
| Background service / autostart | not started |

Measured with the same libusb test program (`linux/fasttest`) against the
emulated device, Ryzen 9 9950X, WSL 2.6.2, 2026-12-06:

| | Real libusb over USB/IP | Fast path |
|---|---|---|
| Control request round trip | p50 141.5 µs, p99 215 µs | p50 **0.3 µs**, p99 0.7 µs |
| Bulk IN 512 B, one at a time | p50 143 µs | p50 **0.3 µs** |
| Bulk IN, 16 KiB × 32 in flight | 486 MB/s | **35-36 GB/s** |
| Bulk OUT, 16 KiB × 32 | 264 MB/s | **80-83 GB/s** |
| Full duplex, 16 KiB × 32 each way | 325 MB/s in and out | **32.5 GB/s** in and out |

The emulated device answers instantly, so these numbers are the software path
alone; with real hardware the USB bus and the Windows USB stack add their own
time, as they would natively. A B210 at its maximum (61.44 MS/s sc16) needs
246 MB/s each way at once. The raw channels underneath: the Hyper-V socket
carries ~0.3 GB/s each way with 48.7 µs round trips; WSLg's shared memory
55-79 GB/s with 0.07-0.09 µs round trips (`make -C bench shm`).

## Layout

| Path | What |
|---|---|
| `kernel/usbip-vsock.patch` | `usbip_recv()` without `MSG_WAITALL` on vsock (hv_sock rejects it above 16 KiB) |
| `kernel/build-modules.sh` | builds patched `usbip-core.ko` / `vhci-hcd.ko` for the running WSL kernel |
| `agent/` | Windows agent (cross-compiled with MinGW-w64): `wsl2usb-agent.exe` (console) and `wsl2usb-gui.exe` (device picker); both serve USB/IP and the fast path |
| `agent/fastpath.c`, `agent/dev_winusb.c` | fast path server and its WinUSB backend |
| `agent/test/` | GUI smoke test (`gui-smoke.sh`) and its window driver (`guictl.c`) |
| `linux/wsl2usb.c` | `list` / `attach` / `detach` / `status` / `fastpath` |
| `linux/fastusb.c` | the fast path's drop-in libusb, built as `linux/fastpath/libusb-1.0.so.0` |
| `linux/fasttest.c` | libusb checks and speed test; runs on the real libusb and on the fast path |
| `linux/usbbench.c` | latency and throughput through usbfs |
| `common/usbip_proto.h`, `common/fastpath_proto.h` | USB/IP and fast path wire formats |
| `bench/` | transport benchmarks: TCP vs Hyper-V socket, and shared memory through WSLg's virtio-fs share (`make -C bench shm`) |
| `dda/dda-probe.ps1` | checks whether the host allows PCI device assignment |

## Build

```sh
sudo apt install gcc-12 gcc-mingw-w64-x86-64 flex bison bc libelf-dev libssl-dev libusb-1.0-0-dev
make            # agent/wsl2usb-agent.exe, agent/wsl2usb-gui.exe, linux/wsl2usb, linux/usbbench,
                # linux/fastpath/libusb-1.0.so.0, linux/fasttest
make modules    # patched USB/IP modules for `uname -r` (rerun after WSL kernel updates)
```

## Run

Start the agent on Windows (the GUI or the console agent, below) and choose
which devices WSL may use. Then use them through either path.

### The fast path (libusb programs such as UHD)

For a device that Windows runs on its WinUSB driver (a B210 with Ettus's
driver package is one). No kernel modules and no capture are needed, and
administrator rights should not be either (not yet verified on hardware).

```sh
sudo ./linux/wsl2usb fastpath       # once per boot: mounts WSLg's shared memory at /mnt/wsl2usb-shm
LD_LIBRARY_PATH=$PWD/linux/fastpath uhd_usrp_probe --args type=b200
```

Every libusb program started with that `LD_LIBRARY_PATH` uses the fast path;
others are unaffected. `--args type=b200` keeps UHD from also searching the
network for Ethernet USRPs, which hung for over 30 s on the test machine with
or without the fast path. The fast path needs GUI apps enabled in WSL
(`guiApplications`, on by default), because the shared memory belongs to WSLg.
The GUI shows such a device as "Attached to WSL (fast path)"; unticking it ends
the program's access at once.

Limits: libusb programs only (no kernel drivers); bulk, interrupt and control
transfers (no isochronous); devices on WinUSB or the emulated one;
`libusb_reset_device` aborts transfers instead of resetting the bus;
configuration descriptors, hotplug and `libusb_get_pollfds` are not available.
The shared memory is WSLg's internal mechanism, so a WSL update could change it;
USB/IP keeps working regardless.

### USB/IP (any device, any Linux driver)

```sh
# WSL: load the patched modules (again after every WSL restart)
sudo modprobe usbcore
sudo insmod build/kernel/out/$(uname -r)/usbip-core.ko
sudo insmod build/kernel/out/$(uname -r)/vhci-hcd.ko

sudo ./linux/autoattach.sh          # attach every offered device, and keep following them
sudo ./linux/wsl2usb attach <busid> # or one at a time
```

Real devices need usbipd-win installed (wsl2usb uses its signed VBoxUSB
drivers) and an agent running as administrator: attaching unloads the device's
Windows driver.

### The GUI

Start `agent/wsl2usb-gui.exe` from WSL or Explorer; it asks for administrator
rights through UAC. It lists the USB devices plugged into Windows: tick a device
to offer it to WSL, untick it to give it back to Windows (its WSL session ends,
on either path). Choices are remembered by VID:PID in `HKLM\SOFTWARE\wsl2usb`
(only administrators can change them), so they survive replugging and a B210's
re-enumeration after its firmware load. The GUI finds the WSL VM itself and
checks again every 2 s, so it should pick up a restarted WSL on its own (not
yet tested, see Status). Closing the window gives every attached device back to
Windows.

### The console agent

```sh
# bound to this WSL VM (the ID changes on every WSL restart)
./agent/wsl2usb-agent.exe --vmid "$(wslinfo --vm-id -n)" --allow 2500:0020 --allow 04b4:00f3 &

./linux/wsl2usb list
sudo ./linux/wsl2usb attach <busid>
sudo ./linux/wsl2usb detach <port>
```

The console agent offers only allowlisted devices (`--allow VID:PID`,
`--allow-busid BUS-PORT`). For WinUSB devices on the fast path it should not
need to run as administrator (not yet verified on hardware).

### Testing without hardware

Start the agent with `--emulate`, then:

```sh
LD_LIBRARY_PATH=$PWD/linux/fastpath ./linux/fasttest     # fast path; ends with PASS
sudo ./linux/wsl2usb attach emu-1 && sudo ./linux/fasttest # the same checks over USB/IP
sudo ./linux/usbbench                                     # usbfs numbers over USB/IP
```

For the GUI, `agent/test/gui-smoke.sh` runs an unattended test.

## Licensing note

The VBoxUSB capture sequence and IOCTL interface follow usbipd-win
(GPL-3.0-only); the kernel patch is against GPL-2.0 Linux code. The fast path's
`libusb-1.0.so.0` is a separate implementation of libusb's API, compiled against
libusb's public header.
