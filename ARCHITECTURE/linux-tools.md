---
eatmycode_version: "1.2.0"
---

# WSL tools

## Goal

Owns the WSL-side user space:

- `linux/wsl2usb`:
  - `up`, the one command that links the distribution with Windows. It
    installs the fast path as the distribution's libusb, puts `wsl2usb` on
    PATH, mounts WSLg's shared memory, keeps a Windows copy of the GUI with a
    Start-menu entry, starts the GUI if no agent answers, and lists the
    devices. `up <container>...` also sets those running Docker containers up
    for the fast path.
  - `list`, `attach` (hands the connected vsock socket to `vhci_hcd` and loads
    the patched modules if needed), `detach` and `status`.
  - `native`: runs a program on the system's libusb.
  - `uninstall`: undoes `up`; `uninstall <container>...` undoes it in those
    containers only.
- `linux/autoattach.sh`: keeps attaching offered devices, for example across
  a B210's re-enumeration.
- `linux/usbbench`: latency and throughput through usbfs.
- `linux/test/up-smoke.sh`: the smoke test for `up`.

The drop-in libusb and `fasttest` belong to the [fast path](fastpath.md),
though `linux/Makefile` builds them. Not owned: the kernel modules
([kernel patch](kernel-patch.md)) and the Windows agent
([agent core](agent-core.md), [GUI](gui.md)).

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

- **`done`** for `list`, `attach`, `detach`, `status` and `usbbench`
  (verified with the emulated device and a B210; see `README.md`).
- **`done`** for `up`, `native`, `uninstall` and module loading in `attach`.
  `linux/test/up-smoke.sh` passed on 2026-12-06 with the console agent and
  the emulated device. With no agent running, `wsl2usb up` started the GUI's
  Windows copy through UAC; the GUI found the VM by itself and `up` listed
  its devices. A second `up` took 49 ms.
- **`done`** for `up <container>` and `uninstall <container>`, 2026-12-21:
  `linux/test/up-smoke.sh` passed with Docker 29.10.2 (throwaway `debian:13`
  containers, privileged and not). On a privileged throwaway container of the
  5Ghoul image (Ubuntu 18.04, UHD 4.4, host network), `up` took 0.5 s, and
  the image's UHD found the B210 through the fast path.
- **Not yet tested:**
  - `autoattach.sh` following a B210 through its firmware re-enumeration, on
    hardware.
  - The `/etc/fstab` mount across a WSL restart. `mount -a` semantics were
    not exercised either, because the share was already mounted.

## Code Structure

| File | Role |
| ---- | ---- |
| `linux/wsl2usb.c` | `up`, `list`, `attach`, `detach`, `status`, `native`, `uninstall`, each `up`/`uninstall` optionally for Docker containers; `--port`. |
| `linux/autoattach.sh` | Polls `wsl2usb list` every 0.3 s and attaches matching devices. |
| `linux/usbbench.c` | usbfs latency and bulk throughput benchmark (defaults to `1209:0001`, EP1). |
| `linux/test/up-smoke.sh` | `up`/`native`/`uninstall`/module-loading smoke test with the emulated device, plus `up`/`uninstall <container>` with Docker. |
| `linux/Makefile` | Builds `wsl2usb`, `usbbench`, and the fast path's `fastpath/libusb-1.0.so.0` (with its export check) and `fasttest`. |

## Language and Conventions

- **Languages:** C (gnu11) with `-Wall -Wextra` (`linux/Makefile:2`), and bash
  with `set -euo pipefail` in the test and `set -u` in `autoattach.sh`.
- **Errors:** go to stderr with a non-zero exit.
- **Root:** `attach`, `detach` and `uninstall` need root.
  - `up` runs again through `sudo` only when the distribution still needs
    setting up (`as_root`, `linux/wsl2usb.c:821`).
  - `uninstall` always re-runs itself through `sudo`.
- **Child processes:** `run` (`linux/wsl2usb.c:140`) starts them without a
  shell, so no command line is ever built from strings.

## Design and Invariants

