# SpaceFlow C: High-Concurrency Client-Server Service

SpaceFlow is a concert-seat booking service implemented in C for Ubuntu 24.04. The graded path is a multithreaded `stress-client` communicating with a preforked, multiprocess `seat-server` over a custom binary TCP protocol. SQLite continues to provide atomic seat hold, confirmation, cancellation, and 90-second hold expiry.

The browser service and its HTTP/JSON API have been removed to comply with the course rule. The submitted build contains no HTTP or WebSocket server, route, or frontend target. Client requests use the custom binary TCP protocol.

## Build and run

Install the Ubuntu packages once:

```bash
sudo apt update
sudo apt install build-essential libsqlite3-dev
```

Build every executable and shared library:

```bash
make clean
make
```

Initialize the sample seat inventory and run the required 128-thread, 10-round benchmark, CRC check, IPC counter request, and graceful-shutdown checks:

```bash
make test
```

Run only the benchmark, or configure its size:

```bash
make stress
make stress STRESS_CLIENTS=256 STRESS_ROUNDS=10
```

Initialize the local sample database without starting a network service:

```bash
make init
```

The server defaults to eight worker processes; set `SPACEFLOW_WORKERS` to choose 1–64 workers. Normal bookings use `data/bookings.sqlite3`; `SPACEFLOW_DATA` selects another data directory. `make init` creates the SQLite schema and a sample concert with 96 seats. It does not open a network port.

The service simulates seat holds, confirmation, and cancellation. It does not process payments or issue tickets.

`make stress` creates a fresh temporary database, starts the binary server on an ephemeral loopback port, launches 128 simultaneous client threads for ten rounds, checks a corrupted CRC packet, requests IPC counters, then sends SIGTERM and checks that all workers exited and shared memory was unlinked.

## Architecture

```text
stress-client (128 pthreads) --custom binary TCP--> seat-server master
                                                    | fork
                                                    +--> worker 1 --+
                                                    +--> worker 2 --+--> SQLite
                                                    +--> worker N --+
                                                    | POSIX shared memory
                                                    + process-shared robust mutex
```

The master creates the loopback listening socket, POSIX shared-memory statistics block, and process-shared mutex, then forks the configured worker count. Workers inherit the listening socket and accept connections independently. Each worker uses its own SQLite connection. `BEGIN IMMEDIATE`, an exact `sqlite3_changes()` count, and rollback prevent partial or oversold seat groups. Confirmation and cancellation update the full booking token in a single SQLite statement/transaction.

The shared library `libspaceflow.so` contains TCP send/receive wrappers, socket timeout setup, packet framing, CRC32 validation, endian helpers, and process-safe logging. Both `seat-server` and `stress-client` link it with an `$ORIGIN` runtime path. Booking transactions remain encapsulated in `libbooking.so`.

The shared counters are protected by the process-shared mutex: `total_requests` counts received protocol packets (including authentication and stats packets), `held_count` and `confirmed_count` count successful operations, `rejected_count` counts failed or invalid requests, `checksum_errors` counts CRC failures, and `active_workers` is the current worker-process count.

## Binary application protocol

All multibyte integers use network byte order. The header is 12 bytes. `length` is the payload size. `flags` is reserved and must be zero. CRC32 uses the standard reflected polynomial `0xEDB88320`, initial and final XOR `0xffffffff`, over the first eight header bytes (`length`, `opcode`, `flags`) followed by the payload; the checksum field itself is excluded. Both endpoints reject a bad checksum. Payloads are limited to 64 KiB.

| Field | Size | Meaning |
| --- | ---: | --- |
| Length | 4 bytes | Payload length, unsigned 32-bit |
| Opcode | 2 bytes | Request or response type |
| Flags | 2 bytes | Reserved; send zero |
| Checksum | 4 bytes | CRC32 of the covered header fields and payload |
| Payload | variable | Opcode-specific data |

