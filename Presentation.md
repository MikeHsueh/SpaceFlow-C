# Project walkthrough: custom TCP only

This outline follows the Ubuntu 24.04 grading path. The submitted source and Makefile contain no HTTP/WebSocket server, browser API, or frontend build target. Client requests use the custom binary TCP protocol.

## Before presenting

```bash
make clean && make
make stress
```

`make stress` runs the 128-thread, 10-round seat contention benchmark, CRC rejection check, IPC stats request, and graceful shutdown using an isolated SQLite database. Capture the actual output; do not substitute estimated values.

## Speaker A — Prefork server and IPC

**Code:** `core/server.c` · **Concepts:** `fork`, shared listening socket, `shm_open`, `mmap`, process-shared robust mutex, `sigwait`, `waitpid`

Explain how the master creates the TCP listener and shared counter block before forking workers. Workers accept connections and update counters under the process-shared mutex. On SIGINT/SIGTERM, the master stops and reaps every worker, prints the counters, and unlinks the shared-memory object.

## Speaker B — Binary protocol and shared library

**Code:** `core/protocol.h`, `core/protocol.c`

Show the 12-byte header and walk through `AUTH_REQ`, `HOLD_REQ`, `CONFIRM_REQ`, `CANCEL_REQ`, `STATS_REQ`, and `ERROR_RESP`. Explain network byte order, the 64 KiB payload limit, CRC32 coverage, reserved flags, and socket timeouts. Both `seat-server` and `stress-client` link `libspaceflow.so`.

## Speaker C — Concurrent client and measurements

**Code:** `core/demo.c`, `tests/stress.sh`

Show the 128-thread barrier, ten rounds competing for A2, the one-winner check, and the measured latency and throughput printed by the real run. The winner's hold is cancelled before the next round. Do not report values until the Ubuntu benchmark has actually completed.

## Speaker D — Atomic booking and database setup

**Code:** `core/booking.c`, `core/booking.h`, `core/seed.c`

Point to `BEGIN IMMEDIATE`, the exact `sqlite3_changes()` count, and rollback when every requested seat was not held. `seed-db` creates the SQLite schema and a sample 96-seat session without starting a network service. Holds expire after 90 seconds by default.

## Runtime evidence

Capture screenshots from the actual `make stress` terminal:

1. The 128-thread benchmark, 10-round winner checks, throughput, and latency percentiles.
2. The IPC counter response.
3. The shutdown summary with `active_workers=0`, worker reaping, and shared-memory cleanup.
