# lsmdb — LSM-Tree Storage Engine

Educational Log-Structured Merge Tree (LSM-Tree) key-value storage engine written in **C++20**.

Inspired by LevelDB, RocksDB, Pebble, and BadgerDB — implemented from scratch to answer:

> How do modern storage engines efficiently support high write throughput while maintaining acceptable read performance?

## Features

- Durable writes via Write-Ahead Log — CRC-framed records, `fsync` before the MemTable insert
- Skip-list MemTable with deterministic, hash-derived node heights (p = 1/4)
- Immutable SSTables with a sparse index and hand-rolled Bloom filters
- Atomic SSTable installation (write to `.tmp`, `fsync`, `rename`, `fsync` the directory)
- Automatic MemTable flush on a size threshold
- File-count-triggered compaction promoting L0 → L1 → L2
- Ordered range scans via a k-way merge iterator (binary min-heap)
- Crash recovery by SSTable discovery plus WAL replay, with sequence numbers recovered from file metadata
- Tombstone deletes, collected only when no deeper level can still expose an older version

## Requirements

- C++20 compiler (GCC 12+ or Clang 15+)
- CMake 3.20+
- Git (FetchContent pulls fmt, Catch2, CLI11)
- A POSIX environment (Linux primary; see below)

## Platform support

