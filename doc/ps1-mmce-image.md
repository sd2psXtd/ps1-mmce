# PS1 MMCE — Single-File Disc Image (`.mmcd`)

Status: **experimental** (1.0 ships it, but the format may still change
incompatibly; version 1 images are what this document describes). Implemented in:

* the host tool `tools/mmce_disc.py` (pack, unpack, verify, info, put, get, compact)
  with the test `tests/mmce_disc_test.py`;
* the client calls `mmce_fs_open_disc` and `mmce_fs_open_disc_blob` in
  `mmce/mmce_fs.h`;
* the sd2psXtd firmware (device side; host test
  `tests/ps1/mmce_image/run.sh`).

OPEN_DISC accepts only this image; a CUE sheet is UNSUPPORTED. The image is the
disc that [ps1-mmce-disc.md](ps1-mmce-disc.md) serves, and it adds one
subcommand (`16`, OPEN_DISC_BLOB).

## 1. Purpose

A CD on an SD card is usually a directory of files that the device has to
keep in step:

| File | Used for |
|---|---|
| `<name>.cue` | track map |
| one or more `<name> (Track n).bin` | sector data |
| `<name>.sbi` / `.lsd` (LibCrypt discs) | subchannel overrides |

Each of them costs a file handle, and the device needs a text parser and a
per-track file lookup. A client that wants to store data of its own next to
the disc needs yet more files and handles.

An `.mmcd` file holds all of it:

* **Fixed offsets.** Sector LBA *x* is at `data_offset + x × sector_size`.
  There is no file table, no per-track lookup and no text parser on the
  device.
* **Binary tables.** The TOC and the subchannel Q overrides are binary
  tables in the header.
* **Tagged blobs.** Extra data (the game ID, the title and anything a
  client wants to keep with the disc) are tagged blobs. A blob can be added or replaced without touching the
  sector data, and power loss cannot damage the image.
* **Uncompressed.** READ_SECTORS stays one seek and one read.
* **One handle.** A client holds one handle, the disc, and reaches the
  blobs and the raw sectors through *views*, which take no file handle.

## 2. File layout

All multi-byte fields are little-endian. The extension is `.mmcd`, but the
device recognises the format by its magic, not by the extension.

| Offset | Size | Content |
|---:|---:|---|
| `0x0000` | 512 | Fixed header (§2.1) |
| `0x0200` | 1,584 | Track table: 99 × 16 bytes (§2.2) |
| `0x0a00` | 4,096 | Subchannel Q table: 256 × 16 bytes (§2.3) |
| `0x1a00` | 1,536 | Reserved, zero |
| `0x2000` | 4,096 | Blob directory, copy A (§2.5) |
| `0x3000` | 4,096 | Blob directory, copy B |
| `data_offset` (`0x4000`) | `sector_count × sector_size` | Sector data, LBA 0 upwards (§2.4) |
| after the data, 4 KiB aligned | | Blobs, append-only (§2.5) |

`0x0000…0x1fff` is written once, when the image is created, and never
changes afterwards. Only the directory copies and the area after the
sector data are written later.

### 2.1 Fixed header

| Offset | Type | Field |
|---:|---|---|
| 0 | `char[8]` | magic `MMCEDISC` |
| 8 | u16 | version = 1 |
| 10 | u16 | required flags. None are defined in version 1; a reader refuses an image with any bit set. |
| 12 | u32 | `data_offset`: a 4 KiB multiple, at least `0x4000` (`0x4000` in version 1) |
| 16 | u32 | `sector_size`: 2352, or 2048 for an image with one MODE1 track |
| 20 | u32 | `sector_count`, which is the lead-out LBA |
| 24 | u8 | first track number (1) |
| 25 | u8 | last track number (1…99) |
| 26 | u16 | Q table entries in use (0…256) |
| 28 | u32 | optional flags (readers ignore unknown bits) |
| 32 | `u8[20]` | SHA-1 over the source files in CUE order, for verification (zero if unknown) |
| 52 | … | reserved, zero |
| 508 | u32 | CRC-32 (IEEE, as zlib) of `0x0000…0x1fff`, computed with this field set to zero |