- **Agent connection:** vsock CID 2 (host), port 3240, with 128 KiB socket
  buffers, which the kernel doubles to the hv_sock maximum
  (`linux/wsl2usb.c:86-107`). A connection with no agent fails after the
  kernel's 2 s timeout.
- **`attach`:**
  - It loads `build/kernel/out/<release>/usbip-core.ko` and `vhci-hcd.ko`,
    found next to the real path of the binary, with `finit_module` after
    `modprobe usbcore`. It does this only when the marker
    `/sys/module/usbip_core/parameters/wsl2usb_vsock` is missing
    (`load_modules`, `linux/wsl2usb.c:257`, `linux/wsl2usb.c:357-359`).
  - It refuses unless the marker reads `1`, because the stock `usbip-core`
    fails large reads on vsock. If a stock module is loaded, it says to unload
    it.
- **Hand-off to `vhci_hcd`:** after a successful import, `attach` writes
  `"port fd devid speed"` to `/sys/devices/platform/vhci_hcd.0/attach` and
  closes its descriptor; the kernel keeps the socket. It picks the first free
  port on the hub matching the speed and retries on `EBUSY`
  (`linux/wsl2usb.c:320`, `linux/wsl2usb.c:399-407`).
- **`/run/wsl2usb/port<N>`** records what was attached, for `status`
  (`linux/wsl2usb.c:417`). It is informational and may go stale.
- **`autoattach.sh`** skips `emu-*` and backs off 3 s after a failed attach, so
  a device is not cycled repeatedly (`linux/autoattach.sh:26-32`).
- **`up`** (`cmd_up`, `linux/wsl2usb.c:840`):
  - It checks the distribution read-only (`system_ready`,
    `linux/wsl2usb.c:535`). Only if something is missing or stale does it
    re-run through `sudo`.
  - As root it installs (`system_install`, `linux/wsl2usb.c:543`):
    - `/usr/local/lib/wsl2usb/libusb-1.0.so.0`, a root-owned copy of the
      drop-in, because every libusb program, including root's, loads it.
    - `/etc/ld.so.conf.d/00-wsl2usb.conf`, which sorts before the system's
      library directories so `ldconfig` puts the copy first. It runs
      `ldconfig`.
    - The `/usr/local/bin/wsl2usb` symlink to the binary.
    - A `nofail` virtio-fs line in `/etc/fstab`, and the mount at
      `/mnt/wsl2usb-shm` (`dax=always`).
  - Every step is idempotent. A changed build of the library is copied again.
  - `up` then works on Windows:
    - As root it names `/run/WSL/1_interop` in `WSL_INTEROP`, because sudo's
      environment drops it and Windows programs do not start without it
      (`linux/wsl2usb.c:728-731`).
    - It copies `agent/wsl2usb-gui.exe` to
      `%LOCALAPPDATA%\Programs\wsl2usb`. On the first copy it creates a
      Start-menu entry through PowerShell, passing the path in an environment
      variable named in `WSLENV` (`linux/wsl2usb.c:768`,
      `linux/wsl2usb.c:788`).
    - If no agent answers, it starts that copy: one UAC prompt, and it waits
      for the prompt's answer. It then tries the agent up to 15 times
      (about 30 s).
    - Finally it prints the device list.
  - A running GUI holds its exe, so a newer build is not copied over it; `up`
    says to close the GUI and run `up` again.
