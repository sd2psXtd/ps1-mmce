# PS1 MMCE FS — Disc Image Commands (experimental)

Status: **experimental, part of protocol 1.0.** The commands, frames and the
`.mmcd` format may change incompatibly in a 1.x release. Implemented by the
sd2psx firmware (PS1 MMCE FS), the PCSX-Redux MMCE device model and this
repository's client API (`mmce_fs_open_disc`, `_get_toc`, `_read_sectors`,
`_close_disc`, `_get_subq`, `_get_subq_at`, `_open_disc_blob` in
`mmce/mmce_fs.h`). These are optional commands of protocol 1.0
([ps1-mmce-fs.md](ps1-mmce-fs.md)); they change no core command or frame.

## Purpose

Give the console sector-addressed access to a CD image stored as a single
`.mmcd` file ([ps1-mmce-image.md](ps1-mmce-image.md)). A resident CD-library
replacement can then issue "N sectors at disc LBA X in format F" instead of
computing byte offsets into a BIN file. The image holds the track table and the
sectors at fixed offsets, so the device needs no text parsing and no per-track
file lookup.

This removes, on the console:

* CUE parsing and the single-FILE restriction (multi-track discs with audio
  tracks are usable; the packer folds them into one image),
* stride/offset arithmetic (2048 vs 2352 images, MODE1 vs MODE2 headers),
* the separate SEEK transaction before every non-sequential read,
* a fixed-size TOC table: track positions come from the device.

It does not play audio; audio tracks are only readable as raw frames.

## Discovery

No new capability field. A client probes by sending `OPEN_DISC`: a 1.0 device
answers the unsupported subcommand with terminal `FF` at wire byte 3 (1.0
§Common header), without an ACK. The client must then fall back to file access
or refuse; the library reports this as `MMCE_FS_UNSUPPORTED`.
`GET_CAPABILITIES` is unchanged.

## Subcommands

| ID | Name | Request parameters | Completed result |
|---|---|---|---|
| `10` | OPEN_DISC | Path of an `.mmcd` image | Handle frame (disc handle) |
| `11` | GET_TOC | Disc handle, track | TOC frame (immediate, no POLL) |
| `12` | READ_SECTORS | Disc handle, LBA, count, format | Read stream (as READ_FILE) |
| `13` | CLOSE_DISC | Disc handle | Result |
| `15` | GET_SUBQ | Disc handle, entry index | 18-byte reply (immediate, no POLL) |
| `16` | OPEN_DISC_BLOB | Disc handle, tag, access | Handle frame (view; [ps1-mmce-image.md](ps1-mmce-image.md) §3.2) |
| `17` | GET_SUBQ_AT | Disc handle, LBA | 9-byte reply (immediate, no POLL, also while a read is staged) |

Disc handles are a third handle type: they are not file or directory handles
and are rejected by every core command (BAD_HANDLE). They count against the
advertised handle capacity. The device keeps the image open for the lifetime of
the handle; blob views (OPEN_DISC_BLOB) get handles `11`…`14` and do not count.

### Addressing

`LBA` is an unsigned 32-bit disc address where `0` is MSF 00:02:00, i.e. the
same value libcd's `CdPosToInt` returns. The INDEX 01 of track 1 is LBA 0.
Track pregaps (INDEX 00) have the LBAs that precede their INDEX 01; the image
stores them like any other sector.

## 10 — OPEN_DISC

Body: one Path field (1.0 §Path) naming the `.mmcd` image, then BUSY or an
immediate handle-frame rejection, exactly as OPEN_DIR. POLL returns a handle
frame.

The device validates the image as listed in
[ps1-mmce-image.md](ps1-mmce-image.md) §3.1 before reporting OK and keeps the
track table, subchannel table and blob directory in RAM.

| Result | Meaning |
|---|---|
| OK | Disc mounted; handle valid |
| NOT_FOUND | No such file |
| UNSUPPORTED | Not an `.mmcd` image (magic), or an unknown version or required flag. A CUE path is UNSUPPORTED. |
| INVALID | Header CRC, track table, length or blob directory check failed |
| NO_HANDLES | No handle or internal file slot available |

