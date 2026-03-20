# lsmdb — LSM-Tree Storage Engine

Educational Log-Structured Merge Tree (LSM-Tree) key-value storage engine written in C++20.

Inspired by the design of LevelDB, RocksDB, Pebble, and BadgerDB — implemented from scratch for learning storage engine internals.

## Status

Project scaffolding and build system. Core storage components land in subsequent commits.

## Requirements

- C++20 compiler (GCC 12+ or Clang 15+)
- CMake 3.20+
- Git (dependencies fetched via CMake FetchContent: fmt, Catch2, CLI11)

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Test

```bash
ctest --test-dir build --output-on-failure
```

## CLI

```bash
./build/src/lsmdb --version
./build/src/lsmdb --help
```

## Layout

```
include/lsmdb/   Public headers
src/             Library + CLI sources
tests/           Catch2 unit tests
benchmarks/      Performance benchmarks
docs/            Architecture and design notes
data/            Runtime data directory (gitignored)
```

## License

Educational / portfolio project.
