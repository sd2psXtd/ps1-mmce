# PS1 MMCE FS Protocol

## Overview

MMCE FS provides synchronous file and directory access to the mounted SD-card
filesystem through PlayStation SIO0. This document defines **protocol 1.0**,
identified by capability version **`0x0100`**, magic **`MFS1`**, and command
**`0x28`**. This is the initial specification of this project. All seek offsets,
seek results, and directory file sizes are 64-bit.

The protocol uses staged commands: send a request, deselect the device, and use
`POLL` to obtain results or transfer blocks. No filesystem operation requires the
console to hold selection while the SD card is busy. Delivered handles survive
individual selections and `ABORT`; reset, card changes, and device remounts can
invalidate them. Only one staged operation may be outstanding per device.

### Notation

* **OUT** is the byte sent by the console; **IN** is the simultaneous device reply.
* `XX` is an unspecified reply and must not be interpreted.
* `00*` means a console dummy byte; use zero unless specified otherwise.
* Integers are **big-endian**. Signed offsets use 64-bit two's complement.
* Table offsets count **wire bytes**, starting at zero for a selected command.
  Tables labeled *body* restart at zero after the common header. Ranges include
  both endpoints. Variable-length fields have exactly the declared byte count.
* A response terminator is `FF`, not a result code. A field may also contain `FF`;
  its position, rather than its value alone, determines its meaning.

### SIO and ACK

The ordinary bus setup is SIO0 MODE `0x000D`, BAUD reload `0x0088`, synchronous
8-bit transfer. The console selects the required port and waits for selection
to settle. Select exactly one device; SIO0 clock, data and ACK are shared across
ports. Controller polling and BIOS card drivers must not interleave transactions.

Wait for TX readiness before transmitting and **RX readiness before reading DATA**.
Ordinarily check the ACK interrupt and the return of ACK to its inactive high
level after each nonterminal byte. The final terminator does not require ACK.
Clear the old ACK latch before transmitting, not after receiving the final byte.
CPU interrupt-latch ownership is independent of the SIO ACK latch.

During read payloads only, accelerated hosts may omit individual ACK waits or
use a bounded two-byte pipeline. These are host transport policies, not different
wire formats or advertised capabilities. They must consume exactly one reply
per transmitted byte, stop at block boundaries, wait for the ACK of the block's
last byte, and observe ACK high before the next field. A fixed pause is not
enough there: the device ACKs that byte when it knows the availability field,
which can take a millisecond while its storage is slow; a field clocked earlier
reads `FF`. They provide no additional integrity guarantee. Headers, block metadata, availability, and footers use normal byte
exchanges. A host must validate such acceleration for its device and wiring.

#### Fast ACK request (optional)

A host that already runs the payload at reload `0x20` or faster may send `A5`
instead of `00` in the reserved header byte (wire byte 3). The device answers
`00` as usual and, for the rest of that selection only, asserts /ACK about
0.5 µs after each byte instead of the stock ~3.2 µs; the pulse width stays
2.4 µs. Deselection restores the stock timing, so every selection that wants it
requests it again (including each POLL). At slower reloads the request must not
be sent: the shortened ACK could then fall inside the byte. Firmware without
the extension ignores the value, so no probing or fallback is needed. ABORT has
no reserved byte and always uses stock timing. The stock timing meets the
console's own requirements (psx-spx: /ACK low for at least 2 µs, not within
the first 2–3 µs after the last clock); the fast timing is only for hosts that
poll ACK themselves, never for the BIOS card driver.

The SDK uses bounded approximately 10 ms byte waits, 100 µs poll spacing and at
most 2,000 consecutive idle polls. The total wall time also includes wire and
storage time. These are SDK limits, not a promise that every SD operation takes
200 ms. A timeout ends the selection and requires explicit recovery.

### Selection boundaries

