#!/usr/bin/env bash
# `wsl2usb up` smoke test with the emulated device and the console agent, so
# without a UAC prompt: without an agent the fast path's libusb loads and lists
# nothing; `up` makes it the distribution's libusb and has nothing to do the
# second time; `attach` loads the patched modules itself; `native` runs a
# program on the system's libusb over USB/IP; `uninstall` brings the system's
# libusb back. Run from WSL with sudo, after `make modules`, with no agent or
# GUI running and nothing attached. It changes what `up` changes (see
# linux/wsl2usb.c) and leaves it as it found it.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
wsl2usb=$root/linux/wsl2usb
fasttest=$root/linux/fasttest

make -s -C "$root"
for exe in wsl2usb-gui.exe wsl2usb-agent.exe; do
    if tasklist.exe /NH /FI "IMAGENAME eq $exe" | grep -qi "$exe"; then
        echo "$exe is running; close it first (it holds the vsock port)" >&2
        exit 2
    fi
done
was_set_up=0
[ -e /etc/ld.so.conf.d/00-wsl2usb.conf ] && was_set_up=1
log=$(mktemp)
agent=0

fail() {
    echo "FAIL: $*"
    echo "--- agent log"
    cat "$log"
    exit 1
}
step() { echo "== $*"; }
libusb_of() { ldd "$fasttest" | awk '$1 == "libusb-1.0.so.0" { print $3 }'; }
cleanup() { # put the distribution back as it was
    if [ "$was_set_up" = 0 ]; then
        sudo "$wsl2usb" uninstall >/dev/null 2>&1 || true
    elif [ "$agent" = 0 ] || ! "$wsl2usb" up >/dev/null; then
        echo "wsl2usb was set up before this test: run wsl2usb up" >&2
    fi
    if [ "$agent" = 1 ]; then taskkill.exe /IM wsl2usb-agent.exe /F >/dev/null 2>&1 || true; fi
    rm -f "$log"
}
trap cleanup EXIT

step "uninstalled: libusb programs use the system's libusb"
sudo "$wsl2usb" uninstall >/dev/null
[ "$(libusb_of)" != /usr/local/lib/wsl2usb/libusb-1.0.so.0 ] || fail "still the fast path: $(libusb_of)"

step "no agent: the fast path's libusb loads, lists nothing and says why once"
out=$(LD_LIBRARY_PATH=$root/linux/fastpath "$fasttest" 2>&1) && fail "fasttest passed without an agent"
grep -q 'list devices: 0 device(s)' <<<"$out" || fail "device list: $out"
[ "$(grep -c '^wsl2usb fast path: ' <<<"$out")" = 1 ] || fail "expected one explanation: $out"

"$root/agent/wsl2usb-agent.exe" --vmid "$(wslinfo --vm-id -n)" --emulate 2>"$log" &
agent=1
for _ in $(seq 50); do "$wsl2usb" list >/dev/null 2>&1 && break; sleep 0.2; done

step "up: sets the distribution up and lists the offered devices"
out=$("$wsl2usb" up) || fail "up: $out"
grep -q 'now use the fast path' <<<"$out" || fail "nothing set up: $out"
grep -q '^emu-1 ' <<<"$out" || fail "emu-1 not listed: $out"
[ "$(libusb_of)" = /usr/local/lib/wsl2usb/libusb-1.0.so.0 ] || fail "libusb-1.0.so.0 is $(libusb_of)"
[ "$(readlink /usr/local/bin/wsl2usb)" = "$wsl2usb" ] || fail "/usr/local/bin/wsl2usb"
grep -q '^wslg /mnt/wsl2usb-shm virtiofs ' /etc/fstab || fail "no /etc/fstab entry"
mountpoint -q /mnt/wsl2usb-shm || fail "shared memory not mounted"

step "libusb programs use the fast path by default"
out=$("$fasttest" --secs 0.2) || fail "fasttest: $out"
head -1 <<<"$out" | grep -q 'wsl2usb fast path' || fail "not the fast path: $(head -1 <<<"$out")"

step "up again: nothing to set up"
out=$("$wsl2usb" up) || fail "second up: $out"
grep -q 'now use the fast path' <<<"$out" && fail "set up again: $out"
grep -q '^emu-1 ' <<<"$out" || fail "emu-1 not listed: $out"

step "attach loads the patched modules"
if grep -q '^vhci_hcd ' /proc/modules; then
    sudo rmmod vhci_hcd usbip_core || fail "cannot unload the USB/IP modules: detach everything first"
fi
port=$(sudo "$wsl2usb" attach emu-1 | sed -n 's/.* on vhci port \([0-9]*\)$/\1/p')
[ -n "$port" ] || fail "attach"
grep -q '^usbip_core ' /proc/modules || fail "usbip_core not loaded"

step "native: the system's libusb, over USB/IP"
sleep 1 # let the kernel enumerate the device
out=$(sudo "$wsl2usb" native "$fasttest" --secs 0.2) || fail "fasttest on the system's libusb: $out"
head -1 <<<"$out" | grep -q 'wsl2usb fast path' && fail "still the fast path"
sudo "$wsl2usb" detach "$port" >/dev/null

step "uninstall: back to the system's libusb"
sudo "$wsl2usb" uninstall >/dev/null
[ "$(libusb_of)" != /usr/local/lib/wsl2usb/libusb-1.0.so.0 ] || fail "still the fast path"
grep -q '/mnt/wsl2usb-shm' /etc/fstab && fail "/etc/fstab entry left"
[ -e /usr/local/bin/wsl2usb ] && fail "/usr/local/bin/wsl2usb left"
mountpoint -q /mnt/wsl2usb-shm && fail "shared memory still mounted"
echo PASS
