#!/usr/bin/env bash
# Keep attaching devices the Windows agent offers, e.g. to follow a USRP B210
# through the re-enumeration that happens when UHD loads its firmware.
#
#   sudo linux/autoattach.sh [--match REGEX] [--once] [--timeout SECONDS]
#
# REGEX is matched against "BUSID VID:PID" from `wsl2usb list`
# (default: every non-emulated device the agent offers).
set -u
here=$(cd "$(dirname "$0")" && pwd)
match='.'
once=0
timeout=0
while [ $# -gt 0 ]; do
    case $1 in
    --match) match=$2; shift 2 ;;
    --once) once=1; shift ;;
    --timeout) timeout=$2; shift 2 ;;
    *) echo "usage: $0 [--match REGEX] [--once] [--timeout SECONDS]" >&2; exit 2 ;;
    esac
done

start=$SECONDS
while :; do
    while read -r busid vidpid _; do
        case $busid in emu-*) continue ;; esac
        printf '%s %s\n' "$busid" "$vidpid" | grep -Eq -- "$match" || continue
        echo "$(date +%T) found $busid $vidpid, attaching"
        if "$here/wsl2usb" attach "$busid"; then
            [ "$once" = 1 ] && exit 0
        else
            sleep 3 # capture failed: back off instead of cycling the device repeatedly
        fi
    done < <("$here/wsl2usb" list 2>/dev/null | tail -n +2)
    if [ "$timeout" -gt 0 ] && [ $((SECONDS - start)) -ge "$timeout" ]; then
        echo "$(date +%T) timed out"
        exit 1
    fi
    sleep 0.3
done