Every selection starts with the header below and ends by deselecting after its
terminator. Ordinary deselection **preserves the staged operation**. Unexpected
deselection makes the current exchange uncertain; it is not an implicit `ABORT`.
Do not resume an interrupted payload by clocking additional bytes. Issue `ABORT`,
wait for completion, seek to the known starting offset, and send a **new read
request**. Never automatically repeat a write: storage side effects may already
have occurred.

## Common header

| Offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `81` | `XX` | Memory-card device select |
| 1 | `28` | `XX` | MMCE FS command |
| 2 | Subcommand | `5A` | Filesystem selector and identification marker |
| 3 | `00` or `A5` | `00` | Reserved byte; `A5` = fast ACK request (see SIO and ACK); omitted for `ABORT` |
| 4… | Body | Body | Subcommand-specific exchange |

The initial header uses the standard clock. A validated accelerated host may
change the reload after byte 2's ACK, before byte 3. Each new selection begins at
standard speed. Unsupported subcommands cancel any outstanding operation and
return terminal `FF` at wire byte 3 instead of the reserved byte's normal `00`
reply. Deselect after observing that terminal response.

## Subcommands

| ID | Name | Request parameters | Completed result |
|---|---|---|---|
| `00` | GET_CAPABILITIES | None | Capability frame |
| `01` | OPEN_FILE | Flags, path | Result, handle |
| `02` | CLOSE_FILE | Handle | Result |
| `03` | READ_FILE | Handle, block count, final length | Read stream |
| `04` | WRITE_FILE | Handle, byte length | Write stream and count |
| `05` | SEEK_FILE | Handle, signed offset, origin | Result, position |
| `06` | REMOVE_FILE | Path | Result |
| `07` | CREATE_DIR | Path | Result |
| `08` | REMOVE_DIR | Path | Result |
| `09` | RENAME | Source path, destination path | Result |
| `0A` | OPEN_DIR | Path | Result, handle |
| `0B` | READ_DIR | Handle | Entry or EOF |
| `0C` | CLOSE_DIR | Handle | Result |
| `0D` | POLL | None | Active stage's response |
| `0E` | ABORT | None, no reserved header byte | BUSY or terminator |
| `0F` | CLOSE_ALL | Reserved byte | Result — optional, see below |
| `10` | OPEN_DISC | Path of a `.mmcd` | Result, disc handle — [disc extension](ps1-mmce-disc.md) |
| `11` | GET_TOC | Disc handle, track | TOC frame — [disc extension](ps1-mmce-disc.md) |
| `12` | READ_SECTORS | Disc handle, LBA, count, format | Read stream — [disc extension](ps1-mmce-disc.md) |
| `13` | CLOSE_DISC | Disc handle | Result — [disc extension](ps1-mmce-disc.md) |
| `14` | READ_AT | Handle, offset, block count, final length | Read stream — extension, see below |

`10`–`13`, `15`–`17`, `19` and `1B` are the **experimental** disc commands; `0F` and `14` are
the optional CLOSE_ALL and READ_AT. All of them are part of protocol 1.0 but optional,
and the disc commands are not covered by the 1.0 compatibility promise. A client
discovers an optional command by using it: a device without it answers terminal `FF` at wire
byte 3 (see Common header) and nothing is staged.

### Results

| Value | Name | Meaning |
|---|---|---|
| `00` | OK | Operation completed successfully |
| `01` | EOF | End of file or directory; a read may include a prefix |
| `02` | UNSUPPORTED | Operation/version/feature unsupported |
| `03` | INVALID | Invalid argument, flags, path or object type |
| `04` | BAD_HANDLE | Invalid, stale or incorrectly typed handle |
| `05` | ACCESS | Access mode or open-object protection prevents operation |
| `06` | NOT_FOUND | Requested object absent |
| `07` | EXISTS | Object already exists |
| `08` | NO_SPACE | Storage explicitly reports insufficient space |
| `09` | IO_ERROR | Storage or metadata I/O failure |
| `0A` | NAME_TOO_LONG | Path/entry cannot fit the supported limit |
| `0B` | BAD_CRC | Reserved; 1.0 has no wire CRC |
| `0C` | NO_HANDLES | Public or temporary handle resources exhausted |
| `0D` | NOT_EMPTY | Directory is not empty |
| `0E` | RANGE | Length, position or arithmetic outside supported range |
| `FF` | INTERNAL | Device cannot accept this stage or internal failure |

