# Changelog

All notable changes to ps1-mmce. Versions follow [Semantic Versioning](https://semver.org/):
the public interface is the headers in `src/` and the wire protocols in `doc/`.

## 1.1.0 (unreleased)

- The image tool unpacks BPE boot programs (The Legend of Dragoon) into `UEXE` and omits the embedded header from `PEXE`.

- Disc images (experimental): `mmce_fs_set_disc_overlay()` and command `19`
  SET_DISC_OVERLAY, which serves sectors of the mounted disc from a blob of the
  image.
- `mmce_fs_close_file()` waits longer (`MMCE_FS_CLOSE_POLL_LIMIT`): closing a written
  blob of a disc image makes the device compute the checksum of all of it, and with
  some 10 MB that took longer than the limit.
- Disc images (experimental): playlists (`.m3u`) for OPEN_DISC, and
  `mmce_fs_change_disc()` with command `1B` CHANGE_DISC, for games on several
  discs.
- Disc images: `mmce_disc.py pack` stores a list of all programs on the disc
  (blob `PEXE`), including those inside archive files. `mmce_disc.py programs`
  adds it to existing images. For programs that use the module, `pack()` takes
  the text of a CUE sheet and a function that is told the progress.
  A boot program that starts itself again is in the list twice.
- Disc images: `mmce_disc.py` reads CUE sheets in UTF-8 (with or without a byte
  order mark) as well as in the old Windows encoding.
- Disc images: programs that unpack themselves (Gran Turismo, Lunar) are run on
  a model of the CPU (`tools/psx_unpack.py`); the program inside is stored in
  the blob `UEXE`.
- Disc images: programs without a PS-X EXE header are listed in the blob `REXE`:
  plain files (`tools/psx_raw.py`), and what a boot program that is only a loader
  reads and starts. `tools/psx_boot.py` finds that by running the boot program on
  a model of the console; a program that comes packed goes to `UEXE`. A program that
  only waits in a loop is recognised and left at once. A part of the game that lies
  right behind the boot program and uses its CD library is not taken for a program
  of its own (Dexter's Laboratory, Test Drive Le Mans), and neither is a part that
  calls many functions of the boot program (Silent Hill).
- Disc images: programs that the boot program unpacks and starts with the BIOS call
  `Exec`, one after the other (SmackDown! 2, Spider, Jonah Lomu Rugby), are stored
  in the blob `EEXE`. The console model has a controller for that, on which
  buttons are pressed. The packed programs of Rayman 2, Rayman Rush, V.I.P. and
  Donald Duck: Quack Attack are unpacked without the model.
- The console model notices an interrupt that never ends (a callback that asks the
  drive again, NCAA March Madness 2000) and starts the program once more with other
  sector times.
- The console model runs more boot programs far enough to find what they start
  (Porsche Challenge, Time Commando, Asterix & Obelix Take on Caesar, The Mission):
  root counter 1 counts on over many pictures, the BIOS's memory blocks have their
  size in front and are used again, a picture read from the GPU is black, a branch
  may stand behind a branch, and a late sector does not replace one that the
  program has not fetched yet.
- Disc images: `mmce_disc.py pack` warns if the disc looks like one with LibCrypt
  and has no `.sbi` or `.lsd` file beside it.
- Fixed: `mmce_disc.py pack` refused CUE sheets that name a file with "..", as in
  `Gex 3... (USA).bin`.
- Fixed: a pipelined block (ACK LAST) did not wait for the ACK of its last byte.
  While the SD card was slow, the next field was read too early (0xFF) and the
  read failed.

## 1.0.0 (2026-12-10)

First stable release.

### Libraries

- **Util** (`util/time.h`, `util/calibration.h`): CPU/8 timer, bounded delays,
  rate calibration helpers.
- **SIO** (`sio/sio.h`, `sio/transport.h`): SIO0 register access and the
  borrowed bus interface `sio_bus_t` (select, xfer, deselect, wait, baud
  change, ticks, block receive with ACK EACH or pipelined ACK LAST).
  `sio_bus_default()` is the built-in SIO0 bus; tests and tracers pass
  their own.
- **Card** (`card/mc_card.h`, `card/mc_directory.h`): Sony memory card read,
  write and Get ID, reads at faster payload rates, directory frame helpers.
- **MMCE** (`mmce/mmce.h`):
  - control commands `0x20`–`0x27`: ping, Game ID transmission
    (with a `SYSTEM.CNF` helper), channel and card switching, card name,
    reset;
  - the `0x42` card stream read;
  - **MMCE FS 1.0** (`mmce/mmce_fs.h`, command `0x28`, magic `MFS1`): files and
    directories on the device's SD card with staged commands, 64-bit seek,
    READ_AT, fast ACK, per-slot payload rate and ACK policy, ABORT, and
    CLOSE_ALL (`mmce_fs_close_all()`) to release handles an earlier program
    left open;
  - the stateful layer `mcfs` (`mmce/mcfs.h`): chunking, path checks, stat,
    and read failover to slower settings that keeps the file position.
- **Disc images (experimental)** (`mmce/mmce_disc.h`): mount a single-file
  `.mmcd` image, TOC, subchannel Q, READ_SECTORS in four formats, tagged
  blob views. Part of protocol 1.0, but the interface may still change
  incompatibly.

### Specifications

- `doc/ps1-mmce-fs.md` (MMCE FS 1.0), `doc/ps1-mmce-control.md`,
  `doc/ps1-mmce-disc.md`, `doc/ps1-mmce-image.md` (`.mmcd`, magic `MMCEDISC`),
  wire-level examples in `doc/ps1-mmce-examples.md`.
- A path whose parent directory does not exist reports NOT_FOUND
  (OPEN_FILE with CREATE, CREATE_DIR, RENAME destination).
- GET_CARD_NAME (`0x26`): sd2psXtd answers with the active card image's base
  name.
- Open handles may survive card switches and console resets; the optional
  CLOSE_ALL (`0F`) releases them all. CLOSE_DISC, CLOSE_ALL or a power loss
  discards an uncommitted replace blob.

### Build

- Freestanding C11, no BIOS, allocator or third-party SDK. CMake package
  `ps1-mmce` (`find_package(ps1-mmce)`, targets `PSX::Util`, `PSX::SIO`,
  `PSX::Card`, `PSX::MMCE`), PS1 toolchain file, optional LTO, host tests
  with sanitizers (including `tests/mmce_disc_test.py` for the image tool),
  Dockerfile and GitHub Actions CI.

### Tools

- `tools/mmce_disc.py`: packs CUE/BIN sets into `.mmcd` images; `compact`
  rewrites an image without the space of replaced blobs (verified before it
  replaces the image).

### Behaviour worth knowing when upgrading from pre-release snapshots

- The SDK reads no configuration files; speed settings belong to the
  application (`mcfs_set_speed()`).
- Payload ACK modes are EACH and pipelined LAST only; the experimental
  no-ACK mode was removed.
- The disc commands moved to `mmce/mmce_disc.h`.
- `MCFS_NOT_READY` (-6) is returned before a successful `mcfs_init()`.
- `mmce_read_card()` no longer waits for an ACK after the final byte, so a
  stream can end at the last sector of the card.

### Device support

- Verified on sd2psXtd firmware with the hardware test gate
  (`ps1-mmce-hwtest`): Sony card commands, control and Game ID switching,
  MMCE FS 1.0 and the disc commands. MMCE FS 1.0 needs a firmware release
  that includes it.