One disc may be mounted at a time; a second OPEN_DISC reports NO_HANDLES.

## 11 — GET_TOC

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Disc handle | `00` | |
| 1 | Track T | `00` | `00` = summary, `01`…`63` = track number (binary, not BCD) |
| 2 | `00*` | Result | |
| 3 | `00*` | First track | Summary: first track number; track: track type |
| 4 | `00*` | Last track | Summary: last track number; track: `00` |
| 5–8 | `00*` | LBA:u32 | Summary: lead-out LBA; track: INDEX 01 LBA |
| 9 | `00*` | `FF` | Terminator |

The TOC is held in device RAM after OPEN_DISC, so GET_TOC completes in the
same selection without BUSY/POLL and without an outstanding stage. It must not
be sent while another stage is outstanding (1.0 rule). On error, bytes 3–8 are
zero. Track type: `00` audio, `01` MODE1, `02` MODE2. A nonexistent track is
RANGE.

## 12 — READ_SECTORS

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Disc handle | `00` | |
| 1–4 | LBA:u32 | `00` | First sector |
| 5–6 | Count C:u16 | `00` | Sectors, 1…max |
| 7 | Format F | `00` | See below |
| Next | `00*` | `F0` or `02` | BUSY or immediate completion footer |

The requested byte count is `C × size(F)`, and must not exceed the 1.0 read
limit (`max_read_blocks × 256`). POLL delivers exactly the READ_FILE stream
(1.0 §Read block body / §Completion footer): 256-byte blocks with sequence
numbers, availability bytes, no footer after a complete delivery, and the
footer for errors or a short result. Blocks do not align with sectors.

| F | Name | Bytes/sector | Source within a 2352-byte sector |
|---|---|---:|---|
| `00` | DATA | 2048 | MODE1: 16…2063. MODE2: 24…2071 (Form 1 user data) |
| `01` | RAW_NOSYNC | 2340 | 12…2351 (header, subheader, data, EDC/ECC) — controller mode `0x20` |
| `02` | RAW | 2352 | 0…2351, also for AUDIO tracks |
| `03` | FORM2 | 2328 | 24…2351 (Mode 2 subheader excluded) — controller mode `0x10` |

Rules:

* An image with 2048-byte sectors (one MODE1 track) supports only DATA. Other
  formats on it are UNSUPPORTED (the image has no header bytes to return).
* DATA, RAW_NOSYNC and FORM2 on an AUDIO track are INVALID.
* A request may cross track boundaries; the device slices each sector
  according to the type of the track that owns it. Pregap and gap sectors
  are stored in the image as zero bytes and delivered as such.
* LBA at or beyond the lead-out: RANGE immediately when the first sector is
  outside; otherwise the readable prefix followed by footer EOF.
* The device does not verify or correct EDC/ECC; it returns stored bytes.

### Read-ahead (optional)

After completing a READ_SECTORS the device MAY keep filling its ring with the
following sectors of the same handle and format. A later READ_SECTORS whose
LBA equals the next sector may be served from those buffers. Any other
command, a different LBA/format/handle, or ABORT discards them. This is
invisible on the wire.

## 13 — CLOSE_DISC

Same framing and ownership rules as CLOSE_FILE (1.0 §02), with a disc handle.
Closing releases the image and ends all of its blob views; uncommitted replace blobs are discarded.

## ABORT

Unchanged. An interrupted READ_SECTORS needs no SEEK afterwards: the next
request carries its own LBA.

## Worked example

Read sector LBA 16 (the ISO primary volume descriptor) as DATA from handle 2:

1. Select; OUT `81 28 12 00 02 00 00 00 10 00 01 00 00`; parameter replies zero,
   final replies `F0 FF`.
2. POLL as in 1.0. Eight 256-byte blocks (sequence 0…7) deliver the 2048
   bytes; the final availability is `00` and no footer follows.

## 15 — GET_SUBQ

Serves subchannel Q overrides for discs protected by LibCrypt, which check
`CdlGetlocP` results at a few dozen sectors whose Q data differs from what
the track table implies. Subcommand `0x15` (`0x14` is READ_AT).