`F0` is **BUSY**, `01` is **BLOCK_READY**, and `02` is **COMPLETE** when occurring
as stream/status markers. Their position distinguishes them from result codes.
Generic backend failures must not be mislabeled NO_SPACE. Neither platform's
protocol guarantees a particular errno mapping for every physical storage fault.

## Shared parameters and response bodies

### Path

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0–1 | `N:u16` | `00` | Byte count including terminating NUL |
| 2…N+1 | UTF-8 bytes, final `00` | `00` | Relative SD-root path |

`N` must not exceed `max_path` (current firmware 240). File and mutation paths
must be nonempty. Directory root may be encoded as `N=0`, or `N=1` with NUL.
Paths have no leading/trailing slash, backslash, empty components, `.` or `..`
components, embedded NUL, control bytes, or malformed UTF-8. There is no sandbox:
paths address the SD root. Filesystem case/alias behavior is implementation-defined;
do not rely on spelling variants to distinguish objects. Names cannot represent
arbitrary non-UTF-8 filesystem byte sequences.

### Request accepted / device busy

After all parameters:

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `00*` | `F0` | Request accepted; operation outstanding |
| 1 | `00*` | `FF` | End this selection; later send POLL |

When validation or scheduling rejects a request immediately, the device returns
the command's rejection frame instead. No BUSY means no new accepted stage.
`INTERNAL` may be retried only after a complete terminal response and a suitable
delay; an uncertain selection first requires `ABORT`.

Do not submit a new staged command while another stage is outstanding. Complete
that stage with `POLL`, or finish `ABORT`, first. If the device cannot accept even
the parameter stage, it may start the following rejection frame at **wire byte
4**, in place of the first parameter's normal zero reply:

| Commands | Early rejection body | Meaning |
|---|---|---|
| OPEN_FILE, OPEN_DIR | `FF FF FF` | INTERNAL, invalid handle, terminator |
| READ_FILE, WRITE_FILE | `02 FF 00 00 00 00 FF` | COMPLETE, INTERNAL, zero count, terminator |
| Other staged commands | `FF FF` | INTERNAL, terminator |

The console must stop sending parameters once a nonzero reply indicates early
rejection. It may clock dummy bytes to finish the known rejection frame. If it
cannot identify or completely receive that frame, deselect and perform checked
`ABORT` before a fresh request. Early rejection does not replace or consume an
already outstanding operation. The SDK reports an unexpected parameter reply
as a client REPLY error; it does not silently resume a dirty staged session.

### Result-only frame

| Body offset | OUT | IN |
|---:|---|---|
| 0 | `00*` | Result |
| 1 | `00*` | `FF` |

### Handle frame

| Body offset | OUT | IN |
|---:|---|---|
| 0 | `00*` | Result |
| 1 | `00*` | Handle on OK, `FF` on failure |
| 2 | `00*` | `FF` |

Handles are opaque byte IDs, not shared storage descriptors. `FF` is invalid.
File and directory handles are typed and only valid on the device that issued
them. Capacity is advertised; current firmware has four delivered handles.

## 00 — GET_CAPABILITIES

No parameters or POLL. After the common header:

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `00*` | `00` | Result OK |
| 1–4 | `00*` | `4D 46 53 31` | ASCII `MFS1` |
| 5–6 | `00*` | `01 00` | Protocol version 1.0 |
| 7 | `00*` | Buffer count | Read-ahead ring capacity, nonzero |
| 8 | `00*` | `08` | Read block shift; 1 << 8 = 256 bytes |
| 9–10 | `00*` | Max read blocks:u16 | 1…4096 |
| 11–12 | `00*` | Max write request:u16 | 1…4096 bytes |
| 13–14 | `00*` | Max path:u16 | 2…240 bytes including NUL |
| 15 | `00*` | Max handles | Nonzero public handle capacity |
| 16 | `00*` | Supported open flags | Bit mask, **not** an operation bitmap |
| 17 | `00*` | `FF` | Capability-frame sentinel; ACK expected |
| 18 | `00*` | `FF` | Selection terminator; no ACK required |

