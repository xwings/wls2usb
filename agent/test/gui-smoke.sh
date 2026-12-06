#!/usr/bin/env bash
# GUI smoke test without hardware or UAC: runs wsl2usb-gui.exe unelevated with
# the emulated device, then checks that a second start leaves the running window
# alone, that ticking offers the device to WSL, that WSL can attach it, that
# unticking takes it back, that closing the window gives attached devices back,
# and that an unelevated GUI cannot change the saved choices (they live in HKLM). Run from WSL with sudo and the patched
# usbip-core/vhci-hcd loaded (README).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
wsl2usb=$root/linux/wsl2usb

make -s -C "$root/agent" wsl2usb-gui.exe test/guictl.exe
make -s -C "$root/linux" wsl2usb
for exe in wsl2usb-gui.exe wsl2usb-agent.exe; do
    if tasklist.exe /NH /FI "IMAGENAME eq $exe" | grep -qi "$exe"; then
        echo "$exe is running; close it first (it holds the vsock port and the window)" >&2
        exit 2
    fi
done

ctl() { "$here/guictl.exe" "$@" | tr -d '\r'; }
log=$(mktemp)

fail() {
    echo "FAIL: $*"
    echo "--- GUI log"
    cat "$log"
    exit 1
}
step() { echo "== $*"; }
offered() { "$wsl2usb" list | grep -q '^emu-1 '; }
attached_port() { sudo "$wsl2usb" attach emu-1 | sed -n 's/.* on vhci port \([0-9]*\)$/\1/p'; }
port_free() { # wait up to 10 s for vhci to drop the device on port $1
    for _ in $(seq 50); do "$wsl2usb" status | grep -q "^port $1 " || return 0; sleep 0.2; done
    return 1
}

saved_before=$(reg.exe query 'HKLM\SOFTWARE\wsl2usb' /v Forward 2>&1 | tr -d '\r' || true)
"$root/agent/wsl2usb-gui.exe" --no-elevate --emulate --vmid "$(wslinfo --vm-id -n)" 2>"$log" &
gui=$!
trap 'ctl close >/dev/null 2>&1 || true' EXIT
for _ in $(seq 50); do ctl rows >/dev/null 2>&1 && break; sleep 0.2; done

step "emu-1 is listed and not offered"
ctl rows | grep -q '^\[ \] emu-1 | 1209:0001 | Emulated loopback device | Super | Windows$' || fail "emu-1 row"
ctl wait emu-1 Windows 1 >/dev/null
for _ in $(seq 25); do ctl status | grep -q '^Serving WSL VM' && break; sleep 0.2; done
ctl status | grep -q '^Serving WSL VM' || fail "not listening"
offered && fail "emu-1 offered before ticking"

step "second start: shows the running window and exits"
timeout 10 "$root/agent/wsl2usb-gui.exe" --no-elevate --emulate --vmid "$(wslinfo --vm-id -n)" 2>>"$log" ||
    fail "second start: exit code $?"
ctl status | grep -q '^Serving WSL VM' || fail "first window stopped serving"

step "tick: offered to WSL"
ctl tick emu-1 on
ctl wait emu-1 "Offered to WSL" 5 || fail "state after tick"
offered || fail "emu-1 not offered after ticking"

step "attach from WSL: shown as attached"
port=$(attached_port)
[ -n "$port" ] || fail "attach"
ctl wait emu-1 "Attached to WSL" 5 || fail "state after attach"

step "untick: WSL loses the device"
ctl tick emu-1 off
ctl wait emu-1 Windows 10 || fail "state after untick"
port_free "$port" || fail "vhci port $port still in use"
offered && fail "emu-1 still offered"

step "close while attached: asks, then gives the device back"
ctl tick emu-1 on
ctl wait emu-1 "Offered to WSL" 5 || fail "state after second tick"
port=$(attached_port)
[ -n "$port" ] || fail "second attach"
ctl wait emu-1 "Attached to WSL" 5 || fail "state after second attach"
ctl close
for _ in $(seq 25); do ctl dialog >/dev/null 2>&1 && break; sleep 0.2; done
ctl dialog | grep -q 'go back to Windows' || fail "no confirmation dialog"
ctl answer Cancel
sleep 0.5
ctl wait emu-1 "Attached to WSL" 1 || fail "cancel did not keep the device attached"
ctl close
for _ in $(seq 25); do ctl dialog >/dev/null 2>&1 && break; sleep 0.2; done
ctl answer OK
port_free "$port" || fail "vhci port $port still in use after closing"
wait "$gui" || fail "GUI exit code $?"
trap - EXIT

step "unelevated: saved choices unchanged"
grep -q 'cannot save the choices.*needs administrator rights' "$log" || fail "no save refusal in the log"
[ "$(reg.exe query 'HKLM\SOFTWARE\wsl2usb' /v Forward 2>&1 | tr -d '\r' || true)" = "$saved_before" ] ||
    fail "HKLM\SOFTWARE\wsl2usb changed"
rm -f "$log"
echo PASS
