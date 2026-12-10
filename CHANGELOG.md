# Changelog

All notable changes to ps1-mmce. Versions follow [Semantic Versioning](https://semver.org/):
the public interface is the headers in `src/` and the wire protocols in `doc/`.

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
