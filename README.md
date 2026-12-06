# libtorrent-ps4

A port of [libtorrent](https://github.com/arvidn/libtorrent) 2.0.15 to the PS4 homebrew
toolchain ([OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)), built for torrent
streaming on a jailbroken PS4 (GoldHEN) in the
[GMCA](https://github.com/thcolin/gamepad-media-center-aggregator) media client.

Most of the work was finding where OpenOrbis' Linux-flavoured musl headers disagree with the
PS4's FreeBSD 9 kernel. The [port notes](#ps4-port-notes) list every mismatch that broke
something, what it looked like on the console, and the fix.

GMCA already signs in to Stremio, syncs your addons and plays direct and debrid
links on PS4. It can't play plain torrent streams there, because the console has no
torrent engine. This repo ports [libtorrent](https://github.com/arvidn/libtorrent)
to the PS4 so it can.

**Status:** spike done, answer is yes. On a GoldHEN PS4 (build 10 of the probe),
libtorrent joined a torrent through DHT and UDP trackers, started simulated 8 Mbit/s
playback after 25 s and played 5 min 16 s with no stalls, with memory flat throughout.
The probe in `spike/` is throwaway; the fixes it needed (below) are the real output.

| | PS4 | laptop |
|---|---|---|
| metadata | 8.2 s | 2 to 3 s |
| playback start | 25.4 s | 10 to 16 s |
| stalls over 5 min | 0 | 0 |
| downloaded / kept / redundant | 406 / 344 / 62 MB | 417 / 349 / 67 MB |

**Engine, 2026-10-11:** the engine and its Stremio-style HTTP server live in
[my GMCA fork](https://github.com/amansingh909/gamepad-media-center-aggregator/tree/torrent-engine)
(branch `torrent-engine`) and ship in its
[releases](https://github.com/amansingh909/gamepad-media-center-aggregator/releases). A PS4 test build ("GMCA diag F", with
the server open to the LAN) passed all 17 checks of
`tests/torrent/integration.sh --remote` against the Ubuntu 24.04 ISO torrent: range
reads, the ISO header at its offset, reads past 4 GiB, two readers at once, a reader
back after a pause, a dead torrent, and clients that hang up while waiting or
mid-transfer. Each stream's data was deleted about 35 s after its last reader left, the
upload rate read 0 KB/s in every 30 s sample taken with no reader, and downloads
reached about 2.8 MB/s. Closing the app with the PS button mid-download left 41 MB
behind, and the next launch swept it. The first console run showed that folder deletion
failed there (`lstat`, below); the second run, with the fix, logged no errors.

## Build

Needs Docker. Everything compiles inside `docker/ps4-builder.Dockerfile`: the OpenOrbis
image plus the exact PS4 packages GMCA's CI builds its PS4 package with.

```sh
scripts/fetch-deps.sh                                   # libtorrent + boost, checksum verified
scripts/ps4-docker.sh scripts/build-libtorrent-ps4.sh   # -> build/ps4-prefix
scripts/ps4-docker.sh scripts/build-probe-ps4.sh        # -> build/probe-ps4/*.pkg
scripts/check-oelf-data.py build/probe-ps4/probe build/probe-ps4/probe.oelf
scripts/run-probe-native.sh                             # same probe on this machine
```

The probe logs to `/data/streamio-probe/probe.log` on the console (reachable over
GoldHEN's FTP) and posts a notification every 15 seconds. A magnet link in
`/data/streamio-probe/magnet.txt` replaces the default test torrent (an Ubuntu ISO).

## PS4 port notes

OpenOrbis pairs a FreeBSD 9 kernel with a musl based libc. Socket structs and errno
values already use the BSD layout, but a few things don't line up:

- `ps4/ps4_compat.h` (force-included): FreeBSD values for `FIONBIO`/`FIONREAD`, which
  musl only ships under Linux names, and a fix for a broken `sa_sigaction` macro.
- `patches/libtorrent-2.0.15-ps4.patch`: a `TORRENT_PS4` platform block (no mmap,
  sysctl, getifaddrs, routing sockets or getrandom), plus `ps4_set_network()` so the
  app can hand libtorrent its IP, netmask and gateway from `sceNetCtlGetInfo()`.
- Boost.Asio runs on `select()`: the kernel has no epoll and the headers have no kqueue.
- No OpenSSL. libtorrent falls back to its built-in SHA1/RC4, so peer encryption still
  works; only HTTPS trackers are lost.
- No `thread_local` objects with destructors: the PS4 libc lacks
  `__cxa_thread_atexit_impl`, so `random.cpp` uses libtorrent's mutex fallback.
- OpenOrbis' `link.x` collects `.data` but not `.data.*`. Those leftovers (C++ inline
  statics, musl's stdio, libunwind's cache) become separate sections that create-fself
  doesn't load, so they read as zero on the console. The first PS4 run died on exactly
  that: Boost.Asio divided by a zeroed table. `build-probe-ps4.sh` links with a copy
  that merges them, and `scripts/check-oelf-data.py` fails if any initialized data is
  missing from the `.oelf`.
- Clock ids: everything is compiled against musl's Linux ids, but `clock_gettime` and
  `pthread_condattr_setclock` are the kernel's FreeBSD ones (musl's `clock_gettime` is
  empty in OpenOrbis). Linux `CLOCK_MONOTONIC` is 1, which FreeBSD reads as
  `CLOCK_VIRTUAL`, the process's CPU time, so `steady_clock` and every libtorrent timer
  stood still on the second PS4 run. `ps4/ps4_clock.c` maps the ids, linked with
  `--wrap=clock_gettime --wrap=pthread_condattr_setclock`.
- Socket option numbers: `SOL_SOCKET` options use FreeBSD values, but the IP, IPv6
  and TCP level ones are musl's Linux numbers. Linux `IP_TOS` (1) is FreeBSD
  `IP_OPTIONS`, so libtorrent setting TOS 0 put an IP options block on every packet it
  sent and nothing ever answered (raw sockets without that option worked).
  `ps4_compat.h` remaps them to FreeBSD values.
- DNS: jailbroken consoles often run update-blocking DNS that may not resolve anything
  else. Like GMCA, the probe sets musl's `primary_dns`/`secondary_dns` for itself only.
- SIGPIPE: OpenOrbis' libc++ `__config` undefines `__FreeBSD__`, so Asio takes its
  generic POSIX path and never sets `SO_NOSIGPIPE`, and musl's `MSG_NOSIGNAL` is Linux's
  `0x4000` (FreeBSD `MSG_NBIO`). Writing to a socket a peer had closed killed the app
  with nothing logged, a few seconds into downloading. The app must handle or ignore
  SIGPIPE.
- Signals: the headers use Linux numbers and layouts (`SIGBUS` 7, `SA_ONSTACK`,
  `stack_t`), so the probe's crash handler uses FreeBSD values directly.
- Static init across threads: OpenOrbis' libc++abi identifies threads with
  `syscall(20)`, which is getpid on FreeBSD, so all threads share one id. Two threads
  reaching the same function-local static at once makes libc++abi report recursive
  initialization and abort. GMCA hit it as soon as the link.x fix restored its 4
  network threads; its `app/platform/ps4/cxa_guard.c` supplies the guard functions.
- `lstat`: OpenOrbis musl's `fstatat` is a stub that returns ENOSYS, and `lstat` goes
  through it. `-lc` comes before `-lkernel` on the link line, so the stub wins over
  libkernel's own `lstat`. libc++'s `std::filesystem::remove_all` calls it too, so it
  fails on the console. The engine deletes folders with `unlink`,
  `open(O_DIRECTORY | O_NOFOLLOW)`, `opendir`/`readdir` and `rmdir` instead. GMCA's own
  downloader still uses `remove_all`, so on PS4 its cancelled downloads leave folders
  behind.
- SIGPIPE in the engine's server: besides ignoring the signal, it sets `SO_NOSIGPIPE`
  (FreeBSD's `0x0800`, which OpenOrbis' headers omit) on every client socket. Accepted
  sockets inherit `O_NONBLOCK` from the listener on FreeBSD (not on Linux), so the server
  sets each one back to blocking with `FIONBIO`.
- Known risk, not fixed: musl's `pthread_condattr_t`/`pthread_mutexattr_t` are 4 bytes,
  but the kernel's `pthread_*attr_init` store an 8 byte pointer in them.

## Streaming notes

Plain `sequential_download` isn't enough: one slow peer holding an early piece stalls
the in-order data while the rest of the file arrives. The probe uses libtorrent's
streaming mode: only a window past the playhead is wanted, and pieces within 10 s of
the playhead get a deadline (`set_piece_deadline`).

The window has to be refilled in batches. Topped up continuously, only a few wanted
pieces exist and all are already in flight, so libtorrent stays in end-game mode and
every idle peer re-requests a block another peer is downloading
(`request_blocks.cpp`, `dont_pick_busy_blocks`). Laptop runs, 300 MB played at 8 Mbit/s:

| window strategy | downloaded | kept | redundant | stalls |
|---|---|---|---|---|
| continuous, deadlines on all 60 s | 886 MB | 360 MB | 526 MB | 0 |
| continuous, deadlines on next 10 s | 1077 MB | 360 MB | 717 MB | 0 |
| refill to 60 s when under 30 s | 417 MB | 349 MB | 67 MB | 0 |

## Upstream

- GMCA [#91](https://github.com/thcolin/gamepad-media-center-aggregator/pull/91) (merged): the
  zeroed-globals, static-init, frozen-timer and SIGPIPE fixes from these notes, applied to GMCA itself.
- OpenOrbis, reported upstream:
  - [toolchain PR: link.x drops `.data.*` sections](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/pull/292)
  - [musl: socket constants outside `SOL_SOCKET` use Linux values](https://github.com/OpenOrbis/musl/issues/36)
  - [musl: Linux clock ids with the kernel's FreeBSD `clock_gettime`](https://github.com/OpenOrbis/musl/issues/37)
  - [musl: `sa_sigaction` macro, signal numbers and `stack_t`](https://github.com/OpenOrbis/musl/issues/38)
  - [musl: `fstatat` stub breaks `lstat` and `remove_all`](https://github.com/OpenOrbis/musl/issues/39)

## License

MIT for the code in this repo (see `LICENSE`). `patches/libtorrent-2.0.15-ps4.patch` applies to
libtorrent, which is BSD-3-Clause. `spike/torrent-probe/crashlog.c` is adapted from borealis and stays
under the Apache License 2.0 (`spike/torrent-probe/LICENSE-borealis`).