| Request opcode | Response opcode | Payload |
| --- | --- | --- |
| `AUTH_REQ 0x0001` | `AUTH_RESP 0x8001` | 32-byte service token; response contains a 16-bit status |
| `HOLD_REQ 0x0010` | `HOLD_RESP 0x8010` | `session:u32, user:u32, count:u16, budget:u32, key_length:u16, seat bytes` |
| `CONFIRM_REQ 0x0011` | `CONFIRM_RESP 0x8011` | `session:u32, user:u32, key_length:u16, 32-byte hold token` |
| `CANCEL_REQ 0x0012` | `CANCEL_RESP 0x8012` | `session:u32, user:u32, key_length:u16, 32-byte hold token` |
| `STATS_REQ 0x0020` | `STATS_RESP 0x8020` | Empty request; response is `status:u16, total_requests:u64, held_count:u64, confirmed_count:u64, rejected_count:u64, checksum_errors:u64, active_workers:u64` |
| — | `ERROR_RESP 0x80ff` | Status, message length, UTF-8 error message |

Booking responses contain `status:u16, value_length:u16, value bytes`; the value is a hold token or suggested seat when present. `ERROR_RESP` contains `status:u16, message_length:u16, UTF-8 message`. Status codes are `0 OK`, `1 ALTERNATIVE`, `2 STALE`, `3 CLOSED`, `4 LIMIT`, `5 NONE`, `6 INVALID`, `7 AUTH`, `8 CHECKSUM`, `9 TIMEOUT`, `10 INTERNAL`, and `11 BUSY`.

## Security and reliability

- **Authentication:** every TCP connection begins with `AUTH_REQ`; the server compares the 32-byte token in constant time. The server operator supplies a 32-byte token through `SPACEFLOW_CORE_KEY`. The benchmark script uses a fixed token only for an isolated loopback test.
- **Integrity:** CRC32 detects accidental packet corruption; an invalid packet receives `ERROR_RESP` with `CHECKSUM` and increments the shared checksum counter. CRC32 is an integrity check, not encryption or protection against a malicious peer.
- **Timeouts:** accepted and client sockets have `SO_RCVTIMEO` and `SO_SNDTIMEO`; connection establishment also has a bounded poll timeout.
- **Graceful shutdown:** the master waits for SIGINT/SIGTERM, signals every worker, reaps each PID with `waitpid`, prints the shared IPC summary, destroys the mutex, unmaps the shared block, and unlinks the POSIX shared-memory object.
- **Atomic booking:** SQLite serializes competing writers. A two-seat hold either updates both seats or rolls back all changes. Holds expire after 90 seconds by default.

## Stress output and grading screenshots

The default `make stress` run starts 128 pthreads behind a `pthread_barrier_wait` on each round. It prints winners, alternatives/rejections, errors/timeouts, requests per second, and min/average/P50/P95/P99/max latency. Every round must have exactly one winner for A2; the winner is cancelled before the next round.

Capture terminal screenshots of:

1. The 128-thread, ten-round benchmark report (`Concurrency`, per-round winner counts, throughput, and latency percentiles).
2. The `IPC counters` line showing `total_requests`, `held_count`, `confirmed_count`, `rejected_count`, `checksum_errors`, and `active_workers`.
3. The shutdown log showing `active_workers=0`, all worker PIDs stopped/reaped, and the shared-memory object unlinked.

`make test` runs the stress script only. It does not start or test an HTTP/WebSocket service because none is included in the submitted source or Makefile.

## Team member contributions

Replace the placeholders with the actual team members and confirm the assignments before submission; this table is a contribution plan, not a claim about who has already completed the work.

| Member | Files/modules | Contribution |
| --- | --- | --- |
| A — `[name]` | `core/server.c`, shared IPC | Prefork master/worker lifecycle, shared counters, graceful shutdown |
| B — `[name]` | `core/protocol.c`, `core/protocol.h` | Binary framing, CRC32, socket wrappers, authentication handshake |
| C — `[name]` | `core/demo.c`, `tests/stress.sh` | Barrier-synchronized stress client, latency/throughput report, race verification |
| D — `[name]` | `core/booking.c`, `core/booking.h`, `core/seed.c` | Atomic SQLite booking rules, 90-second holds, sample inventory initialization |

## GitHub submission

This project was provided as a ZIP archive and currently has no Git history or team GitHub remote. Before submission, add it to the team's GitHub repository and push the final source there. Confirm the destination repository with the team; do not push these changes to the upstream repository linked in the original README.

## Build outputs

`make` builds `seed-db`, `seat-server`, `stress-client`, `libspaceflow.so`, and `libbooking.so`. `make clean` removes generated binaries and libraries while keeping the database. The HTTP/JSON browser service and frontend source are intentionally excluded from this submission.
