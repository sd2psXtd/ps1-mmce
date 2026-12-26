# ps1-mmce

**The reference client library and protocol specification for MMCE devices on the original PlayStation.**

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![C11, freestanding](https://img.shields.io/badge/C11-freestanding-informational)
![Target: PlayStation (MIPS-I)](https://img.shields.io/badge/target-PlayStation%20(MIPS--I)-lightgrey)
![Protocol: MFS1 1.0](https://img.shields.io/badge/protocol-MFS1%201.0-success)
![Disc images: experimental](https://img.shields.io/badge/disc%20images-experimental-orange)

MMCE (Multipurpose Memory Card Emulator) devices such as the
[sd2psXtd](https://github.com/sd2psXtd/firmware) sit in a memory card slot and
expose their SD card to the console. This repository is the sd2psXtd project's
reference implementation of the PS1 side: freestanding C libraries that
homebrew, loaders and tools can link directly, and the byte-level
specification that devices and clients implement.

No BIOS card driver, allocator, GPU code or third-party PS1 SDK is required.

## Features

- **Files and directories on the SD card**: open, read, write, seek (64-bit),
  rename, remove and list, through the staged **MMCE FS** protocol (command `0x28`,
  magic `MFS1`). Long storage operations never stall the bus: the device answers
  BUSY and the client polls.
- **CD images (experimental)**: mount a single-file `.mmcd` image and read sectors by
  disc LBA in all CD formats (2048 / 2340 / 2352 / 2328 bytes), with table of
  contents and subchannel Q lookup. Part of protocol 1.0, but the sector interface
  may still change in an incompatible way.
- **Positionless reads (READ_AT)**: one transaction instead of seek + read, served
  from the device's read-ahead ring.
- **Speed**: per-slot payload rate (up to reload `0x12`), pipelined payload
  reception and the device's fast ACK mode, plus calibration helpers.
- **Robustness**: bounded waits everywhere, explicit recovery (ABORT), position-
  preserving read failover in the stateful layer, and feature probing that never
  leaves a stage behind on older firmware.
- **Game ID transmission**: tell the device which game is running so it can
  switch to that game's memory card ([PS1 Game ID transmission](https://gitlab.com/chriz2600/ps1-game-id-transmission)),
  including a `SYSTEM.CNF` helper; plus ping, channel/card switching and reset.
- **Classic memory cards**: Sony sector read/write/ID and directory helpers.

## Quick start

```c
#include "mmce/mmce.h"
#include "sio/sio.h"
#include "util/time.h"

util_time_init();                       /* timer 2 at CPU/8 */
sio_init();
const sio_bus_t *bus = sio_bus_default();

mcfs_t fs;
mcfs_file_t file;
uint32_t received;
if (!mcfs_init(&fs, bus, 0) &&          /* slot 0 = memory card port 1 */
    !mcfs_open(&fs, "GAMES/DATA.BIN", MMCE_FS_OPEN_READ, &file)) {
    mcfs_read(&fs, &file, buffer, size, &received);
    mcfs_close(&fs, &file);
}
```

Reading a CD image by sector (experimental):

```c
uint8_t disc, result;
mmce_fs_toc_t toc;
mmce_fs_open_disc(bus, 0, "PS1-Games/Game.mmcd", &disc, &result);
mmce_fs_get_toc(bus, 0, disc, 0, &toc, &result);         /* first/last track, lead-out */
mmce_fs_read_sectors(bus, 0, disc, 16, 1, MMCE_FS_SECTOR_DATA, sector, &received, &result);
mmce_fs_close_disc(bus, 0, disc, &result);
```

Announcing the running game (the device may switch to its memory card):

```c
char id[MMCE_GAME_ID_MAX + 1];
if (!mmce_game_id_from_cnf(system_cnf_text, id, sizeof id))   /* "cdrom:\SLUS_000.03;1" */
    mmce_set_game_id(bus, 0, id);
```

Complete, compiled versions of these examples, including READ_AT with a
fallback for older firmware and the fast transfer settings, are in
[`examples/quickstart/quickstart.c`](examples/quickstart/quickstart.c).

## Libraries

| CMake target | Public headers | Purpose |
|---|---|---|
| `PSX::Util` | `util/time.h`, `util/calibration.h` | Timer-2 time base, delays, rate calibration search |
| `PSX::SIO` | `sio/sio.h`, `sio/transport.h` | SIO0 registers and rates, byte/block I/O, the default bus |
| `PSX::Card` | `card/card.h` | Sony memory card sectors, IDs and directory chains |
| `PSX::MMCE` | `mmce/mmce.h` (includes `mmce_fs.h`, `mcfs.h`); `mmce/mmce_disc.h` (experimental) | MMCE controls, MMCE FS commands, stateful filesystem, disc images |

Two API levels are available for MMCE storage:

- **`mcfs_*`** (stateful, `mcfs.h`): validates the device's capabilities, splits
  requests to the device limits and checks paths. `mcfs_set_speed()` selects a
  faster payload rate; failed reads then fall back to slower settings
  automatically. Use this unless you need precise control.
- **`mmce_fs_*`** (per command, `mmce_fs.h`): one function per protocol command,
  including READ_AT. Returns 0 when the exchange itself succeeded and reports the
  device's result separately, so callers decide how to react. The experimental
  disc image commands are declared separately in `mmce_disc.h`.

Where a speed comes from (a calibration run, a settings file) is up to the
application; the library does not read configuration files.

All calls are synchronous and allocation-free. Headers document every contract
(Doxygen: `doxygen Doxyfile`).

## Protocol documentation

| Document | Content |
|---|---|
| [MMCE FS protocol](doc/ps1-mmce-fs.md) | Byte-level specification of protocol 1.0 (`0x0100`): framing, ACK rules, every command, recovery; including READ_AT and the fast ACK request |
| [Disc image commands](doc/ps1-mmce-disc.md) (experimental) | OPEN_DISC, GET_TOC, READ_SECTORS, CLOSE_DISC, GET_SUBQ, OPEN_DISC_BLOB: addressing, sector formats |
| [Disc image format](doc/ps1-mmce-image.md) (experimental) | The single-file `.mmcd` image and the `tools/mmce_disc.py` packer |
| [Control commands](doc/ps1-mmce-control.md) | Ping, game ID transmission, channel/card switching, card name, reset (commands `0x20`–`0x27`) |
| [Implementation guide](doc/impl.md) | Source map, transfer engine, error semantics, firmware integration, test strategy |

The specification is normative for both sides. The device reference implementation
is the sd2psXtd firmware (`src/ps1/mmce/`).

## Device compatibility

The core command set (`0x00`–`0x0E`) works with every MMCE FS device. READ_AT and
the disc commands are optional and probed by use: a device without one rejects it at the header, and the library returns
`MMCE_FS_UNSUPPORTED` without side effects, so you can fall back (for example
READ_AT → SEEK_FILE + READ_FILE). The fast ACK request needs no probing; firmware
without it ignores the request.

| Feature | Commands | Library API |
|---|---|---|
| Control and game ID | `0x20`–`0x27` | `mmce_control_command`, `mmce_set_game_id`, `mmce_get_card_name` |
| MMCE FS 1.0 core | `0x00`–`0x0E` | `mmce_fs_*`, `mcfs_*` |
| READ_AT (optional) | `0x14` | `mmce_fs_read_at` |
| Disc images (**experimental**, optional) | `0x10`–`0x13`, `0x15`–`0x17`, `0x19`, `0x1B` | `mmce_fs_open_disc`, `_get_toc`, `_read_sectors`, `_close_disc`, `_get_subq`, `_get_subq_at`, `_open_disc_blob`, `_set_disc_overlay`, `_change_disc` |
| Fast ACK | reserved header byte `0xA5` | `mmce_fs_set_fast_ack` |

## Integrating the library

**CMake, from a source checkout:**

```cmake
add_subdirectory(path/to/ps1-mmce)
target_link_libraries(my_app PRIVATE PSX::MMCE)
```

**CMake, installed package:**

```sh
cmake -S . -B build/install -DPS1_MMCE_BUILD_TESTS=OFF
cmake --build build/install
cmake --install build/install --prefix /path/to/sdk
```

```cmake
find_package(ps1-mmce 1.0 CONFIG REQUIRED)   # CMAKE_PREFIX_PATH=/path/to/sdk
target_link_libraries(my_app PRIVATE PSX::MMCE)
```

**Any other build system:** add `src/` to the include path and compile the
sources you need (`src/util/time.c`, `src/sio/sio.c`, `src/sio/transport.c`,
`src/mmce/mmce.c`, `src/mmce/mmce_fs.c`; `mcfs.c` for the stateful layer;
`mmce_disc.c` for the disc commands; `src/card/*.c` for Sony cards). They compile with GCC and Clang
for MIPS-I, e.g. `--target=mipsel-none-elf -march=mips1 -ffreestanding`.
Startup code and linker scripts remain yours.

### Rules for applications

- Call `util_time_init()` and `sio_init()` once before any bus traffic. The
  library owns timer 2 (CPU/8).
- One owner at a time: keep the BIOS card driver and controller polling off the
  bus while a call runs. The library does not mask interrupts or arbitrate SIO0.
- Every call ends with the device deselected, also on errors. After a negative
  return in the middle of a stream, call `mmce_fs_abort()` before the next request.
- Writes are never retried automatically: storage side effects may have occurred.
- Custom transports implement `sio_bus_t` (`sio/transport.h`); a non-blocking
  host may decline a selection with `MMCE_FS_BUSY` and retry later.

## Building and testing

Host tests (scripted device models, ASan/UBSan; with Python 3 also the
`.mmcd` tool test):

```sh
cmake -S . -B build/host -DPS1_MMCE_BUILD_TESTS=ON -DPS1_MMCE_SANITIZERS=ON
cmake --build build/host
ctest --test-dir build/host --output-on-failure
```

MIPS-I archives with `mipsel-linux-gnu-gcc` (optional LTO: `-DPS1_MMCE_LTO=ON`):

```sh
cmake -S . -B build/ps1 -DCMAKE_TOOLCHAIN_FILE=cmake/ps1-toolchain.cmake -DPS1_MMCE_BUILD_TESTS=OFF
cmake --build build/ps1
```

The tests cover framing, polling, block sequencing, short reads and writes,
64-bit seeks, directory edge cases, configuration, read failover, every
extension command, unsupported-feature probing and busy transports. The README
examples are compiled with the tests. `examples/consumer` checks an installed
package.

With Docker (host tests, MIPS-I archives and the installed-package check, as
CI runs them on every push):

```sh
docker build -t ps1-mmce-builder .
docker run --rm -v "$PWD:/work" ps1-mmce-builder
``` Real-hardware timing is verified separately on consoles with sd2psXtd
devices.

## Versioning

Library versions follow semantic versioning (`PROJECT_VERSION` in `CMakeLists.txt`;
the CMake package is compatible within a major version). The wire protocol has
its own version, reported by GET_CAPABILITIES (`0x0100` = 1.0). Later versions add
commands without changing existing commands or frames.

**Experimental:** the disc image commands (`0x10`–`0x13`, `0x15`–`0x17`), the
`.mmcd` format and their `mmce_fs_*disc*`/`_subq*`/`_read_sectors` functions are
shipped with 1.0 but are not covered by its compatibility promise. They may change
in a 1.x release, including incompatibly; do not build products that cannot
follow such a change on them.

## Contributing

Protocol changes start in the specification (`doc/`) together with a conformance
test, and need the device side to be implemented in the firmware. Keep the
libraries freestanding, allocation-free and bounded in time; build the host tests
with sanitizers before submitting.

## License

MIT, see [LICENSE](LICENSE). Copyright (c) 2026 sd2psXtd.

The libraries originate in the PS1 memory card and MMCE tester (MCTest), which
consumes this repository as its single implementation. External protocol
references are cited in the specification; no PS2 firmware code is included.