Current response body:
`00 4D 46 53 31 01 00 10 08 10 00 10 00 00 F0 04 3F FF FF`.
Check magic, version, block shift and limits before filesystem commands. Reduced
write/read/path/handle limits are allowed within those bounds. Buffer capacity
does not restrict total read length: POLL permits producer/consumer overlap.

## 01 — OPEN_FILE

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Flags | `00` | Open access and options |
| 1–2 | Path length:u16 | `00` | Including NUL |
| 3… | Path | `00` | Exactly the declared count |
| Next | `00*` | `F0` or result | BUSY or immediate handle rejection frame |
| Following | `00*` | `FF` | BUSY terminator; handle frame has an extra `FF` |

Accepted requests complete through POLL's handle frame. Immediate rejection also
uses a handle frame: result, invalid handle `FF`, terminal `FF`.

| Mask/value | Meaning |
|---|---|
| Access bits `03`: `00` | Read only |
| Access bits `03`: `01` | Write only |
| Access bits `03`: `02` | Read/write |
| Access bits `03`: `03` | Invalid |
| `04` | Append |
| `08` | Create |
| `10` | Truncate |
| `20` | Exclusive create |

Unknown bits are invalid. APPEND/CREATE/TRUNCATE require writable access.
EXCLUSIVE requires CREATE. Access failures do not publish a usable handle.
CREATE in a directory that does not exist reports NOT_FOUND.

## 02 — CLOSE_FILE

| Body offset | OUT | IN |
|---:|---|---|
| 0 | Handle | `00` |
| Next | `00*` | `F0` or result |
| Following | `00*` | `FF` |

Accepted requests complete through POLL's result-only frame. Closing relinquishes
the device handle even if syncing reports IO_ERROR. BAD_HANDLE also means it is
not usable. If the reply is interrupted, the host cannot know whether close ran;
retain the handle for checked cleanup rather than silently forgetting it.

## 03 — READ_FILE

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Handle | `00` | Readable file |
| 1–2 | Block count B:u16 | `00` | Includes the final block |
| 3–4 | Final length L:u16 | `00` | Bytes in final block |
| Next | `00*` | `F0` or `02` | BUSY or immediate completion footer |

Zero length is `(B,L)=(0,0)`. Otherwise `1 <= B <= max_read_blocks` and
`1 <= L <= 256`. Requested bytes are `(B-1)*256+L`; maximum is 1 MiB. For 257
bytes send `00 02 00 01`. Immediate validation failure returns the completion
footer below with count zero. POLL produces BUSY, a block, or a footer.

### Read block body

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `00*` | `01` | BLOCK_READY |
| 1–2 | `00*` | Sequence:u16 | Starts at zero; increments per delivered block |
| 3–4 | `00*` | Length:u16 | 1…256; never larger than requested remainder |
| 5…4+L | `00*` | Payload | Exactly L bytes; no dummy remainder |
| 5+L | `00*` | Availability | `01` = another block follows, `00` = stop selection |

With availability `01`, the next byte is another BLOCK_READY marker and its
metadata/payload. With `00`, clock terminal `FF` and deselect. If the full requested
count has been delivered, that terminator completes the read: **no extra footer**.
Otherwise send another POLL for remaining blocks or a completion footer. A short
block contains real prefix bytes; the host must not manufacture the remaining
requested bytes. Availability is not a promise of EOF or of remaining capacity.

### Completion footer (READ and WRITE)

| Body offset | OUT | IN |
|---:|---|---|
| 0 | `00*` | `02` (COMPLETE) |
| 1 | `00*` | Result |
| 2–5 | `00*` | Actual byte count:u32 |
| 6 | `00*` | `FF` |

