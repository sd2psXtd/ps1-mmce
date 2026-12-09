# Implementation guide

## Layout and dependency graph

`src/` contains the only implementation of these libraries. Public headers are
beside their sources; CMake installs the public subset with the same include
spellings. All four libraries are C11, freestanding, synchronous and allocation-free.

| Target | Files | Responsibility |
|---|---|---|
| `PSX::Util` | `util/time.*`, `util/calibration.*` | Timer-2 sampling/delays and generic rate-boundary search |
| `PSX::SIO` | `sio/sio.*`, `sio/transport.*` | SIO0 registers, configuration, byte/buffer I/O, default bus |
| `PSX::Card` | `card/mc_card.*`, `card/mc_directory.*`, `card/card.h` | Sony read/write/ID, sector geometry and directory chains |
| `PSX::MMCE` | `mmce/mmce.*`, `mmce/mmce_fs.*`, `mmce/mcfs.*` | MMCE controls, raw protocol and stateful filesystem |

Util ← SIO ← Card and MMCE. MMCE does not depend on Card, the BIOS, a GPU, or the
tester. `fs/mcfs.h` and `card/mmce_fs.h` are forwarding compatibility headers.
`mmce/config.*`, `sio/registers.h`, `sio/transaction.h` and `sio/engine.inc` are
private implementation files and are not installed as public APIs.

## Runtime ownership

Initialize `util_time_init()` and `sio_init()` once before hardware operations.
Timer 2 is reserved at CPU/8. `util_ticks32()` extends 16-bit samples by unsigned
differences; sample at least every ~15.48 ms, including inside long callbacks.
32-bit elapsed ticks wrap naturally. Delay loops sample in bounded chunks.

The caller arbitrates SIO0 and CPU controller interrupts. The SDK does not shut
down DMA/SPU, disable the CPU IRQ mask, or arbitrate BIOS pad/card handlers. Select
and deselect surround a whole protocol transaction, not every byte. Polling is
non-reentrant; one owner may operate on the bus at a time. Per-slot baud/read
policy and diagnostic variables are shared state, not independent driver instances.

`sio_bus_t` is the transport seam (`mc_link_t` is its compatibility alias). Required
callbacks are select, byte exchange and deselect; optional hooks provide delay,
baud, clocks and block reception. A failed select must leave the custom bus clean:
the protocols deselect only successful selections. Custom callbacks must be bounded.
Stream sinks run while selected and must not use SIO or re-enter the filesystem.

## Shared transfer engine

`sio/engine.inc` is compiled into the default transport with `SIO_ENGINE_PROFILE=0`.
MCTest includes the same engine with profiling levels 1/2; there is no second
hardware implementation. Profile zero removes tester counters/traces at compile
time. This private source-level integration requires a source checkout, not just
installed archives; ordinary consumers use `sio_bus_default()`.

Byte exchange checks RX-ready before reading DATA and treats device ACK as a
separate readiness condition. Status waits have a short polling path followed
by bounded timer-based waits. Standard speed retains a 3 µs inter-byte guard.

Block policies:

* EACH: one TX/RX and ACK check at a time.
* NONE: one TX/RX at a time, no individual payload ACK check.
* LAST: prime one TX; observe RX-ready, then queue the next TX before consuming
  ready RX only if that same status snapshot says TX-ready. Otherwise drain RX
  before waiting for TX. Maximum two in flight; no extra clock after the last byte.

NONE/LAST preserve 8 µs end settling and require ACK to remain high for 13 CPU/8
ticks (~3 µs), within a bounded timeout. Never clear the final ACK latch after RX.
Individual ACK pulses cannot reliably be counted using a coalescing latch while
two bytes overlap. A custom bus without `receive_block` uses serial fallback.

## Card and MMCE controls

Card command helpers validate inputs, own selection lifetime, verify markers,
sector address echoes and XOR checksum, and publish failure-byte diagnostics.
Normal writes protect sector zero; raw writes deliberately permit it. Writes do
not perform hidden readback or retries. Directory utilities are hardware-free.

`mmce/mmce.c` owns commands `20` ping, `21` game ID, `22/23` previous/next
channel, `24/25` previous/next card, `26` card name, `27` reset, and `42` bulk
card read ([ps1-mmce-control.md](ps1-mmce-control.md)). These are separate from
Sony card commands and from command `28` filesystem framing. The numbering
follows the PS1 Game ID transmission specification and the sd2psXtd firmware;
reply shapes of older firmware are accepted (see the control document).

## Raw filesystem layer

`mmce/mmce_fs.c` implements the authoritative [wire specification](ps1-mmce-fs.md).
It handles framing, bounded POLL, block sequencing, markers, 64-bit seek/size
encoding, and payload delivery. Return zero denotes valid transport/protocol;
device results are separate optional byte outputs. Negative values are client
transport, reply, argument or range failures. Null result outputs do not change
retry behavior. Raw calls do not replay stream callbacks or writes.

Read outputs can contain a valid prefix on failure/EOF. Write outputs count only
a validated device footer's accepted prefix, never merely transmitted bytes.
On an interrupted write the current request's acceptance is unknown: the SDK
returns zero for that request and does not imply zero side effects. High-level
multi-request writes retain counts from earlier confirmed requests.

