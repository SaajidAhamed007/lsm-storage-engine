# lsmdb — LSM-Tree Storage Engine

Educational Log-Structured Merge Tree (LSM-Tree) key-value storage engine written in **C++20**.

Inspired by LevelDB, RocksDB, Pebble, and BadgerDB — implemented from scratch to answer:

> How do modern storage engines efficiently support high write throughput while maintaining acceptable read performance?

## Features

- Durable writes via Write-Ahead Log (`fsync` before MemTable insert)
- Skip-list MemTable with deterministic height assignment
- Immutable SSTables with sparse index + Bloom filters
- Automatic MemTable flush on size threshold
- Size-tiered compaction across L0 / L1 / L2
- Ordered range scans via k-way merge iterator
- Crash recovery by WAL replay + SSTable discovery
- Manual Bloom filter (configurable bits-per-key)

## Requirements

- C++20 compiler (GCC 12+ or Clang 15+)
- CMake 3.20+
- Git (FetchContent pulls fmt, Catch2, CLI11)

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
./build/src/lsmdb --db ./data
```

## Benchmarks

```bash
./build/benchmarks/lsmdb_bench -n 20000 -o docs/benchmarks/results.csv
```

Measured on this machine (`n=20000`, `sync_writes=false`, Release build):

| Workload | Result |
|---|---|
| Write throughput | **147,859 ops/s** (p50 4.75 µs, p99 10.49 µs) |
| Point read | **253,362 ops/s** (p50 1.96 µs, p99 4.82 µs) |
| Missing-key read (Bloom) | **4.94M ops/s** |
| WAL recovery (20k keys) | **13.4 ms** |
| Range scan | **5.75M keys/s** |

Raw CSV: [docs/benchmarks/results.csv](docs/benchmarks/results.csv)

Numbers are environment-specific — re-run the bench binary rather than copying these as absolute truth.

## Architecture

See [docs/architecture.md](docs/architecture.md) for diagrams and component responsibilities.

```
Put → WAL (fsync) → MemTable → flush → L0 SSTable → compaction → L1/L2
Get → MemTable → Immutable MemTable → SSTables (Bloom → sparse index → block)
```

## Documentation

| Doc | Topic |
|---|---|
| [docs/architecture.md](docs/architecture.md) | LSM layout, write/read paths |
| [docs/sstable_format.md](docs/sstable_format.md) | Binary SSTable layout |
| [docs/wal_recovery.md](docs/wal_recovery.md) | WAL format and crash recovery |
| [docs/tradeoffs.md](docs/tradeoffs.md) | Read / write / space amplification |
| [docs/benchmarks/results.csv](docs/benchmarks/results.csv) | Measured metrics |

## Project layout

```
include/lsmdb/     Public headers
src/               Library + CLI
tests/             Catch2 unit + integration tests
benchmarks/        Throughput / recovery / compaction benches
docs/              Design notes
data/              Runtime DB directory (gitignored)
```

## Future improvements

- Leveled compaction
- Block cache
- Compression (Snappy / LZ4)
- Memory-mapped SSTable reads
- Concurrent background compaction
- Multi-file WAL rotation with MANIFEST

## License

Educational / portfolio project.
