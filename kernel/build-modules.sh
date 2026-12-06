#!/usr/bin/env bash
# Build the USB/IP kernel modules (usbip-core, vhci-hcd) for the running WSL
# kernel with the wsl2usb vsock fix applied (see usbip-vsock.patch).
#
#   kernel/build-modules.sh            build into build/kernel/out/<uname -r>/
#
# Env: CC (default gcc-12 if present), WSL2USB_BUILD (default <repo>/build/kernel)
#
# Rerun after every WSL kernel update; the output directory is per kernel release.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
krel=$(uname -r)            # e.g. 6.6.87.2-microsoft-standard-WSL2
kver=${krel%%-*}            # e.g. 6.6.87.2
work=${WSL2USB_BUILD:-$root/build/kernel}
src=$work/WSL2-Linux-Kernel-linux-msft-wsl-$kver
obj=$work/obj-$kver
mod=$work/usbip-$kver
out=$work/out/$krel
moddir=/lib/modules/$krel
cc=${CC:-$(command -v gcc-12 || command -v gcc)}
kmake=(make -s -C "$src" O="$obj" CC="$cc" HOSTCC="$cc")

log() { printf '[build-modules] %s\n' "$*"; }

[ -r /proc/config.gz ] || { echo "no /proc/config.gz; cannot match the running kernel" >&2; exit 1; }
mkdir -p "$work" "$out"

# 1. Kernel source matching the running release.
if [ ! -d "$src" ]; then
    tarball=$work/linux-msft-wsl-$kver.tar.gz
    if [ ! -f "$tarball" ]; then
        log "downloading WSL kernel source $kver"
        curl -fsSL -o "$tarball.part" \
            "https://codeload.github.com/microsoft/WSL2-Linux-Kernel/tar.gz/refs/tags/linux-msft-wsl-$kver"
        mv "$tarball.part" "$tarball"
    fi
    log "extracting source"
    tar -xzf "$tarball" -C "$work"
fi

# 2. Configure exactly like the running kernel, then prepare for module builds.
if [ ! -f "$obj/.wsl2usb-prepared" ]; then
    log "configuring with $("$cc" --version | head -1)"
    mkdir -p "$obj"
    zcat /proc/config.gz > "$obj/.config"
    "${kmake[@]}" olddefconfig
    log "modules_prepare"
    "${kmake[@]}" -j"$(nproc)" modules_prepare
    touch "$obj/.wsl2usb-prepared"
fi

# 3. Symbol CRCs (CONFIG_MODVERSIONS). The running kernel does not expose them,
#    but every stock module records the CRC of each symbol it imports, so
#    rebuild Module.symvers from those. Symbols exported by the USB/IP modules
#    themselves are left out: this build re-exports them.
if [ ! -s "$obj/Module.symvers" ]; then
    log "rebuilding Module.symvers from stock modules in $moddir"
    declare -A exporter=()
    while IFS= read -r ko; do
        rel=${ko#"$moddir/kernel/"}
        rel=${rel%.ko}
        while IFS= read -r sym; do
            exporter[$sym]=$rel
        # exports show up as __kstrtab_<sym> (6.x) or __ksymtab_<sym> (older kernels)
        done < <(nm "$ko" 2>/dev/null | awk '$3 ~ /^__(kstrtab|ksymtab)_/ { sub(/^__(kstrtab|ksymtab)_/, "", $3); print $3 }')
    done < <(find "$moddir/kernel" -name '*.ko')

    # one file per call: modprobe treats extra arguments as module parameters
    find "$moddir/kernel" -name '*.ko' -print0 |
        xargs -0 -n 1 /sbin/modprobe --dump-modversions 2>/dev/null |
        sort -u -k2,2 |
        while read -r crc sym; do
            exp=${exporter[$sym]:-vmlinux}
            case $exp in drivers/usb/usbip/*) continue ;; esac
            printf '%s\t%s\t%s\tEXPORT_SYMBOL_GPL\t\n' "$crc" "$sym" "$exp"
        done > "$obj/Module.symvers.tmp"
    mv "$obj/Module.symvers.tmp" "$obj/Module.symvers"
    log "$(wc -l < "$obj/Module.symvers") symbol CRCs recovered"
fi

# 4. Patched copy of drivers/usb/usbip, built as an external module directory.
log "building patched USB/IP modules"
rm -rf "$mod"
cp -r "$src/drivers/usb/usbip" "$mod"
patch -s -d "$mod" -p4 < "$here/usbip-vsock.patch"
"${kmake[@]}" M="$mod" -j"$(nproc)" modules
cp "$mod/usbip-core.ko" "$mod/vhci-hcd.ko" "$out/"

# 5. Sanity: vermagic must match the running kernel exactly.
want="$krel SMP"
for ko in "$out"/*.ko; do
    vm=$(modinfo -F vermagic "$ko")
    case $vm in
        "$want"*) ;;
        *) echo "vermagic mismatch in $ko: '$vm' (running $krel)" >&2; exit 1 ;;
    esac
done
log "done: $out"
ls -la "$out"