### 2.2 Track table

Entry *n − 1* describes track *n*. Entries outside first…last are zero.

| Offset | Type | Field |
|---:|---|---|
| 0 | u8 | track number (binary) |
| 1 | u8 | type: `00` audio, `01` MODE1, `02` MODE2 (as GET_TOC reports it) |
| 2 | u8 | Q control nibble (CUE `FLAGS`; default `4` for data, `0` for audio) |
| 3 | u8 | reserved |
| 4 | u32 | INDEX 00 LBA (equal to INDEX 01 if the track has no pregap) |
| 8 | u32 | INDEX 01 LBA (what GET_TOC reports) |
| 12 | u32 | reserved |

A track owns the LBAs from its INDEX 00 up to the next track's INDEX 00.

**Mount checks:**
* track 1 starts at LBA 0;
* tracks are in order and do not overlap;
* INDEX 00 ≤ INDEX 01 < `sector_count`;
* a 2048-byte image has exactly one track, of type MODE1.

### 2.3 Subchannel Q table

These are exactly the entries GET_SUBQ and GET_SUBQ_AT serve, strictly
ascending by LBA (otherwise the image does not mount: GET_SUBQ_AT searches
the table), 16 bytes each:

| Offset | Type | Field |
|---:|---|---|
| 0 | u32 | LBA |
| 4 | `u8[10]` | Q: control/ADR, track, index, relative M S F, zero, absolute M S F (BCD, as on the disc) |
| 14 | u8 | flags: bit 0 set if the source stored a CRC (LSD) |
| 15 | u8 | reserved |

The host tool fills the table from a Redump `.sbi` or `.lsd` file beside the
CUE. All 102 Redump SBI files checked have 32 entries, so 256 entries leave
plenty of room.

### 2.4 Sector data

LBA 0 is MSF 00:02:00, as in ps1-mmce-disc.md. The 150 sectors before it
are not stored. Every sector from LBA 0 up to the lead-out is stored:

* Sectors that the CUE/BIN form did not back with a file (`PREGAP`, gaps
  between files) are stored as zero bytes, which is what READ_SECTORS
  delivered for them before.
* A 2352-byte image stores whole raw sectors. A 2048-byte image stores user
  data only, so READ_SECTORS allows only DATA on it.

### 2.5 Blob directory and blobs

A directory copy is a 16-byte header followed by its entries:

| Offset | Type | Field |
|---:|---|---|
| 0 | u32 | generation (the higher one wins) |
| 4 | u32 | entry count (0…255) |
| 8 | u32 | CRC-32 over bytes 0 … `16 + 16 × count − 1` of the copy, with this field set to zero |
| 12 | u32 | reserved |
| 16 + 16 *k* | `char[4]` | tag |
| 20 + 16 *k* | u32 | blob offset in the file (4 KiB multiple, at or after the end of the sector data) |
| 24 + 16 *k* | u32 | blob size in bytes |
| 28 + 16 *k* | u32 | CRC-32 of the blob |

Tags are unique within a copy. The bytes after the last entry are
undefined. Offsets and sizes are 32-bit, so the whole image must stay
below 4 GiB, far more than a CD needs.

**Reading:** use the copy whose CRC matches. If both match, use the one
with the higher generation. If neither matches, the image is INVALID.

**Writing** (add or replace a blob):

1. Append the blob at the end of the file, 4 KiB aligned. The gap before
   it is zero-filled.
2. Flush.
3. Write the *inactive* copy: all current entries, with the new entry
   replacing any entry with the same tag, and generation + 1.
4. Flush.

If power fails before step 4 completes, the old copy is still valid: the
image reads as before, apart from unused bytes at its end. A replaced
blob's space is reclaimed only by the host tool (`compact`, §4).

