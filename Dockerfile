# Build environment: host C compiler with sanitizers, MIPS-I cross GCC,
# CMake and Python 3 (the .mmcd tool test).
FROM debian:trixie-slim@sha256:d7e12182ce18b85b93007c1dedf31f2d29e01ccf3182cc4017c709b6259bc132
RUN apt-get update && apt-get install -y --no-install-recommends \
    gcc libc6-dev gcc-mipsel-linux-gnu binutils-mipsel-linux-gnu make cmake python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
# Host tests, MIPS-I archives, install + examples/consumer.
CMD ["sh", "-c", "set -e; \
cmake -S . -B build/host -DPS1_MMCE_BUILD_TESTS=ON -DPS1_MMCE_SANITIZERS=ON && \
cmake --build build/host -j4 && ctest --test-dir build/host --output-on-failure && \
cmake -S . -B build/ps1 -DCMAKE_TOOLCHAIN_FILE=cmake/ps1-toolchain.cmake -DPS1_MMCE_BUILD_TESTS=OFF -DPS1_MMCE_LTO=ON && \
cmake --build build/ps1 -j4 && \
cmake -S . -B build/install -DPS1_MMCE_BUILD_TESTS=OFF && cmake --build build/install -j4 && \
cmake --install build/install --prefix build/prefix && \
cmake -S examples/consumer -B build/consumer -DCMAKE_PREFIX_PATH=$PWD/build/prefix && \
cmake --build build/consumer"]
