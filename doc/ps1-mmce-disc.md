# PS1 MMCE FS — Disc Image Extension

Status: **implemented** — sd2psx firmware (PS1 MMCE FS), the PCSX-Redux MMCE
device model, and this repository's client API (`mmce_fs_open_disc`,
`mmce_fs_get_toc`, `mmce_fs_read_sectors`, `mmce_fs_close_disc` in
`mmce/mmce_fs.h`). Extends protocol 1.0 ([ps1-mmce-fs.md](ps1-mmce-fs.md))
without changing any 1.0 command or frame.

## Purpose

Give the console sector-addressed access to a CD image described by a CUE
sheet, with the device performing all CUE/FILE/TRACK/INDEX mapping. A resident
CD-library replacement can then issue "N sectors at disc LBA X in format F"
instead of computing byte offsets into one BIN file.

This removes, on the console:

* CUE parsing and the single-FILE restriction (multi-track discs with audio
  tracks become usable for their data track),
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
| `10` | OPEN_DISC | Path of a `.cue` | Handle frame (disc handle) |
| `11` | GET_TOC | Disc handle, track | TOC frame (immediate, no POLL) |
| `12` | READ_SECTORS | Disc handle, LBA, count, format | Read stream (as READ_FILE) |
| `13` | CLOSE_DISC | Disc handle | Result |

Disc handles are a third handle type: they are not file or directory handles
and are rejected by every 1.0 command (BAD_HANDLE). They count against the
advertised handle capacity. Files referenced by the CUE do **not** consume
public handles: the device keeps file descriptors open only for the **two most
recently read tracks** and opens others on demand (closing the least recently
used). An on-demand open failure reports IO_ERROR through the read footer.

### Addressing

`LBA` is an unsigned 32-bit disc address where `0` is MSF 00:02:00, i.e. the
same value libcd's `CdPosToInt` returns. The INDEX 01 of track 1 is LBA 0.
Track pregaps (INDEX 00) have the LBAs that precede their INDEX 01.

## 10 — OPEN_DISC

Body: one Path field (1.0 §Path) naming the CUE, then BUSY or an immediate
handle-frame rejection, exactly as OPEN_DIR. POLL returns a handle frame.

The device parses the CUE and checks that every referenced file exists and has
a size that is a multiple of its tracks' sector size before reporting OK. It
does not keep those files open (see Disc handles above).

| Result | Meaning |
|---|---|
| OK | Disc mounted; handle valid |
| NOT_FOUND | CUE or a referenced FILE missing |
| UNSUPPORTED | A directive or mode outside the supported set below |
| INVALID | Malformed CUE: tracks out of order, missing INDEX 01, size not a multiple of the sector size, overlapping tracks |
| NO_HANDLES | No handle or internal file slot available |

Supported CUE subset:

* `FILE "<name>" BINARY` (relative to the CUE's directory, one or more),
* `TRACK nn MODE1/2048`, `MODE1/2352`, `MODE2/2352`, `AUDIO`,
* `INDEX 00`, `INDEX 01` (other indices ignored), `PREGAP`,
* `REM`, `CATALOG`, `TITLE`, `PERFORMER`, `SONGWRITER`, `FLAGS`, `ISRC`:
  ignored.

Anything else (e.g. `WAVE`/`MP3` files, `MODE2/2336`, `CDG`, `POSTGAP`) is
UNSUPPORTED. `PREGAP` sectors are not backed by a file; see READ_SECTORS.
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

* A `MODE1/2048` track supports only DATA. Other formats on it are
  UNSUPPORTED (the image has no header bytes to return).
* DATA, RAW_NOSYNC and FORM2 on an AUDIO track are INVALID.
* A request may cross track and FILE boundaries; the device maps each sector
  individually. Sectors from `PREGAP` directives (not in any file)
  are delivered as zero bytes.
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
Closing releases any internally cached file descriptors.

## ABORT

Unchanged. An interrupted READ_SECTORS needs no SEEK afterwards: the next
request carries its own LBA.

## Worked example

Read sector LBA 16 (the ISO primary volume descriptor) as DATA from handle 2:

1. Select; OUT `81 28 12 00 02 00 00 00 10 00 01 00 00`; parameter replies zero,
   final replies `F0 FF`.
2. POLL as in 1.0. Eight 256-byte blocks (sequence 0…7) deliver the 2048
   bytes; the final availability is `00` and no footer follows.

## Implementation notes (non-normative)

* **sd2psx firmware**: OPEN_DISC/CLOSE_DISC are new worker operations next to
  OPEN_FILE/CLOSE_FILE. READ_SECTORS reuses the READ operation and ring; only
  the block source changes from "fd + byte cursor" to "(handle, LBA, format)
  through the CUE map", reading 2352- or 2048-byte sectors and copying the
  selected slice into ring blocks. GET_TOC is answered on the SIO core from
  the mounted map.
* **Console client**: `mmce/mmce_fs.h` in this repository. A CD-library
  replacement maps `CdRead` to READ_SECTORS with DATA (or RAW_NOSYNC/FORM2 per
  `CdlSetmode`), and `GetTN`/`GetTD`/`CdGetToc` to GET_TOC.
* **Emulator**: the custom PCSX-Redux MMCE device (`src/core/mmce.cc`) needs
  the same four commands for testing; behaviour must match this document.