**Device side.** The table is the image's Q table
([ps1-mmce-image.md](ps1-mmce-image.md) §2.3): up to 256 entries sorted by
LBA, which the host tool fills from a Redump `.sbi` or `.lsd` file when it
packs the image. The device serves it from RAM.

**Request.** Body: disc handle, entry index `N:u16` (big-endian). Answered on
the SIO core from the mounted table, like GET_TOC (immediate, no POLL). The
reply is one 18-byte block:

| Reply offset | Field | Description |
|---:|---|---|
| 0 | Result | OK, RANGE (N at or beyond the count), BAD_HANDLE |
| 1–4 | LBA:u32 | Sector of entry N (big-endian; zero unless OK) |
| 5–14 | Q[10] | control/ADR, track, index, relative M S F, zero, absolute M S F (BCD) |
| 15 | flags | bit 0: entry came from an LSD file (CRC stored, not checked) |
| 16–17 | count:u16 | Entries in the table (0: no override); valid with OK and RANGE |

A client reads entry 0 to learn the count. A device without GET_SUBQ answers
the unsupported subcommand as in Discovery (`MMCE_FS_UNSUPPORTED`).

## 16 — OPEN_DISC_BLOB

Opens a file-handle *view* onto a tagged blob of the mounted image (the
patcher's module pack, the game ID, the raw sector data as `SECT`). The
request, access modes, handle range, results and limits are specified in
[ps1-mmce-image.md](ps1-mmce-image.md) §3.2. A device without it answers the
unsupported subcommand as in Discovery (`MMCE_FS_UNSUPPORTED`).

## 17 — GET_SUBQ_AT

**Request.** Body: disc handle, `LBA:u32` (big-endian). The device looks the
LBA up in the mounted Q table (sorted by LBA; an image whose table is not
strictly ascending does not mount) and answers in this selection. Unlike
every other command, it is also answered while an operation is staged
(between a BUSY and its POLL, e.g. a READ_AT read-ahead): it reads only the
table filled at mount and leaves the staged operation untouched. The reply
is one 9-byte block, then the terminator:

| Reply offset | Field | Description |
|---:|---|---|
| 0 | Result | OK, NOT_FOUND (no override for this LBA), BAD_HANDLE |
| 1–8 | GetlocP[8] | Q track, index, relative M S F, absolute M S F (BCD); zero unless OK |

The 8 bytes are the `CdlGetlocP` result layout, so a console client can
pass them on unchanged. A device without GET_SUBQ_AT answers the unsupported
subcommand as in Discovery (`MMCE_FS_UNSUPPORTED`).

Why on the device: the table is part of the image the device already mounts,
and every client (patcher, Suite, homebrew) gets the same data. A client that
only needs a few LBAs, such as a `CdlGetlocP` hook, asks per LBA instead of
copying the table into scarce console RAM.

## Implementation notes (non-normative)

* **sd2psx firmware**: OPEN_DISC/CLOSE_DISC are worker operations next to
  OPEN_FILE/CLOSE_FILE. READ_SECTORS reuses the READ operation and ring; only
  the block source changes from "fd + byte cursor" to "(handle, LBA, format)",
  where the byte position is `data_offset + LBA × sector_size` and the selected
  slice of each sector is copied into ring blocks. GET_TOC, GET_SUBQ and
  GET_SUBQ_AT are answered on the SIO core from the mounted tables.
* **Console client**: `mmce/mmce_fs.h` in this repository. A CD-library
  replacement maps `CdRead` to READ_SECTORS with DATA (or RAW_NOSYNC/FORM2 per
  `CdlSetmode`), `GetTN`/`GetTD`/`CdGetToc` to GET_TOC, and a `CdlGetlocP`
  hook to GET_SUBQ_AT (patcher_v2 asks only for LBAs between the first and last
  override, which it learns from GET_SUBQ entries 0 and count-1).
* **Emulator**: the custom PCSX-Redux MMCE device (`src/core/mmce.cc`) needs
  the same commands for testing; behaviour must match this document.
