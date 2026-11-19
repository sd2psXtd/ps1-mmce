# ps1-mmce

Freestanding C libraries for PlayStation SIO0, standard memory cards and MMCE
devices, plus the **PS1 MMCE FS protocol 1.0** specification. The protocol supports
native 64-bit seeks and file sizes, staged file/directory access, and bounded
recovery. The implementation is extracted from the hardware-tested MCTest tool.

## Libraries

| CMake target | Public entry header | Use |
|---|---|---|
| `PSX::Util` | `util/time.h`, `util/calibration.h` | CPU/8 timer, delays, calibration search |
| `PSX::SIO` | `sio/sio.h`, `sio/transport.h` | Registers/rates, byte/buffer I/O, shared two-byte engine |
| `PSX::Card` | `card/card.h` | Sony sector read/write/ID and directory-chain utilities |
| `PSX::MMCE` | `mmce/mmce.h` | MMCE controls, raw MFS commands and stateful filesystem |

Use this SDK for homebrew card tools, SD-backed applications, loaders or protocol
diagnostics. It needs no BIOS card driver, allocator, GPU or third-party PS1 SDK.
Libraries are synchronous; the application owns SIO0/CPU IRQ arbitration and
reserves timer 2. Header APIs include Doxygen contracts and ownership notes.

## Documentation

* [PS1 MMCE FS protocol](doc/ps1-mmce-fs.md): complete byte-level **1.0 / 0x0100**
  contract, parameters, results, stream stages, ACK and recovery rules, and a
  protocol-only comparison with the PS2 MMCE reference.
* [Implementation guide](doc/impl.md): source map, shared engine, configuration,
  error/count semantics, firmware integration and test strategy.

The device firmware and host must both implement this specification. The device
firmware is maintained in sd2psx; this repository contains the PS1 client libraries.

## Build and test

```sh
cmake -S . -B build/host -DPS1_MMCE_BUILD_TESTS=ON -DPS1_MMCE_SANITIZERS=ON
cmake --build build/host
ctest --test-dir build/host --output-on-failure
```

For MIPS-I archives using `mipsel-linux-gnu-gcc`:

```sh
cmake -S . -B build/ps1 -DCMAKE_TOOLCHAIN_FILE=cmake/ps1-toolchain.cmake \
  -DPS1_MMCE_BUILD_TESTS=OFF
cmake --build build/ps1
```

Optional LTO: `-DPS1_MMCE_LTO=ON`. Build tests/sanitizers on the host, not the PS1.
Generate API documentation with `doxygen Doxyfile` when Doxygen is available.

## Consume the libraries

With a source checkout:

```cmake
add_subdirectory(path/to/ps1-mmce)
target_link_libraries(my_app PRIVATE PSX::Card PSX::MMCE)
```

Install a non-sanitized build for downstream applications:

```sh
cmake -S . -B build/install -DPS1_MMCE_BUILD_TESTS=OFF
cmake --build build/install
cmake --install build/install --prefix /path/to/sdk
```

```cmake
find_package(ps1-mmce 1.0 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE PSX::MMCE)
```

Set `CMAKE_PREFIX_PATH` to the install prefix. Targets propagate public include
paths and dependencies. Application startup/linker scripts remain application-owned.

The `examples/consumer` program verifies the installed package without accessing
hardware:

```sh
cmake -S examples/consumer -B build/consumer -DCMAKE_PREFIX_PATH=/path/to/sdk
cmake --build build/consumer
./build/consumer/consumer
```

## Example

```c
#include "sio/sio.h"
#include "sio/transport.h"
#include "util/time.h"
#include "card/card.h"
#include "mmce/mmce.h"

int read_example(void) {
    const sio_bus_t *bus;
    mcfs_t fs;
    mcfs_file_t file;
    uint8_t sector[MC_SECTOR_SIZE];
    int error;

    util_time_init();
    sio_init();
    bus = sio_bus_default();
    error = mc_card_read(bus, 0, 1, sector);
    if (!error)
        error = mcfs_init(&fs, bus, 0);
    if (!error)
        error = mcfs_open(&fs, "BOOT.EXE", MMCE_FS_OPEN_READ, &file);
    if (!error)
        error = mcfs_close(&fs, &file);
    return error;
}
```

The caller must exclude concurrent BIOS/controller activity. `mcfs_init()` loads
optional `.mmceps1/config.ini` and enables read recovery; `mcfs_init_raw()` keeps
explicit policies and one-attempt reads for diagnostics. No write is automatically
replayed. Raw protocol errors and device results are separate; `mcfs_*` returns
negative client errors or positive device results (including EOF).

## Provenance and license

MIT; see [LICENSE](LICENSE). Libraries and tests originate in the PS1 MC/MMCE
tester working tree. MCTest retains its application, profiling adapter and boot
image tools and consumes this repository's single implementation. External
protocol references are cited in the specification; no PS2 firmware is copied.