### 2.6 Tags

| Tag | Written by | Content |
|---|---|---|
| `GMID` | host tool | boot file name from SYSTEM.CNF, as the game ID (`SLUS_005.94`) |
| `NAME` | host tool | display title, UTF-8 (default: the CUE's stem) |
| `CUE ` | host tool | the original CUE text, for exact extraction |
| `SRCF` | host tool | source files in CUE order, for exact extraction and checks against Redump. Per file: name length u16, name (UTF-8), size u64, SHA-1[20] |
| `SBI ` / `LSD ` | host tool | the original subchannel file, for exact extraction |
| `PEXE` | host tool | every PS-X EXE program on the disc: count u32, then LBA u32 and bytes u32 (header included) of each, ascending by LBA |
| `UEXE` | host tool | what is inside those of them that unpack themselves, only if there are any: count u32, then for each LBA u32, offset in this blob u32, bytes u32, CRC-32 of these bytes u32; at the offsets (multiples of 2048) a complete PS-X EXE each |
| `EEXE` | host tool | programs that the boot program unpacks and starts with the BIOS call `Exec`, only if there are any: an overlay of the disc, see below |
| `REXE` | host tool | programs on the disc without a PS-X EXE header, only if there are any: count u32, then for each LBA u32, bytes u32, load address u32, entry u32 (0: not known); 2048 bytes, ascending by LBA |
| `SECT` | — | **virtual**, never stored: the sector data as a blob (§3.2) |

`PEXE` lists programs that start at a sector of a data track, whether a
directory names them or not: some games keep programs inside an archive file.
Bytes is 0 if the header states addresses no program can have. At most
255 programs are listed; a count of 255 means the list may not be complete.
Images made before this tag do not have it; `mmce_disc.py programs` adds it.
A boot program that starts itself again by its name (`LoadExec`: Wizardry,
Jade Cocoon) is in the list twice: a client then prepares it as a program that
others start, too.

`UEXE` is for clients that change programs before they run. Some games come as
a short program that unpacks the real one into memory and jumps to it (Gran
Turismo, Lunar); nothing on the disc shows what to change. The host tool runs
the short program on a model of the CPU (`tools/psx_unpack.py`) and keeps the
real one, with the memory it occupies and its entry in the header. The disc
itself stays as it is, and `LBA` is that of the packed program in `PEXE`.

For a BPE wrapper (The Legend of Dragoon), the host instead restores the embedded
512-byte header to a full sector and decodes each word-aligned byte-pair block.
The inner header at the next sector is not a second file in `PEXE`. Run
`mmce_disc.py programs GAME.mmcd` to refresh existing images.

On some discs the boot program is only a loader: it reads the real program from
an archive file, unpacks it perhaps, and jumps to it (Rollcage, NBA Live 96, ATV
Quad Power Racing). If the disc has no other PS-X EXE and the boot program has
at most 200 KiB, the host tool runs it with the sectors of the image on a model
of the console (`tools/psx_boot.py`: CPU, interrupts, BIOS calls, CD drive, DMA)
until a program with a CD library of its own has been entered. A program that is
in memory as it is on the disc goes to `REXE`, any other to `UEXE` with the `LBA`
of the boot program: what the client then starts in its place is the real
program, with everything the loader had put into memory, data right above its
stack included (V.I.P.). If the loader goes
on with another packed program, or none of a game's size (224 KiB) is entered,
nothing is listed: a client could change only a part of the game.

Some boot programs stay in memory instead. They unpack one program after the
other and start each with the BIOS call `Exec`: menu, match, menu (SmackDown! 2,
Jonah Lomu Rugby, Spider). These programs are on no sector as they are, and a
client can only change them in memory, at that call. `EEXE` has them, so that it
can prepare the changes beforehand.

Where the packing is known, the host tool unpacks everything on the disc at once
(`tools/psx_unpack.py`): the loader of several Ubi Soft games (Rayman 2, Rayman Rush, V.I.P.,
Donald Duck) keeps each program as LZO1X pieces of up to 32 KiB, each behind its
length and packed length (u32), ended by a length of 0: first the header of the
PS-X EXE, then its text. The tool looks for these if a program on the disc
contains the BIOS stub of `Exec`.

Otherwise it finds them in up to three ways:

* it runs the boot program on the model and lets each program return to it, and
  runs it again with a controller on which buttons are pressed;
* if a program came from a file of its own, every other file of that type that
  the boot program names is put in its place;
* if at least two came from one archive, everything in the archive that begins like
  them is a program too. It exchanges the entries in the loader's table of places,
  if it finds that in memory, or else the sectors that the drive delivers. Either
  way counts only if it also gives the programs that are already known.

A disc on which another PS-X EXE has a CD library as it lies there, or whose
boot program does not call `Exec`, gets no `EEXE` in these three ways. The list may be incomplete: a
program that starts only late in the game is not in it if none of these ways
leads there.

The blob is an overlay (`OVL1`, [SET_DISC_OVERLAY](ps1-mmce-disc.md)) with one
run in group 0, its data from offset 2048 on. While it is set, the programs can
be read at full speed as sectors of the disc. At offset 1024 is the list, up to 61 entries
of 16 bytes, ended by one with 0 bytes or by the first data sector:

| Offset | Field | Description |
|---:|---|---|
| 0 | reserved:u32 | 0 |
| 4 | lba:u32 | where the overlay shows it: a complete PS-X EXE |
| 8 | bytes:u32 | a multiple of 2048 |
| 12 | key:u32 | sum over the words of the header from offset `10` to `1F` and then of the text: `sum = rotate_left(sum, 5) + word`, from 0 |

The key is how a client recognises the program when `Exec` is called: `pc0`,
`gp0`, `t_addr` and `t_size` are the first four words of the structure it gets.

`REXE` lists programs that a client can change as they are read from the disc. It
has those that the model found and those plain files that are programs by their
contents (Diablo, Madden NFL 2005; `tools/psx_raw.py`): they hold the addresses
of the CD controller's registers, and only one load address makes the targets of
their calls the starts of their functions. The entry is the address at which the
program is entered: its start-up code, or the one function of it that the boot
program calls instead. It is 0 for a file in which it was not found, a part of a
program for example. Pieces inside of an archive are listed too, if they have a
CD library (Madden NFL 97): from the first to the last function that calls among
them lead to, in whole sectors, with the entry 0. At most 127 are listed.

Tags are four ASCII characters, padded with spaces. The tags above are defined
by this document. Clients store their own data under any other tag; tags
starting with `X` are never assigned here. A client should choose a tag unlikely
to collide with another client's.

## 3. Device behaviour

### 3.1 OPEN_DISC (`10`)

The path names an image. The device checks, in this order:

| Check | Result if it fails |
|---|---|
| the file exists | NOT_FOUND |
| magic `MMCEDISC` (a CUE or any other file fails here) | UNSUPPORTED |
| header CRC | INVALID |
| version 1, no unknown required flag | UNSUPPORTED |
| field ranges, track table (§2.2), file length ≥ `data_offset + sector_count × sector_size` | INVALID |
| a valid directory copy | INVALID |

The device opens the image read/write when it can, and read-only otherwise
(views that write then report ACCESS). It keeps the track table, the Q
table and the directory in RAM. GET_TOC, READ_SECTORS, GET_SUBQ and
CLOSE_DISC keep their wire format and rules; GET_SUBQ_AT (0x17) looks up one
LBA ([ps1-mmce-disc.md](ps1-mmce-disc.md)). One disc can be
mounted at a time.

### 3.2 OPEN_DISC_BLOB (`16`)

Opens a **view**, a file handle onto a byte range of the mounted image.

| Body offset | OUT | IN | Description |
|---:|---|---|---|
| 0 | Disc handle | `00` | |
| 1–4 | Tag | `00` | four bytes |
| 5 | Access | `00` | `00` read, `01` replace, `02` update |
| Next | `00*` | `F0` or result | BUSY, or an immediate handle-frame rejection (as OPEN_DISC) |

POLL returns a handle frame, as for OPEN_FILE.

**Handles.** View handles are `11`…`14`, outside the file-handle range
`01`…`max_handles`. A view has its own position and bounds. Views do
**not** count against `max_handles`; a device may back each one with an
internal descriptor on the image (the sd2psx firmware does: SdFat has 16
file slots). A disc can have up to 4 views open at once.

**Commands.** READ_FILE, READ_AT, WRITE_FILE and SEEK_FILE treat a view as
a file whose offset 0 is the start of the blob. SEEK_FILE from the end uses
the view's current size. CLOSE_FILE ends a view. The directory commands,
GET_TOC and the other disc commands reject a view with BAD_HANDLE.

**Access modes:**

| Access | Opens | Reads | Writes | CLOSE_FILE |
|---|---|---|---|---|
| read `00` | the stored blob | up to its size, then EOF | ACCESS | nothing to do |
| replace `01` | a new empty blob at the 4 KiB-aligned end of the file | what was written so far | anywhere, after any seek; the blob grows to the highest byte written | commits it: directory steps 2–4 (§2.5), with the blob's CRC |
| update `02` | the stored blob | as read | inside the blob only; its size never changes, and a write past the end fails | if anything was written, rewrites the directory with the blob's new CRC |

**Visibility and limits:**
* A replace blob is invisible to read views until CLOSE_FILE commits it.
* CLOSE_DISC, CLOSE_ALL or a power loss before the commit discards the
  replace blob. The image is unchanged apart from unused bytes at its end.
* One *writing* view (replace or update) per disc at a time: a second one
  gets ACCESS. On FAT/exFAT each open file object writes its own idea of
  the file size back when it is flushed, so two writers could truncate each
  other's data.
* Update is for data whose loss is harmless, such as a client's scratch area
  inside one of its own blobs. Until CLOSE_FILE, the stored CRC no longer matches,
  and `verify` reports the blob as modified.

**`SECT`** is the sector data itself: offset 0 is LBA 0, with `sector_size`
bytes per sector and size `sector_count × sector_size`. It is read only:
replace or update gets ACCESS. A client that streams raw sectors at byte
offsets can use it instead of opening the data track's BIN as a separate file.

**Results:**

| Result | Meaning |
|---|---|
| OK | handle valid |
| BAD_HANDLE | not a mounted disc handle |
| INVALID | access above `02` |
| NOT_FOUND | tag not in the directory (read, update) |
| ACCESS | writing to `SECT`, image opened read-only, or another writing view is open |
| NO_HANDLES | the disc already has 4 views |
| NO_SPACE | replace: the image already reaches 4 GiB |

CLOSE_FILE of a replace view reports NO_SPACE if the directory is full
(255 entries) and IO_ERROR if the write or flush fails; the blob is then
not committed. CLOSE_DISC ends all views of the disc. ABORT ends a view only if it was
never delivered, as for an OPEN_FILE handle.

### 3.3 Discovery

A device without the image format answers OPEN_DISC on an image with
INVALID or UNSUPPORTED. A device without OPEN_DISC_BLOB answers `16` as an
unknown subcommand, which the library reports as `MMCE_FS_UNSUPPORTED`. A
client that needs images should treat both cases as "firmware too old"; there
is no file-mode fallback.

## 4. Creating and using images

* **Host tool.** `tools/mmce_disc.py pack GAME.cue -o GAME.mmcd` reads the
  CUE, its BIN files and a `.sbi`/`.lsd` beside it, and writes the image
  with the `GMID`, `NAME`, `CUE `, `SRCF`, `PEXE` (and `UEXE`, `EEXE`, `REXE`, `SBI `/`LSD `) blobs. It
  runs at host disk speed (a 9-track disc: pack 2.6 s, unpack 6 s); a program
  that has to be run on the model takes up to a minute more, one that starts others with `Exec` up to five.
  * Supported CUE subset: `FILE "<name>" BINARY` (relative to the CUE's
    directory, one or more), `TRACK nn MODE1/2048`, `MODE1/2352`,
    `MODE2/2352` or `AUDIO`, `INDEX 00`, `INDEX 01` (other indices
    ignored), `PREGAP`, `FLAGS`, and the ignored `REM`, `CATALOG`, `TITLE`,
    `PERFORMER`, `SONGWRITER`, `ISRC`, `CDTEXTFILE`. Anything else (`WAVE`/`MP3` files,
    `MODE2/2336`, `CDG`, `POSTGAP`) is refused. A file must hold one sector
    size, and its size must be a multiple of it. `PREGAP` sectors are inserted
    before the track's INDEX 01 and stored as zero bytes.
  * `unpack` rebuilds the original CUE/BIN set byte for byte, checked
    against `SRCF`.
  * `verify` checks the header, both directory copies, every blob CRC and
    the source SHA-1s.
  * `compact` rewrites the image with only the live blobs, packed in order
    after the sector data, and drops the space of replaced ones. Header,
    tables and sector data are copied unchanged; the directory gets the next
    generation. It verifies the image first (a damaged blob stops it), writes
    a temporary file beside the target and replaces the image only after the
    copy verifies, so it needs room for one more copy of the image. `-o OUT`
    leaves the original alone.
  * `put` and `get` add or extract one blob, for example
    `put GAME.mmcd XAPP data.bin`.
  * `programs` finds the programs on the disc again and stores the list
    (`PEXE`), the unpacked ones (`UEXE`, `EEXE`) and those without a header (`REXE`)
    if they changed, for images made by an older version of the tool.
* **Console clients.** Open the image with OPEN_DISC, read sectors with
  READ_SECTORS or the `SECT` view, and keep client data in blobs through
  replace or update views (§3.2).
* **On the device (later, optional).** A firmware menu action could convert a
  CUE/BIN directory. The card wrote only about 0.75 MB/s over USB mass
  storage in our measurements. At a similar firmware rate, that is about 15 minutes
  per CD, plus free space for a second copy. So conversion must only start
  when the user asks, and it must show progress.

## 5. Not covered

* **Compression.** CHD is the compressed single-file format. Decompressing
  zlib, LZMA or FLAC hunks while streaming is a much larger firmware task;
  neither the RP2040 nor the RP2350 has a hardware inflater.
* **Multi-disc sets.** One image per disc. A playlist (`.m3u`) names the
  images of a set, see [ps1-mmce-disc.md](ps1-mmce-disc.md).
* **CD-DA playback.** Audio tracks are stored as raw sectors and are
  readable as RAW. Nothing on the MMCE path plays them.

## 6. Open questions for review

1. **2048-byte images.** Keep them, or always store 2352-byte sectors?
   ISO-only sources would then need synthesized sector headers.
2. **Pack inside the image.** Every first launch then writes into the large
   image file. Append + A/B directory keeps the sector data safe, and
   `compact` reclaims space later. The alternative is a second small file,
   at the cost of one handle.
3. **Audio conversion while packing.** Two possible features, both left
   out of version 1:
   * *Dropping audio sectors* to save space (often 50–80 % of a disc). This
     breaks the fixed-offset rule, so it needs a per-track data offset and
     a required flag, which old readers refuse.
   * *Converting audio to SPU ADPCM* for a future console-side playback
     path, stored as a blob (`XAUD`, one per track). It is additive, but
     only useful once something plays it.
4. **View ids.** `11`…`14` keep views apart from file handles, so a device
   with more file handles can still tell them apart. Should the range be
   advertised in GET_CAPABILITIES instead of fixed?
5. **Writer concurrency.** One writing view per disc keeps the end of the
   file and the directory entry's size consistent. Is that enough for
   other clients?
