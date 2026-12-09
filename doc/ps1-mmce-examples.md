
## Examples

These examples show complete wire exchanges for the three most common
operations: listing a directory, reading a file, and deleting a file. They use
the notation from [Notation](#notation): every line lists the bytes of **one
selection**, with **OUT** (console) above **IN** (device). `XX` is an
unspecified reply; `00*` is a console dummy byte; `…` abbreviates payload bytes.
Between selections the console deselects, waits, and selects again.

The scenario is an SD card containing:

```text
GAMES/            directory
GAMES/A.BIN       regular file, 4660 bytes (0x1234)
GAMES/SAVES/      directory
```

Handle values (`01`, `02`) are opaque; a device may assign any value except `FF`.
Every example assumes `GET_CAPABILITIES` has already been checked (magic `MFS1`,
version `0100`, block shift 8) and that no other staged operation is outstanding.

### Staged-command skeleton

Every command below follows the same two-phase pattern; only the parameters and
the decoding of the `POLL` reply differ.

1. **Request selection.** Send the common header (`81 28 <sub> 00`), the
   parameters, then clock one reply that must be `F0` (accepted) and one
   terminator `FF`. Deselect.
2. **Poll selection(s).** Wait, then send `81 28 0D 00 00` and read the first
   stage byte at wire offset 5.
   * `F0` is BUSY: clock the terminator `FF`, deselect, wait, and poll again
     (bounded retries, see [SIO and ACK](#sio-and-ack)).
   * Anything else begins the command's completion frame, decoded according to
     the **command that is outstanding**, not from the byte alone.

Request selection (all reply bytes shown; header replies are `XX XX 5A 00`):

```text
OUT: 81 28 <sub> 00 <params…>  00  00
IN : XX XX 5A  00 <00 per param byte>  F0  FF
```

Poll selection that finds the device still busy:

```text
OUT: 81 28 0D 00  00  00
IN : XX XX 5A 00  00  F0  FF        ; 00 = reserved reply, F0 = BUSY, FF = terminator
```

### Example 1: Read a directory

Steps: `OPEN_DIR` → `READ_DIR` (repeat) → `CLOSE_DIR`.

**1. OPEN_DIR `"GAMES"`.** The path field is `N:u16 = 6` (five characters plus NUL)
followed by the UTF-8 bytes.

```text
OUT: 81 28 0A 00  00 06  47 41 4D 45 53 00  00  00
IN : XX XX 5A 00  00 00  00 00 00 00 00 00  F0  FF
     header       len    "GAMES\0"           ack term
```

Deselect, then poll. A completed `OPEN_DIR` returns a **handle frame**
(result, handle, terminator):

```text
OUT: 81 28 0D 00  00  00  00  00
IN : XX XX 5A 00  00  00  01  FF
                  rsv res hnd term     ; OK, directory handle = 01
```

An empty path (`N=0`: `00 00`) opens the SD root instead. If the directory does
not exist, the handle frame is `06 FF FF` (NOT_FOUND, invalid handle, terminator).

**2. READ_DIR, entry 1.** The only parameter is the directory handle.

```text
OUT: 81 28 0B 00  01  00  00
IN : XX XX 5A 00  00  F0  FF
```

Poll. A returned entry has result `00`, a type byte (`00` file, `01` directory),
a `u64` size, `N:u16` (name length **including NUL**), the UTF-8 basename, and
the trailer `F0 FF`:

```text
OUT: 81 28 0D 00  00  00  00  00 00 00 00 00 00 00  00 00  00 00 00 00 00 00  00  00
IN : XX XX 5A 00  00  00  00  00 00 00 00 00 00 12 34  00 06  41 2E 42 49 4E 00  F0  FF
                  rsv res typ size = 0x0000000000001234 N=6   "A.BIN\0"          done term
```

**3. READ_DIR, entry 2.** Send a **new** `READ_DIR` for every entry. The `F0`
trailer is not a request to poll again. Directories report size zero:

```text
IN (poll): XX XX 5A 00  00  00  01  00 00 00 00 00 00 00 00  00 06  53 41 56 45 53 00  F0  FF
                        rsv res dir size = 0                  N=6    "SAVES\0"
```

**4. READ_DIR, end of directory.** The poll reply is a result-only frame carrying
EOF. EOF is sticky for this iteration; it is not an error and not a retry signal.

```text
IN (poll): XX XX 5A 00  00  01  FF
                        rsv EOF term
```

Dot entries (`.`/`..`) are never returned, and entry order is
filesystem-defined. Any result other than `00` or `01` (for example `09`
IO_ERROR) is a real failure, not end of directory.

**5. CLOSE_DIR.** Always close the handle, including after errors.

```text
OUT: 81 28 0C 00  01  00  00
IN : XX XX 5A 00  00  F0  FF

OUT: 81 28 0D 00  00  00  00           ; poll: result-only frame
IN : XX XX 5A 00  00  00  FF           ; OK
```

### Example 2: Read a file

Steps: `OPEN_FILE` → `READ_FILE` + `POLL` → (`READ_FILE` again if more data is
needed) → `CLOSE_FILE`. This example reads the first 256 bytes of `GAMES/A.BIN`.

**1. OPEN_FILE `"GAMES/A.BIN"`, read only.** The flags byte comes first, then
the path (`N = 12`).

```text
OUT: 81 28 01 00  00     00 0C  47 41 4D 45 53 2F 41 2E 42 49 4E 00  00  00
IN : XX XX 5A 00  00     00 00  00 00 00 00 00 00 00 00 00 00 00 00  F0  FF
                  flags  len    "GAMES/A.BIN\0"                      ack term
```

Poll for the handle frame:

```text
OUT: 81 28 0D 00  00  00  00  00
IN : XX XX 5A 00  00  00  02  FF         ; OK, file handle = 02
```

Rejection results in the handle frame are `06 FF FF` (NOT_FOUND), `05 FF FF`
(ACCESS) or `03 FF FF` (INVALID, e.g. the path names a directory).

**2. READ_FILE, 256 bytes.** Parameters are the handle, block count `B:u16` and
final-block length `L:u16`. For exactly 256 bytes `(B,L) = (1,256)`. The
general rule is `B = ceil(n / 256)` and `L = n - (B-1)*256`, so 257 bytes is
`(2,1)` and 0 bytes is `(0,0)`.

```text
OUT: 81 28 03 00  02  00 01  01 00  00  00
IN : XX XX 5A 00  00  00 00  00 00  F0  FF
                  hnd B=1    L=256  ack term
```

**3. POLL for the data block.** When the block is ready the reply is the
`01` BLOCK_READY marker, a sequence number, the block length, exactly *length*
payload bytes, and the availability byte. All of these are clocked in one
selection:

```text
OUT: 81 28 0D 00  00  00 ………………………………………… 00  00
IN : XX XX 5A 00  00  01  00 00  01 00  d0 d1 … d255  00  FF
                  rsv BLK seq=0  len=256 payload(256)  avail=00 term
```

Availability `00` means "stop this selection". Because all 256 requested bytes
were delivered, the terminator completes the read; **no completion footer
follows**. If the device is not ready yet, the first byte after the reserved
reply is `F0` (BUSY); poll again.

**Longer reads.** A request of `B` blocks may deliver several blocks in one
selection when availability is `01`: the next `01 <seq> <len> <payload>` begins
immediately (see the [257-byte worked exchange](#worked-read-exchange)). If a
selection ends with availability `00` before the full count has arrived, poll
again for the remaining blocks. The maximum single request is
`max_read_blocks * 256` bytes (1 MiB); larger files are read with multiple
`READ_FILE` requests, each starting from the current file position.

**Short read / EOF.** If fewer bytes remain than requested, the device delivers
the real prefix with availability `00`, and a subsequent POLL returns the
completion footer. Reading 256 bytes when only 100 remain:

```text
IN (poll 1): XX XX 5A 00  00  01  00 00  00 64  d0 … d99  00  FF   ; block, len=100
IN (poll 2): XX XX 5A 00  00  02  01  00 00 00 64  FF              ; COMPLETE, EOF, count=100
```

Use only the 100 delivered bytes; never pad to the requested length. A read
starting exactly at end of file returns the footer alone: `02 01 00 00 00 00 FF`.

**4. CLOSE_FILE.**

```text
OUT: 81 28 02 00  02  00  00
IN : XX XX 5A 00  00  F0  FF

OUT: 81 28 0D 00  00  00  00
IN : XX XX 5A 00  00  00  FF           ; OK
```

To read from somewhere other than the start, issue `SEEK_FILE` between open
and read (see [05 — SEEK_FILE](#05--seek_file)). After an interrupted read,
use `ABORT`, `SEEK_FILE` to a known offset, and a fresh `READ_FILE`; never
resume by clocking more bytes.

### Example 3: Delete a file

`REMOVE_FILE` is a single staged command: one request, then `POLL` for a
result-only frame. Delete `GAMES/A.BIN` (path length 12 including NUL):

```text
OUT: 81 28 06 00  00 0C  47 41 4D 45 53 2F 41 2E 42 49 4E 00  00  00
IN : XX XX 5A 00  00 00  00 00 00 00 00 00 00 00 00 00 00 00  F0  FF
```

Deselect, wait, and poll. A completed delete returns a result-only frame:

```text
OUT: 81 28 0D 00  00  00  00
IN : XX XX 5A 00  00  00  FF           ; OK: file removed
```

Result codes the host should handle:

| Result | Frame | Meaning for REMOVE_FILE |
|---|---|---|
| `00` | `00 FF` | File deleted |
| `06` | `06 FF` | NOT_FOUND: no such path |
| `03` | `03 FF` | INVALID: bad path, or the path names a directory (use `REMOVE_DIR`) |
| `05` | `05 FF` | ACCESS: the file is currently open or protected; `CLOSE_FILE` it first |
| `09` | `09 FF` | IO_ERROR: storage failure; state of the file is unknown |
| `FF` | `FF FF` | INTERNAL: device could not accept the stage; see below |

Rules specific to deletion:

* Close any handle for the file before removing it; an open object is protected.
* Do **not** automatically repeat a delete after an interrupted selection. The
  storage side effect may already have happened, and a second attempt would then
  report NOT_FOUND. Run `ABORT`, then verify with `OPEN_DIR`/`READ_DIR` or
  `OPEN_FILE` if the outcome matters.
* `INTERNAL` from an *early rejection* (`FF FF` at wire byte 4 instead of the
  first path reply) means no request was accepted; stop sending the path, clock
  the remaining `FF`, deselect, and retry later.
* To delete a directory, use `REMOVE_DIR` (`08`), which requires it to be empty
  (`0D` NOT_EMPTY otherwise). There is no recursive delete.

### Host-side decoding summary

| Command outstanding | POLL completion frame (after the reserved `00`) |
|---|---|
| `OPEN_FILE`, `OPEN_DIR` | `result handle FF` (handle is `FF` on failure) |
| `CLOSE_FILE`, `CLOSE_DIR`, `REMOVE_FILE`, `CREATE_DIR`, `REMOVE_DIR`, `RENAME` | `result FF` |
| `READ_DIR` | `00 type size[8] N name[N] F0 FF`, or `result FF` (EOF = `01`) |
| `READ_FILE` | one or more `01 seq len payload avail …`, then `FF`; or footer `02 result count[4] FF` |
| `SEEK_FILE` | `result position[8] FF` |