Read count must equal the sum of payload bytes already delivered and cannot exceed
the request. EOF may carry a nonzero prefix. Payloads have no CRC/checksum; callers
requiring corruption detection must validate content themselves.

## 04 — WRITE_FILE

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Handle | `00` | Writable file |
| 1–4 | Byte length:u32 | `00` | 0…advertised max write request |
| Next | `00*` | `F0` or `02` | BUSY or immediate footer |

An oversized request is rejected before storage side effects. POLL returns BUSY,
COMPLETE, or requests a block:

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `00*` | `01` | Device ready for a write block |
| 1–2 | Sequence:u16 | `00` | Expected sequence, starting at zero |
| 3–4 | Length:u16 | `00` | 1…min(256, requested remainder) |
| 5…4+L | Payload | `00` | Exactly L bytes |
| 5+L | `00*` | `F0` | Block queued for storage |
| 6+L | `00*` | `FF` | Deselect; POLL for commit/next block |

Invalid sequence/length produces a COMPLETE footer in place of the payload stage.
After the last block, POLL for the final COMPLETE footer. Its count is the prefix
**accepted by storage**, not merely clocked into the device. A storage error can
report a partial count. OK requires count equal to the entire request. Every
worker completion is counted once even if a later selection is interrupted.
Transport failure without a valid footer leaves the accepted count unknown;
do not blindly retry. Storage acceptance is not a power-loss durability guarantee.

## 05 — SEEK_FILE

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Handle | `00` | File handle |
| 1–8 | Offset:i64 | `00` | Signed two's-complement offset |
| 9 | Origin | `00` | `00` start, `01` current, `02` end |
| Next | `00*` | `F0` or result | BUSY or result-only rejection |

Completed POLL response:

| Body offset | OUT | IN |
|---:|---|---|
| 0 | `00*` | Result |
| 1–8 | `00*` | Position:u64; zero on device error |
| 9 | `00*` | `FF` |

Arithmetic is checked before touching storage. Target must be `0…INT64_MAX`;
negative absolute offsets and overflows are RANGE, unknown origin is INVALID.
Unsupported backend seeks return an error without moving the file position.
This is not a sparse-file allocation API: seeking beyond EOF may fail. Large
files require a capable filesystem such as exFAT; FAT32 cannot store >4 GiB files.

Examples: offset +4 GiB = `00 00 00 01 00 00 00 00`;
offset −4 GiB = `FF FF FF FF 00 00 00 00`;
offset −17 = `FF FF FF FF FF FF FF EF`.
Tell is SEEK with offset zero and origin current.

## 06 — REMOVE_FILE, 07 — CREATE_DIR, 08 — REMOVE_DIR

Each body is exactly one Path field followed by BUSY or a result-only rejection.
After BUSY, POLL returns a result-only frame.

* REMOVE_FILE rejects directories and protected open objects.
* CREATE_DIR creates the named directory; existing objects report EXISTS, a
  missing parent directory NOT_FOUND.
* REMOVE_DIR requires an empty directory; otherwise NOT_EMPTY. It does not recurse.
* Paths are nonempty. No operation reports success before its worker result.

## 09 — RENAME

| Body offset | OUT | IN |
|---:|---|---|
| 0… | Source Path (u16 count + bytes) | `00` |
| Next… | Destination Path (u16 count + bytes) | `00` |
| Next | `00*` | `F0` or result |
| Following | `00*` | `FF` |

POLL returns a result-only frame. Both paths are nonempty. Renaming protected
open objects is rejected. Existing destination handling follows the documented
device policy (current firmware returns EXISTS); no recursive copy is implied.
A destination whose parent directory does not exist reports NOT_FOUND.

## 0A — OPEN_DIR

Body: one Path field, then BUSY or immediate **handle frame** rejection. Empty
path selects the SD root. POLL returns a handle frame. Directory handles are not
readable/writable file handles and do not support SEEK.

## 0B — READ_DIR