The optional commands share the same framing code. READ_FILE, READ_AT and READ_SECTORS use
one stream reader (`read_impl`); READ_AT additionally accepts a first block in
the request selection. The disc calls (experimental) reuse the staged open/close helpers
(OPEN_DISC_BLOB opens a view like OPEN_FILE), and GET_TOC, GET_SUBQ and
GET_SUBQ_AT are single selections. An optional command the device lacks is detected at the
reserved header byte (`FF`) and returned as `MMCE_FS_UNSUPPORTED` before any
parameter is sent, so it never leaves a stage behind. The fast ACK request is a
per-slot flag that only changes the reserved byte's value at reloads <= 0x20.

For non-blocking hosts (for example a resident running inside a game) a custom
bus may decline a selection by returning `MMCE_FS_BUSY` from `select`; every call
then returns that value without touching the bus. `mmce_fs_abort_step()` is one
ABORT selection that returns 1 while the device is still busy, so recovery can
be spread over several frames.

Directory names are fully consumed even if the caller buffer is too small.
Exact-capacity NUL-terminated output is accepted; `name_length` excludes NUL.
Malformed type, length or termination is REPLY, true truncation is RANGE.
The footer is consumed before publishing an entry. Capabilities use an open-flag
mask, not an operation bitmap, and are validated by the stateful layer.

## Stateful filesystem and configuration

`mcfs_init_raw()` discovers/validates protocol 1.0 and request limits, with explicit
current per-slot settings. It does not read configuration or automatically retry.
`mcfs_init()` starts at 0x88/EACH, discovers capabilities, and reads at most 512
bytes from `.mmceps1/config.ini`, using conservative settings. Missing, oversized
or malformed configuration leaves defaults; I/O or failed cleanup prevents ready
state. `mmce/config.c` is a bounded allocation-free parser.

```ini
[sio]
factor=1
reload=0x14
read_mode=pipeline
```

Required values are unique. Reload is 2…0x88, rounded down to even; modes are
`ack_each`, `no_ack`, `pipeline`. Configuration never implicitly calibrates or
rewrites disk. Metadata commands remain conservative between configured reads.

Configured read recovery captures the starting position, runs a request, and on
transport/framing failure checks ABORT, restores that position with native 64-bit
SEEK, and sends a **new READ_FILE command**. It tries pipeline → NONE → EACH,
then reload +2 and restarts that order, stopping at 0x88/EACH. Successful chunks
are counted once; failed-attempt prefixes are overwritten, not accumulated.
Successful downgraded settings remain in the context. EOF/device errors are not
retried. Failed recovery halts. This cannot detect silent payload corruption;
applications can compare a CRC against known content.

`mcfs_seek()` uses a single signed-64-bit wire request; `mcfs_tell()` returns u64.
File sizes/positions support large files, subject to backend and INT64_MAX seek
limits. Counts and individual request lengths remain bounded u32. File/directory
handles remain valid after ambiguous negative close errors so callers can recover.
Validated OK, BAD_HANDLE or close IO_ERROR consumes the handle. `mcfs_stat()` scans
the parent directory and performs checked close/recovery; it is not a direct
device stat command and does not canonicalize filesystem aliases.

## Firmware integration

The device implementation lives in sd2psx firmware `src/ps1/ps1_mmce_fs*`, not in
this repository. Core 1 parses staged SIO commands; Core 0 performs storage work.
Publication is bounded by ring ownership and the critical section. Read completion
must retire the saved origin so a later unrelated ABORT cannot rewind a completed
read. Check cancellation between producer blocks and reclaim undelivered handles.

Validate total write length before starting. Consume each worker write completion
exactly once, before waiting on another header. Report accepted prefixes even on
storage error. The checked storage path must not repeat the full buffer after
SdFat partially advances its position and returns zero. Closing must invalidate
a public mapping even when the storage descriptor is released with a sync error.
Iterator resource/I/O errors must not become sticky EOF.

The read inter-block wait is bounded to 1 ms, checks cancellation and terminal
buffer state, and stops when no producer work remains. Storage grouping and
direct STAT are possible future internal/protocol improvements; no PS2 firmware
implementation is used as the conformance reference.

## Build, install and verification

See the README for host/cross/install commands. `PS1_MMCE_BUILD_TESTS` enables
standalone mocks; `PS1_MMCE_SANITIZERS` instruments libraries as well as tests.
`PS1_MMCE_LTO` is opt-in. Use matching compiler/plugin tooling for LTO archives.
The optional private loader target omits diagnostic timing collection only.

Tests exercise packet scripts (including fast ACK, unsupported extensions,
busy buses, READ_AT hits/misses/EOF and every disc command), 64-bit seeks and large directory sizes, short
read/write results, exact-capacity names, invalid capabilities, configuration,
position-preserving failover and real archive linkage. MCTest adds adversarial
register-model/timer/pipeline tests, application benchmark recovery, EXE artifact
checks, and FreePSXBoot integration. Firmware tests exercise its actual handlers
with mocked storage. None replace real-console timing/SD fault tests.

Useful hardware checks: same file/reload/count in all three read policies,
both ports with additional controller/card loading, repeated sessions, interrupted
selections, EOF, exFAT files >4 GiB, close sync failure and partial SD writes.
Keep protocol golden traces alongside tests when introducing future extensions.