| Platform             | Status              | Notes                                                                                                    |
| -------------------- | ------------------- | -------------------------------------------------------------------------------------------------------- |
| **Linux**            | Supported (primary) | Developed and tested here                                                                                |
| **macOS**            | Expected to work    | Same POSIX file APIs; not the main CI target                                                             |
| **Windows (native)** | **Not supported**   | Uses POSIX I/O (`open` / `fsync` / `unistd.h`); will not build as a native Win32/MSVC app                |
| **Windows + WSL**    | Supported           | Use [WSL](https://learn.microsoft.com/windows/wsl/) (Ubuntu recommended), then build and run as on Linux |

On Windows, clone and build **inside WSL** — do not expect `cmake` + MSVC on native Windows to work.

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

Interactive shell (Redis-style). After install, just type `lsmdb` in any terminal:

```bash
lsmdb
```

```text
lsmdb> put user:1 alice
ok
lsmdb> get user:1
alice
lsmdb> exit
bye
```

That opens your personal DB at `~/.lsmdb` (override with `LSMDB_PATH` or `--db /path`).

### One-time setup

```bash
# 1) build
cd /path/to/lsm-storage-engine
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

# 2) put lsmdb on your PATH (already done if you used the project setup)
# ~/.local/bin/lsmdb -> build/src/lsmdb
# export PATH="$HOME/.local/bin:$PATH"   # in ~/.zshrc
```

Open a **new terminal** (or `source ~/.zshrc`) so PATH picks it up.

You can also run from the repo without installing:

```bash
./lsmdb --db ./demo-data
./lsmdb --db ./demo-data shell
./build/src/lsmdb --db ./demo-data --no-sync
```

One-shot commands (no shell):

```bash
lsmdb put user:1 alice
lsmdb get user:1
lsmdb scan
lsmdb delete user:1
lsmdb flush
lsmdb compact
lsmdb stats
lsmdb --db ./other-data shell
```

Useful flags: `--no-sync` (faster, less durable), `--write-buffer-size`, `--compaction-threshold`,
`-v/--verbose` (engine info logs).

## Benchmarks

```bash
# default: system temp dir, no fsync
./build/benchmarks/lsmdb_bench -n 20000 -o docs/benchmarks/results.csv

# durable writes on real storage
./build/benchmarks/lsmdb_bench -n 500 --sync --dir /path/on/real/disk
```

Write throughput depends almost entirely on two things the flags control, so all three
configurations are reported rather than just the flattering one:

| Configuration                  | Write throughput | Write p50    | Point read    |
| ------------------------------ | ---------------- | ------------ | ------------- |
| tmpfs, `fsync` off (n=20000)   | 330,392 ops/s    | 2.4 µs       | 990,144 ops/s |
| ext4 NVMe, `fsync` off (n=500) | 44,769 ops/s     | 17.0 µs      | 75,491 ops/s  |
| ext4 NVMe, `fsync` on (n=500)  | **160 ops/s**    | **6,325 µs** | 858,960 ops/s |

The 2,000× spread between the first and last row is the headline result: one `fsync` per
`Put` with no group commit makes durable write throughput device-bound. Note that the
system temp directory is **tmpfs on most Linux setups**, so the default run measures RAM and
`fsync` is a no-op there — the `--dir` flag exists to avoid quietly reporting that as disk
performance.

Other measurements (tmpfs, n=20000): missing-key reads 2.85M ops/s (Bloom fast path),
range scan 4.00M keys/s, recovery of 20k WAL records 17.1 ms.

Read these with [the methodology caveats](docs/DEEP_DIVE.md#19-benchmarks) in mind — in
particular, whole SSTables are held in RAM, so read numbers measure in-memory search rather
than I/O, and the `compaction` phase mostly measures an empty call.

Raw CSV: [docs/benchmarks/results.csv](docs/benchmarks/results.csv)

## Architecture

See [docs/architecture.md](docs/architecture.md) for diagrams and component responsibilities.

```
Put → WAL (fsync) → MemTable → flush → L0 SSTable → compaction → L1/L2
Get → MemTable → Immutable MemTable → SSTables (Bloom → sparse index → block)
```

## Documentation

| Doc                                                        | Topic                                            |
| ---------------------------------------------------------- | ------------------------------------------------ |
| [docs/DEEP_DIVE.md](docs/DEEP_DIVE.md)                     | Full code walkthrough, complexity, learning path |
| [docs/architecture.md](docs/architecture.md)               | LSM layout, write/read paths                     |
| [docs/sstable_format.md](docs/sstable_format.md)           | Binary SSTable layout                            |
| [docs/wal_recovery.md](docs/wal_recovery.md)               | WAL format and crash recovery                    |
| [docs/tradeoffs.md](docs/tradeoffs.md)                     | Read / write / space amplification               |
| [docs/benchmarks/results.csv](docs/benchmarks/results.csv) | Measured metrics                                 |

## Project layout

```
include/lsmdb/     Public headers
src/               Library + CLI
tests/             Catch2 unit + integration tests
benchmarks/        Throughput / recovery / compaction benches
docs/              Design notes
data/              Runtime DB directory (gitignored)
```

## Known limitations

Stated explicitly so the docs match the code:

- **Single-threaded.** No background flush or compaction threads, no locks on data, no
  atomics. Flush and compaction run inline inside `Put`, which makes write latency bimodal.
  The only mutex in the project guards the logger.
- **Whole SSTables are held in RAM.** `SSTableReader` reads each file fully into memory at
  open, so resident memory scales with database size and `Open` is O(bytes on disk). There is
  no block cache because nothing is ever evicted.
- **No data blocks or restart points.** The SSTable body is a flat run of entries; the
  effective granularity is the 16 entries between two sparse-index entries.
- **Checksums cover the WAL records and the SSTable footer only.** Bit rot inside an SSTable's
  data region is not detected.
- **No MANIFEST.** State is rebuilt by scanning directories and parsing file names, so there
  is no atomic multi-file transition.
- **Compaction is file-count-triggered, not size-tiered.** When a level reaches the threshold
  the entire level is merged into a single file, so deeper files grow without bound, and
  `max_level` (L2) is never compacted.
- **No per-file key ranges**, so a point read probes every file, relying on Bloom filters
  alone to prune.
- **No snapshots or MVCC.** Sequence numbers provide write ordering only; readers cannot pin
  a version, and mutating the database while iterating invalidates the iterator.
- **No file locking.** Two processes opening the same directory will corrupt it.
- **No compression** and no prefix compression, so keys are stored in full.

## Future improvements

In rough priority order:

- MANIFEST / version metadata to replace directory scanning
- Streaming SSTable writer with real data blocks and per-block CRCs
- `pread` per block plus an LRU block cache, so memory stops scaling with data size
- Per-file key ranges (fence pointers) to prune files without a Bloom probe
- Background flush and compaction threads with reference-counted versions for readers
- Group commit for the WAL, to make `sync_writes=true` usable
- Real leveled compaction with size ratios and overlap-based input selection
- Arena allocator for MemTable nodes
- Varint encoding and prefix compression
- Snapshots, `WriteBatch`, compression (Snappy / LZ4), memory-mapped reads

## License

Educational / portfolio project.