| Body offset | OUT | IN |
|---:|---|---|
| 0 | Directory handle | `00` |
| Next | `00*` | `F0` or result |
| Following | `00*` | `FF` |

POLL returns BUSY, a result-only error/EOF, or the entry body:

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | `00*` | `00` | Result OK |
| 1 | `00*` | Type | `00` regular file, `01` directory |
| 2–9 | `00*` | Size:u64 | Byte size; directories report zero |
| 10–11 | `00*` | N:u16 | Name byte count **including NUL** |
| 12…11+N | `00*` | Name | UTF-8 basename, exactly one final NUL |
| 12+N | `00*` | `F0` | Entry delivered; no outstanding entry stage |
| 13+N | `00*` | `FF` | Terminator |

Send a new READ_DIR for each entry; the `F0` trailer is not a request to repeat
POLL. Name counts are 1…max_path; empty/overlong/unrepresentable names may report
an error. SDK `name_length` excludes the wire NUL. The host must consume the full
entry even when its output buffer is too small. Dot entries are omitted. EOF is
sticky for this directory iteration. Resource/storage errors are not EOF.

## 0C — CLOSE_DIR

Same request and result-only framing as CLOSE_FILE, using a directory handle.
The close/error ownership rule is the same: IO_ERROR can accompany release;
an interrupted reply is ambiguous and requires checked cleanup.

## 0D — POLL

After the common header, clock one extra reserved reply before the active stage:

| Wire offset | OUT | IN |
|---:|---|---|
| 4 | `00*` | `00` |
| 5… | Stage-specific bytes | BUSY, result, block or COMPLETE body |

Repeat after BUSY with a delay and bounded retry budget. A POLL with no active
session returns result INTERNAL followed by FF. POLL never starts a new operation.
The outstanding command determines how to decode the response: e.g. `00` can
start a handle result, seek result, or directory entry, not an untyped packet.

## 0E — ABORT

ABORT omits byte 3 of the ordinary header:

| Wire offset | OUT | IN |
|---:|---|---|
| 0 | `81` | `XX` |
| 1 | `28` | `XX` |
| 2 | `0E` | `5A` |
| 3 | `00*` | `FF` if cancellation complete, otherwise `F0` |
| 4 (only after F0) | `00*` | `FF` |

Use standard speed for recovery. Repeated ABORT selections wait for the same
cancellation rather than restarting it. An idle first ABORT also reclaims handles
whose delivery was interrupted. Delivered handles remain owned by the client;
close them explicitly. Pending results/blocks are discarded. Already accepted
write bytes are not undone. Interrupted-read position is not a host guarantee:
seek explicitly to a known offset before issuing a fresh READ_FILE. An ABORT
timeout or failed seek ends automatic recovery; do not continue on dirty state.

## 0F — CLOSE_ALL (optional)

Same request and result-only framing as CLOSE_FILE; the handle byte is reserved
and sent as `00`. The device closes every file, directory and disc handle,
including blob views; uncommitted replace blobs are discarded. Every handle is
released even when the result is IO_ERROR (a file failed to sync).

A device may keep handles until they are closed, across card switches and
console resets, since neither restarts it (sd2psXtd does). A client that starts up can send CLOSE_ALL
to release handles an earlier program left open. It also closes handles that
other code in the same program holds. A device without CLOSE_ALL answers
terminal `FF` at wire byte 3.

## 14 — READ_AT (optional)

Positionless read: one transaction replaces SEEK_FILE + READ_FILE. The device
keeps a read-ahead ring per file handle and refills it while idle, so a request
at or shortly after the previous one usually starts streaming at once.

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Handle | `00` | Readable file |
| 1–4 | Offset:u32 | `00` | Byte offset; offset + requested bytes must not exceed 2³² |
| 5–6 | Block count B:u16 | `00` | As READ_FILE |
| 7–8 | Final length L:u16 | `00` | As READ_FILE |
| Next | `00*` | `01`, `F0` or `02` | Ring hit: first block (Read block body); miss: BUSY; or immediate completion footer |

