---
eatmycode_version: "1.2.0"
---

# Transport bench

## Goal

Owns the transport research tools: the benchmark that chose the Hyper-V
socket over TCP (`hvbench.exe` Windows echo/stream server on TCP 127.0.0.1
and `AF_HYPERV`, `hvbench-client` WSL client on TCP or `AF_VSOCK`, with
USB/IP-shaped request/response and B210-shaped full-duplex suites), and the
shared-memory benchmark (`shmbench-client` in WSL, `shmbench.exe` on Windows)
that measures the channel WSLg's section-backed virtio-fs share provides.
Research tooling: not used by the product at run time.

Root rules: [ARCHITECTURE.md](../ARCHITECTURE.md).

## Status

`done`:

- Hyper-V socket vs TCP, 2026-12-04 (`README.md`): Hyper-V socket ~310 MB/s
  each way unpaced and 246 MB/s each way sustained; mirrored TCP stalled
  25-133 ms. Re-run 2026-12-06: 64 B round trip p50 48.7 µs, p99 104 µs;
  ~300-320 MB/s per connection in either direction.
- Shared memory, 2026-12-06 (`make shm`, three runs): round trip with both
  sides polling p50 0.07-0.09 µs, p99.9 0.13-0.16 µs, max 25-149 µs;
  WSL → Windows 59-62 GB/s (16 KiB chunks) and 79 GB/s (64 KiB);
  Windows → WSL 54-55 GB/s and 68-69 GB/s; full duplex 65-66 GB/s each way
  (16 KiB) and 24-26 GB/s each way (64 KiB, rings no longer cache-resident).

## Code Structure

| File | Role |
| ---- | ---- |
| `bench/hvbench_win.c` | Windows server: TCP and Hyper-V socket listeners, echo and stream modes, idle exit. |
| `bench/hvbench_linux.c` | WSL client: latency, throughput and paced full-duplex streaming suites. |
| `bench/shmbench.h` | Shared layout, phase handshake, ring produce/consume helpers. |
| `bench/shmbench_linux.c` | WSL side: creates and maps the section, drives the phases, prints results. |
| `bench/shmbench_win.c` | Windows side: opens the named section and follows the phases. |
| `bench/Makefile` | `all`, `run` (request/response), `stream` (full duplex), `shm` (shared memory), `clean`. |

## Language and Conventions

C. `hvbench` builds with `-O2 -Wall` (no `-Wextra`), `shmbench` with
`-O2 -Wall -Wextra`; Windows sides with MinGW `-static` (`bench/Makefile`).
Cross-side memory ordering uses GCC `__atomic` acquire/release loads and
stores plus `pause` in spin loops (`bench/shmbench.h`).

## Design and Invariants

- **Hyper-V socket bench:** messages are `{u32 req_len, u32 resp_len}` plus
  payload; `req_len` `0xFFFFFFFF` quits the server
  (`bench/hvbench_win.c:1-16`). The TCP port must lie outside WSL's ephemeral
  range, which mirrored networking reserves on Windows (`bench/Makefile:7-9`,
  default 38517). The client avoids `MSG_WAITALL` on vsock for the same
  16 KiB hv_sock limit the kernel patch works around
  (`bench/hvbench_linux.c:83-98`); `HVB_BUF` sets socket buffers before
  connect (`bench/hvbench_linux.c:44-46`).
- **The shared-memory channel** (microsoft/WSL `WslCoreVm.cpp`
  `AddSharedMemory`, `GuestDeviceManager.cpp` `AddSharedMemoryDevice`): when
  GUI apps and virtio are enabled (the defaults), WSL attaches a virtio-fs
  device tagged `wslg` whose files are named Windows sections under
  `\Sessions\<n>\BaseNamedObjects\WSL\<VM ID>\wslg`, with an 8 GiB DAX
  window. Mounted in any distro with
  `mount -t virtiofs wslg <dir> -o dax=always` (root, once per boot), a file
  created there is sized with `fallocate` (`ftruncate` fails with `EINVAL`;
  `stat` and directory listing are not implemented) and mapped `MAP_SHARED`
  (`bench/shmbench_linux.c:107`); any process in the user's Windows session
  opens it as `Local\WSL\<VM ID>\wslg\<name>` with `OpenFileMappingW`
  (`bench/shmbench_win.c:43`). Both map the same physical pages: no copies,
  no VMBus messages.
- **Start-up:** the section becomes visible before WSL has sized it; a view
  opened too early is smaller than the layout and must be retried
  (`bench/shmbench_win.c:39-55`). An early prototype that skipped this check
  crashed.
- **Phase handshake:** WSL writes the phase, then bumps a sequence number;
  Windows acknowledges with that sequence number (`bench/shmbench.h:38-42`,
  `bench/shmbench_linux.c:60-67`). Resetting an ack value before publishing a
  new phase let Windows misread the previous phase and deadlock (seen
  2026-12-06).
- **Polling:** every wait spins with `pause`, so each active side keeps one
  CPU busy; the numbers above are the cost floor of the channel, not of a
  sleeping consumer.

## Key Types and Entry Points

1. `hvbench.exe <wsl-vm-id|-> <port> [idle-timeout-seconds]`
   (`bench/hvbench_win.c:13`).
2. `hvbench-client tcp <host> <port> | vsock <port> [--stream] [--quit]`
   (`bench/hvbench_linux.c:7-8`).
3. `shmbench-client <file on the mounted wslg share>`
   (`bench/shmbench_linux.c:96`).
4. `shmbench.exe Local\WSL\<VM ID>\wslg\<name>` (`bench/shmbench_win.c:57`).
5. `shm_ctl_t`, `shm_produce`, `shm_consume` (`bench/shmbench.h:39-67`).
6. `make -C bench run` / `stream` / `shm`.

## Interactions

None at run time. The Hyper-V socket findings justify the transport choice
recorded in the root System Design and the [kernel patch](kernel-patch.md);
the shared-memory findings back the transport proposal in the root Roadmap.

## How to Test

```sh
make -C bench stream     # per-rate throughput and gap statistics
make -C bench shm        # mounts the wslg share if needed (sudo), then runs both sides
```

Expected: `stream` shows vsock sustaining the B210 rates (92/184/246 MB/s
each way) with no gaps above 1 ms while TCP stalls for milliseconds; `shm`
prints the round trip line and six throughput lines in the tens of GB/s.
`shm` needs GUI apps enabled in WSL (`guiApplications`, default on).

## Review and Refactor Guide

- Keep message framing identical on both sides of `hvbench`; changing the
  default port requires checking `/proc/sys/net/ipv4/ip_local_port_range`.
- `shmbench`: keep one value per cache line in the control block, the
  sequence-number handshake, and the size check before touching the view.

## Open Gaps / Roadmap

- The shared-memory channel is WSLg's internal mechanism, not a published
  WSL interface; a WSL update can change it. Track
  `AddSharedMemory`/`VirtiofsShareKind_SectionBacked` in microsoft/WSL.
- Named sections in the user's session namespace can be opened by any
  process of that user; a product transport needs unguessable names and a
  tightened DACL or integrity label after both sides have opened them.
- No measurement yet of a sleeping consumer (doorbell wake-up cost).