- **Containers** (`up <container>`, `container_install`, `linux/wsl2usb.c:689`):
  - A container has its own libusb and file system, so after the
    distribution, `up` sets up each container named, before Windows. It runs
    the `docker` CLI (docker group or root): `docker exec -u root`, because
    images may default to another user, and `docker cp`.
  - Names must follow Docker's rule `[A-Za-z0-9][A-Za-z0-9_.-]*`, checked
    before anything runs (`containers_ok`, `linux/wsl2usb.c:647`), so a name
    cannot pass as a `docker` option.
  - The share first: it creates `/usr/local/lib/wsl2usb` and
    `/mnt/wsl2usb-shm` and mounts the `wslg` virtio-fs share on the latter
    unless `/proc/mounts` lists it there. If the mount fails (an unprivileged
    container), only those empty directories are left, and the container's
    libusb stays its own.
  - Then it copies the distribution's installed library and
    `/etc/ld.so.conf.d/00-wsl2usb.conf` to the same paths, makes them root's
    (`docker cp` keeps the copied file's owner) and runs the container's
    `ldconfig`. `docker cp` replaces a file rather than rewriting it, so
    running programs keep the old library.
  - It needs a privileged container: mounting needs `CAP_SYS_ADMIN`, and
    Docker's default seccomp profile refuses `socket(AF_VSOCK)` with `EPERM`
    (observed with Docker 29.10.2).
  - The files stay in the container's writable layer; the mount ends when the
    container stops. Until `up <container>` runs again, its libusb programs
    list no devices and say why.
- **`native`** sets `LD_PRELOAD` to the system's `libusb-1.0.so.0` and execs
  the program (`linux/wsl2usb.c:925`). A preloaded object with that SONAME
  satisfies the program's dependency, so the fast path never loads.
- **Trust:** `/usr/local/bin/wsl2usb` points into the build tree, and
  `attach` loads modules from it, so a process running as the WSL user could
  replace what `sudo wsl2usb` runs. That is no different from running
  `sudo ./linux/wsl2usb` or `sudo insmod` from the tree, and in WSL the user
  can become root anyway (`wsl.exe -u root`). The libusb copy is root-owned
  because every program loads it, root's and setuid programs included; it
  reads its share directory with `secure_getenv`.
- **`uninstall`** (`linux/wsl2usb.c:890`):
  - It first removes the Windows copy, and stops if the GUI still holds it.
  - It then removes the Start-menu entry, the library, the loader
    configuration (and runs `ldconfig`), the symlink and the fstab lines. It
    unmounts the share with `MNT_DETACH` (`system_uninstall`,
    `linux/wsl2usb.c:605`).
  - Without Windows interop it still removes the WSL side, then names what is
    left on Windows and exits 1.
  - **`uninstall <container>`** (`container_uninstall`,
    `linux/wsl2usb.c:710`) leaves the distribution and Windows alone and needs
    no root here. It unmounts the share lazily, removes the files with
    `rm -d`, so it never deletes another program's files in
    `/mnt/wsl2usb-shm`, and always runs the container's `ldconfig`, so the
    loader cache never names a removed library.

## Key Types and Entry Points

1. `cmd_up` (`linux/wsl2usb.c:840`): the one command; output ends with the
   device list and a hint. It exits 1 if the GUI did not start (UAC
   declined) or does not answer.
2. `system_ready` / `system_install` / `system_uninstall`
   (`linux/wsl2usb.c:535`, `linux/wsl2usb.c:543`, `linux/wsl2usb.c:605`):
   what `up` changes in the distribution.
3. `windows_install` (`linux/wsl2usb.c:788`): the Windows copy and its
   Start-menu entry; sets the program to start.
4. `container_install` / `container_uninstall` (`linux/wsl2usb.c:689`,
   `linux/wsl2usb.c:710`): what `up` and `uninstall` change in a container.
5. `cmd_list` (`linux/wsl2usb.c:285`): prints `BUSID VID:PID SPEED PATH`.
6. `cmd_attach` / `load_modules` (`linux/wsl2usb.c:345`,
   `linux/wsl2usb.c:257`): import plus the vhci hand-off; prints
   `attached <busid> (...) on vhci port N`.
7. `cmd_native` (`linux/wsl2usb.c:925`): exits 127 if the program cannot run,
   or 1 if the system's libusb is missing.
8. `cmd_detach` / `cmd_status` (`linux/wsl2usb.c:431`,
   `linux/wsl2usb.c:448`).
9. `autoattach.sh` options `--match REGEX --once --timeout S`
   (`linux/autoattach.sh:5`).
10. `usbbench` options `--dev --ep --size --depth --secs`
    (`linux/usbbench.c:6`).

## Interactions

- [USB/IP protocol](protocol.md): the operation phase over vsock.
- [Agent core](agent-core.md) or [Windows GUI](gui.md) on the other end. `up`
  starts the GUI. `autoattach.sh` attaches whatever they offer.
- [Kernel patch](kernel-patch.md): `vhci_hcd`, the marker parameter, and the
  modules that `attach` loads.
- [Fast path](fastpath.md): `up` installs its library system-wide and in
  containers, and mounts its shared memory. `native` bypasses it.
- Docker: the `docker` CLI and its daemon, for `up`/`uninstall <container>`.

## How to Test

Run in WSL from the repository root, with `make modules` done, sudo, and no
agent or GUI running; with Docker for the container steps (they pull
`ubuntu:18.04` and this distribution's image, such as `debian:13`, the first
time):

```sh
make
linux/test/up-smoke.sh   # ends with PASS; leaves the distribution set up or not, as before
```

Its steps:

1. Uninstall.
2. Without an agent, the fast path's libusb loads, lists 0 devices and prints
   one explanation.
3. With the console agent and the emulated device, `up` sets up, and `ldd`
   shows `/usr/local/lib/wsl2usb`.
4. `fasttest` runs on the fast path by default.
5. A second `up` sets nothing up.
6. With Docker:
   - `ldd -r` of the library in `ubuntu:18.04` (glibc 2.27) finds every symbol.
   - `up <container>` on a privileged container of this distribution's
     image, given the distribution's libusb as its own: `fasttest` runs on
     that libusb before and on the fast path after, and the files are root's.
   - A second `up <container>` mounts the share once.
   - After an unmount (a restarted container), `fasttest` says the share is
     not mounted and leaves no file in `/mnt/wsl2usb-shm`; `up` makes it work
     again.
   - After `uninstall <container>`, `fasttest` runs on the container's libusb
     again, and the distribution keeps the fast path.
   - With another program's file in `/mnt/wsl2usb-shm`, `uninstall
     <container>` fails, keeps the file and still cleans the loader cache.
   - `up` on an unprivileged container is refused and does not install the
     library.
7. After `rmmod`, `attach` loads the modules.
8. `native` runs `fasttest` on the system's libusb over USB/IP.
9. `uninstall` removes everything.

Manual checks:

- `wsl2usb up` with no agent running starts the GUI through UAC.
- `./linux/wsl2usb list` and `sudo ./linux/usbbench` after an attach.

Gaps:

- No test for argument parsing or `free_port`.
- `autoattach.sh` is untested across a real re-enumeration.
- The fstab mount is untested across a WSL restart.

## Review and Refactor Guide

- **Attach changes:** keep the marker check and the `EBUSY` retry; verify
  with the emulated device.
- **`up` changes:**
  - Keep every step idempotent, and keep `system_ready` read-only and in step
    with `system_install`. Otherwise every `up` asks for sudo.
  - Run commands with `run`, never through a shell.
  - Run `linux/test/up-smoke.sh`.
- **Anything new that `up` installs** needs its undo in `cmd_uninstall` (in
  a container: `container_uninstall`) and a check in the smoke test.
- **`autoattach.sh`** lists every 0.3 s, and each list makes the agent query
  every USB device on Windows (see the root Roadmap proposal).

## Open Gaps / Roadmap

- `autoattach.sh` across the B210 firmware re-enumeration: not yet tested on
  hardware.
- The `/etc/fstab` mount at WSL start: not yet observed. `up` mounts the share
  itself if it is missing.
- Containers: only the `docker` CLI (Podman untested). The mount does not
  survive a container restart, so `up <container>` has to run again. Programs
  that find their libusb through `RUNPATH` bypass the container's loader
  configuration (none seen yet).
- The first `up <container>`, while the distribution still needs setting up,
  runs again through sudo, so its `docker` steps run as root in sudo's
  environment and miss a `DOCKER_HOST` or Docker context of the user's (as
  with rootless Docker). Running `up <container>` again, now without sudo,
  uses the user's.
- Containers that are not privileged: `up` skips the mount when the share is
  already there, so one started with `-v /mnt/wsl2usb-shm:/mnt/wsl2usb-shm`
  and a seccomp profile that allows `AF_VSOCK` might work without
  `--privileged`. Untested.
