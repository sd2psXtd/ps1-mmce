# PS1 MMCE FS — Disc Image Commands (experimental)

Status: **experimental, part of protocol 1.0.** The commands, frames and the
`.mmcd` format may change incompatibly in a 1.x release. Implemented by the
sd2psXtd firmware (PS1 MMCE FS) and this
repository's client API (`mmce_fs_open_disc`, `_get_toc`, `_read_sectors`,
`_close_disc`, `_get_subq`, `_get_subq_at`, `_open_disc_blob`, `_set_disc_overlay`,
`_change_disc` in `mmce/mmce_fs.h`). These are optional commands of protocol 1.0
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
| `10` | OPEN_DISC | Path of an `.mmcd` image or a playlist | Handle frame (disc handle) |
| `11` | GET_TOC | Disc handle, track | TOC frame (immediate, no POLL) |
| `12` | READ_SECTORS | Disc handle, LBA, count, format | Read stream (as READ_FILE) |
| `13` | CLOSE_DISC | Disc handle | Result |
| `15` | GET_SUBQ | Disc handle, entry index | 18-byte reply (immediate, no POLL) |
| `16` | OPEN_DISC_BLOB | Disc handle, tag, access | Handle frame (view; [ps1-mmce-image.md](ps1-mmce-image.md) §3.2) |
| `17` | GET_SUBQ_AT | Disc handle, LBA | 9-byte reply (immediate, no POLL, also while a read is staged) |
| `19` | SET_DISC_OVERLAY | Disc handle, tag, guard mask | Result |
| `1B` | CHANGE_DISC | Disc handle, number | Result |

`18` and `1A` are taken by an experiment of the sd2psXtd firmware (READ_SECTORS_BURST).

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

Body: one Path field (1.0 §Path) naming the `.mmcd` image or a playlist, then BUSY or an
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

### Playlists

For a game on several discs the path may name a playlist: a text file with the extension `.m3u`
(upper or lower case) that has one `.mmcd` image per line. OPEN_DISC mounts the first one, and
[CHANGE_DISC](#1b--change_disc) the others.

* A name is relative to the playlist's directory; one with a leading slash starts at the root. Both `/` and `\`
  separate directories.
* Empty lines and lines that begin with `#` do not count, spaces around a name do not belong to it. Lines end with LF, CR or both. A UTF-8
  byte order mark is allowed.
* A device supports at least 16 discs.

A playlist without images is INVALID. The other results are those of its first image. Devices that do not know
playlists answer UNSUPPORTED.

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
game ID, client data, the raw sector data as `SECT`). The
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
and every client gets the same data. A client that
only needs a few LBAs, such as a `CdlGetlocP` hook, asks per LBA instead of
copying the table into scarce console RAM.

## 19 — SET_DISC_OVERLAY

Serves chosen sectors of the mounted disc from a blob instead of the image's
sector data. A program that patches files of a disc stores only the sectors it
changed. Everything that reads the disc afterwards gets the patched files,
and does not need to know about them.

**Request.** Body: disc handle, tag (four bytes), `guard:u32` (big-endian), then
BUSY or an immediate rejection. POLL returns a result frame (as CLOSE_FILE). A tag of four zero
bytes ends the overlay. The blob must be committed; it must not be written while its
overlay is active.

| Result | Meaning |
|---|---|
| OK | The overlay is active and replaces an earlier one |
| BAD_HANDLE | Not a mounted disc handle |
| NOT_FOUND | No blob with this tag |
| INVALID | Magic, CRC, more than 256 runs, or a run that breaks a rule below |
| NO_HANDLES | No internal file slot available |

After any error no overlay is active. CLOSE_DISC and CLOSE_ALL end the overlay
with the mount; a card switch, which keeps the disc mounted, keeps it.

**Blob.** All fields are little-endian, as in the image format.

| Offset | Field | Description |
|---:|---|---|
| 0 | magic | `OVL1` |
| 4 | runs:u32 | R, at most 256 |
| 8 | data:u32 | offset of data sector 0 in the blob |
| 12 | crc:u32 | CRC-32 (IEEE) of bytes 0 to 16 + 8 R - 1, with this field zero |
| 16 | run[R] | 8 bytes each |