Length rules, the block stream, availability bytes, short blocks at EOF and the
completion footer are exactly those of READ_FILE (§03). On a hit, the read block
body starts at the next byte of this same selection; on a miss, the stream
follows on POLL. Validation failures return the completion footer with count
zero (e.g. RANGE, BAD_HANDLE, INTERNAL while another stage is outstanding).

Rules:

* The handle's file position is **unspecified** afterwards. SEEK_FILE before
  using READ_FILE or WRITE_FILE on the same handle.
* A new READ_AT replaces an unfinished READ_AT stream without ABORT. Other
  staged commands discard the read-ahead ring first; it is refilled later.
* The ring holds data of one handle at a time; alternating handles still works
  but every switch is a miss.
* Firmware without READ_AT answers terminal `FF` at wire byte 3.

Example: 300 bytes at offset `0x1000` from handle 4, ring hit:
OUT `81 28 14 00 04 00 00 10 00 00 02 00 2C`, then clock `01 00 00 01 00`,
256 payload bytes, availability `01`, `01 00 01 00 2C`, 44 payload bytes,
availability `00`, terminal `FF`. The full count has been delivered: no footer.

## Worked read exchange

Read 257 bytes from handle 1, assuming both blocks are immediately available:

1. Select; OUT `81 28 03 00 01 00 02 00 01 00 00`.
   Header marker is `5A`, parameter replies are zero, final replies `F0 FF`.
2. Deselect, wait, select; OUT `81 28 0D 00 00`, reading `5A`, zero, zero.
3. Clock `01 00 00 01 00`, 256 payload replies, availability `01`.
4. Clock `01 00 01 00 01`, one payload reply, availability `00`, terminal `FF`.
5. Deselect. Exactly 257 payload bytes complete this request; no footer follows.

If only 100 bytes remain, the block length is 100 and availability is zero. A
subsequent POLL supplies `02 01 00 00 00 64 FF`: EOF, actual count 100.

## Relationship to the PS2 MMCE protocol

The presentation follows the [PS2 MMCE FS protocol reference](https://github.com/ps2-mmce/mmceman/blob/main/docs/MMCE%20FS%20Protocol.md).
This comparison is of **wire protocols**, not PS2 firmware implementations.

| Topic | PS2 reference | PS1 1.0 decision |
|---|---|---|
| Device/command framing | `8B`, individual FS commands, `AA` marker | `81 28`, FS subcommands, `5A` |
| Read request | 32-bit byte length | Two u16 fields, same four-byte cost; retained tested framing |
| Block size | 256 bytes for SIO2 packets | 256 bytes with explicit sequence and actual block length |
| Short read | Requested wire payload can include dummy remainder | Send real prefix only; EOF/footer reports actual count |
| Completion count | Explicit actual-count footer | Mandatory write/short-read footer; full-read count implicit in blocks |
| Write grouping | Up to 4 KiB storage groups | Max 4 KiB request, 256-byte staged blocks; grouping is internal/future work |
| Readiness | Long ACK waits and queued SIO2 packet bytes | BUSY/POLL, no SIO2 padding or dummy byte alignment |
| Seek | Separate 32-bit/64-bit commands | One native signed-64-bit SEEK, unsigned-64-bit result |
| Directory metadata | PS2 stat record with low/high size words | Compact type + u64 size + bounded name |
| Open options | Different append/create/truncate/exclusive masks | Preserve PS1 masks; do not interchange constants |
| Status | Platform-specific status/errno facilities | Explicit per-operation result codes and capabilities |
| Direct metadata query | GETSTAT | SDK scans parent; direct STAT is a possible extension |

Byte-count requests and storage write grouping are useful design ideas, but do
not justify changing a working PS1 transport during initial specification.
Potential extensions need new negotiation/versioning, paired conformance tests,
and hardware timing measurements. 1.0 does not add SIO2-specific alignment,
wire CRC, a sandbox, or indefinite ACK waits.
