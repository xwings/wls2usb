---
eatmycode_version: "1.2.0"
---

# DDA probe

## Goal

Owns `dda/dda-probe.ps1`, which checks whether this Windows host lets
Hyper-V assign a physical USB controller to a VM (Discrete Device
Assignment), the prerequisite for giving WSL2 real USB hardware. Research
tooling, not part of the product.

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done`: on 2026-12-04 the hypervisor refused the assignment on Windows 11 Pro
(`0xC035001E`, "A hypervisor feature is not available to the user"), which is
why the project forwards USB/IP instead (`README.md`).

## Code Structure

| File | Role |
| ---- | ---- |
| `dda/dda-probe.ps1` | Survey (read-only) by default; `-Go` dismounts a controller, assigns it to a throwaway VM, starts it, then undoes everything. |

## Language and Conventions

Windows PowerShell with the Hyper-V module; `$ErrorActionPreference = 'Stop'`
and a transcript log (`dda/dda-probe.ps1:30-34`).

## Design and Invariants

- Default mode changes nothing (`dda/dda-probe.ps1:87`).
- `-Go` needs an elevated shell and refuses a controller with USB devices
  attached or a non-USB target (`dda/dda-probe.ps1:1-22`).
- Cleanup always runs, in reverse order: unassign, remount, delete the VM
  (`dda/dda-probe.ps1:129-132`).
- Default target `PCIROOT(0)#PCI(0803)#PCI(0000)` is specific to the test
  machine (`dda/dda-probe.ps1:25`).

## Key Types and Entry Points

1. `.\dda-probe.ps1` (survey) and `.\dda-probe.ps1 -Go` (test), parameters
   `-LocationPath`, `-LogPath` (`dda/dda-probe.ps1:24-28`).

## Interactions

None with the rest of the code.

## How to Test

Survey mode is safe on any host: run `.\dda\dda-probe.ps1` in PowerShell and
read the printed host and device facts. `-Go` changes the host temporarily
and needs an idle controller; do not run it on this machine again unless the
Windows edition changes.

## Review and Refactor Guide

Any new step in `-Go` needs a matching cleanup entry.

## Open Gaps / Roadmap

None.