Each run:

| Offset | Field | Description |
|---:|---|---|
| 0 | first:u32 | bits 0–23: first LBA, bits 24–31: group, 0–31 |
| 4 | count:u16 | sectors, at least 1 |
| 6 | index:u16 | data sector of the first one, or `FFFF`: the image's own data |

Runs are ascending by LBA, do not overlap and end at or before the lead-out. Data sector N
is the 2048 bytes at `data + N × 2048` and lies inside the blob. The rest of the blob belongs to
the client.

**Reads.** The overlay applies to READ_SECTORS and to `SECT` views, including
views that were already open. A data sector replaces the user data of its sector: bytes
16–2063 on a MODE1 track, 24–2071 on a MODE2 track, everything in a
2048-byte image. Sync, header, subheader and EDC/ECC stay those of the image
and no longer match the data. Runs must not cover audio tracks (not checked).

**Guarded groups.** While bit G of `guard` is set, sectors of group G cannot be
read: READ_SECTORS ends there with ACCESS, a read of a `SECT` view ends with
EOF or IO_ERROR. Sectors before the guarded one are delivered. This keeps a program from loading a file that
only works after further preparation.

**Window.** While an overlay is active, LBA `0x80000 + x` is sector x without
the guard. In a `SECT` view the same holds for offset `0x80000 × sector_size +
y`. No disc has that many sectors. The size of the view does not change.

## 1B — CHANGE_DISC

Mounts another image of the playlist in place of the current one, as if somebody had put the next
disc into the drive. An image opened without a playlist is a list of one.

**Request.** Body: disc handle, number, then BUSY or an immediate rejection. POLL returns a
result frame (as CLOSE_FILE). `number` is the disc's place in the list, from `01`; `00` is
the disc after the current one, and after the last one the first.

| Result | Meaning |
|---|---|
| OK | The new disc is mounted |
| BAD_HANDLE | Not a disc handle |
| RANGE | The list has no such disc |
| ACCESS | A view that can write is open |
| Others | As OPEN_DISC and SET_DISC_OVERLAY for the new disc |

After any error the old disc is still mounted, with its views and its overlay. Only if it can no longer be read either (the
card is gone), nothing is mounted: reads answer BAD_HANDLE until a CHANGE_DISC succeeds.

* The **handle** stays valid. GET_TOC, GET_SUBQ and all reads now answer for the new disc.
* **Views** that can only read stay open and show the new image, from position 0: a `SECT` view
  its sectors, another view the blob with the same tag. If the new image has none, the view is
  empty (reads return EOF) until a disc that has one comes back.
* The **overlay** belongs to the disc. Each disc gets back the one that was set while it was
  mounted, also a disc that had none. CLOSE_DISC forgets them all. If the overlay's blob is no longer valid, the
  command fails and the old disc stays: a client never gets a disc without the overlay that it set.

A client that patches programs therefore visits every disc once at the start, sets the overlay there,
and goes back to the first one. Later a single command changes the disc.

## Implementation notes (non-normative)

* **sd2psXtd firmware**: OPEN_DISC/CLOSE_DISC/CHANGE_DISC are worker operations next to
  OPEN_FILE/CLOSE_FILE. READ_SECTORS reuses the READ operation and ring; only
  the block source changes from "fd + byte cursor" to "(handle, LBA, format)",
  where the byte position is `data_offset + LBA × sector_size` and the selected
  slice of each sector is copied into ring blocks. GET_TOC, GET_SUBQ and
  GET_SUBQ_AT are answered on the SIO core from the mounted tables.
* **Console client**: `mmce/mmce_fs.h` in this repository. A CD-library
  replacement maps `CdRead` to READ_SECTORS with DATA (or RAW_NOSYNC/FORM2 per
  `CdlSetmode`), `GetTN`/`GetTD`/`CdGetToc` to GET_TOC, and a `CdlGetlocP`
  hook to GET_SUBQ_AT. A client can learn the first and last overridden LBA
  from GET_SUBQ entries 0 and count-1 and ask only inside that range.
