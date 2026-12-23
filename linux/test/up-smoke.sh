#!/usr/bin/env bash
# `wsl2usb up` smoke test with the emulated device and the console agent, so
# without a UAC prompt: without an agent the fast path's libusb loads and lists
# nothing; `up` makes it the distribution's libusb and has nothing to do the
# second time; `attach` loads the patched modules itself; `native` runs a
# program on the system's libusb over USB/IP; `uninstall` brings the system's
# libusb back. With Docker, also: the library loads with Ubuntu 18.04's glibc,
# `up <container>` and `uninstall <container>` in throwaway containers (pulls
# ubuntu:18.04 and this distribution's image the first time). Run from WSL with
# sudo, after `make modules`, with no agent or GUI running and nothing
# attached. It changes what `up` changes (see linux/wsl2usb.c) and leaves it as
# it found it.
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
container=wsl2usb-smoke-$$
containers=""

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
    if [ -n "$containers" ]; then docker rm -f $containers >/dev/null 2>&1 || true; fi
    rm -f "$log"
}
trap cleanup EXIT

step "uninstalled: libusb programs use the system's libusb"
sudo "$wsl2usb" uninstall >/dev/null
[ "$(libusb_of)" != /usr/local/lib/wsl2usb/libusb-1.0.so.0 ] || fail "still the fast path: $(libusb_of)"
syslib=$(libusb_of) # for the container steps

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

if docker info >/dev/null 2>&1; then
    step "containers: the fast path's libusb loads with glibc 2.27 (Ubuntu 18.04)"
    docker pull -q ubuntu:18.04 >/dev/null || fail "cannot pull ubuntu:18.04"
    out=$(docker run --rm -v "$root/linux/fastpath/libusb-1.0.so.0:/lib.so:ro" ubuntu:18.04 ldd -r /lib.so 2>&1) ||
        fail "ldd on glibc 2.27: $out"
    grep -qE 'not found|not defined|undefined symbol' <<<"$out" && fail "on glibc 2.27: $out"

    step "up <container>: libusb programs in a privileged container use the fast path"
    image=$(. /etc/os-release && echo "$ID:$VERSION_ID") # fasttest needs this distribution's glibc
    docker pull -q "$image" >/dev/null || fail "cannot pull $image"
    containers="$container $container-u"
    # with this distribution's libusb as its own, which fasttest names in its first line
    docker run -d --rm --privileged --name "$container" -v "$fasttest:/fasttest:ro" \
        -v "$(readlink -f "$syslib"):$syslib:ro" "$image" sleep infinity >/dev/null ||
        fail "cannot start a privileged container from $image"
    out=$(docker exec "$container" /fasttest 2>&1) || true
    [[ $out == "libusb "* && $(head -1 <<<"$out") != *"wsl2usb fast path"* ]] || fail "not its own libusb: $out"
    out=$("$wsl2usb" up "$container") || fail "up $container: $out"
    grep -q "in container $container now use the fast path" <<<"$out" || fail "container not set up: $out"
    owner=$(docker exec "$container" stat -c %u:%g:%a /usr/local/lib/wsl2usb/libusb-1.0.so.0) || true
    [ "$owner" = 0:0:644 ] || fail "the container's copy is $owner, not root's 644"
    out=$(docker exec "$container" /fasttest --secs 0.2 2>&1) || fail "fasttest in the container: $out"
    head -1 <<<"$out" | grep -q 'wsl2usb fast path' || fail "not the fast path: $(head -1 <<<"$out")"

    step "up <container> again: the shared memory is mounted once"
    "$wsl2usb" up "$container" >/dev/null || fail "second up $container"
    [ "$(docker exec "$container" grep -c ' /mnt/wsl2usb-shm virtiofs ' /proc/mounts)" = 1 ] || fail "mounted twice"

    step "restarted container (no shared memory): libusb says so and leaves nothing; up mounts it again"
    docker exec -u root "$container" umount /mnt/wsl2usb-shm || fail "cannot unmount in the container"
    out=$(docker exec "$container" /fasttest 2>&1) || true
    grep -q "shared memory is not mounted at /mnt/wsl2usb-shm" <<<"$out" || fail "no explanation: $out"
    [ -z "$(docker exec "$container" ls -A /mnt/wsl2usb-shm)" ] || fail "a section was left in the bare directory"
    "$wsl2usb" up "$container" >/dev/null || fail "up after the restart"
    out=$(docker exec "$container" /fasttest --secs 0.2 2>&1) || fail "fasttest after up again: $out"

    step "uninstall <container>: its own libusb again, the distribution keeps the fast path"
    "$wsl2usb" uninstall "$container" >/dev/null || fail "uninstall $container"
    out=$(docker exec "$container" /fasttest 2>&1) || true
    [[ $out == "libusb "* && $(head -1 <<<"$out") != *"wsl2usb fast path"* ]] || fail "not its own libusb again: $out"
    docker exec "$container" grep -q ' /mnt/wsl2usb-shm ' /proc/mounts && fail "still mounted in the container"
    docker exec "$container" test -e /usr/local/lib/wsl2usb && fail "/usr/local/lib/wsl2usb left in the container"
    docker exec "$container" test -e /etc/ld.so.conf.d/00-wsl2usb.conf && fail "loader configuration left"
    [ "$(libusb_of)" = /usr/local/lib/wsl2usb/libusb-1.0.so.0 ] || fail "the distribution lost the fast path"

    step "uninstall <container> with a file of someone else's in /mnt/wsl2usb-shm: keeps it, still cleans up"
    "$wsl2usb" up "$container" >/dev/null || fail "up $container"
    docker exec -u root "$container" umount /mnt/wsl2usb-shm || fail "cannot unmount in the container"
    docker exec -u root "$container" touch /mnt/wsl2usb-shm/theirs
    "$wsl2usb" uninstall "$container" >/dev/null 2>&1 && fail "uninstall removed a non-empty /mnt/wsl2usb-shm"
    docker exec "$container" test -e /mnt/wsl2usb-shm/theirs || fail "their file is gone"
    cache=$(docker exec "$container" ldconfig -p) || fail "ldconfig -p in the container"
    grep -q /usr/local/lib/wsl2usb <<<"$cache" && fail "the loader cache names the library"

    step "up <unprivileged container>: refused, the library not installed"
    docker run -d --rm --name "$container-u" "$image" sleep infinity >/dev/null || fail "cannot start a container"
    out=$("$wsl2usb" up "$container-u" 2>&1) && fail "up in an unprivileged container: $out"
    grep -q -- '--privileged' <<<"$out" || fail "no hint at --privileged: $out"
    docker exec "$container-u" test -e /usr/local/lib/wsl2usb/libusb-1.0.so.0 && fail "installed anyway"
    docker rm -f $containers >/dev/null
    containers=""
else
    step "containers: skipped (no Docker)"
fi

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
