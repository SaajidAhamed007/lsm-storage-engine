# Architecture

## Goal

`lsmdb` is a persistent ordered key-value store. It optimizes for **sequential writes** (append-only WAL + SSTables) and keeps reads acceptable with MemTables, sparse indexes, Bloom filters, and compaction.

## Component diagram

```mermaid
flowchart TB
  Client --> StorageEngine
  StorageEngine --> WALManager[WALManager]
  StorageEngine --> MemTable
  StorageEngine --> FlushManager
  StorageEngine --> CompactionManager
  StorageEngine --> Recovery
  FlushManager --> SSTableWriter
  CompactionManager --> SSTableWriter
  SSTableWriter --> BloomFilter
  StorageEngine --> SSTableReader
  SSTableReader --> BloomFilter
```

## Write path

```mermaid
sequenceDiagram
  participant C as Client
  participant E as StorageEngine
  participant W as WAL
  participant M as MemTable
  participant F as FlushManager
  participant S as SSTable L0

  C->>E: Put(key, value)
  E->>W: Append + fsync
  E->>M: Insert
  E-->>C: OK
  Note over E,M: When memtable >= write_buffer_size
  E->>M: Freeze to immutable
  E->>F: Flush immutable
  F->>S: Write SSTable
  E->>W: Rotate / truncate WAL
```

Durability invariant: **WAL → fsync → MemTable**. Never reverse.

## Read path

1. Active MemTable
2. Immutable MemTable (if present)
3. SSTables newest → oldest within each level, L0 then L1 then L2
4. Per SSTable: Bloom filter → sparse index → linear scan within index span

## Levels and compaction

When a level has ≥ `size_tiered_threshold` files (default 4), **every** file in that level is
merged into one SSTable on the next level and the inputs are deleted. Newest sequence wins,
with ties broken toward the newer input file.

This is a file-count trigger rather than true size-tiered compaction: there is no grouping of
similarly sized runs, no overlap analysis, and no per-level size limit. Only L0 and L1 are
compacted — `max_level` is a terminal level and grows without bound.

A tombstone is only discarded when no level below the merge output can still hold an older
version of that key. Deeper readers are already resident, so the check is a Bloom probe per
deeper file. Dropping unconditionally would make a deleted key reappear as soon as its
tombstone was compacted away while an older value survived in L1 or L2.

Directory layout (`metadata/` and `logs/` are created but currently unused — there is no
MANIFEST, and logging goes to stderr):

```
data/
  wal/000001.wal
  sstables/L0/*.sst
  sstables/L1/*.sst
  sstables/L2/*.sst
  metadata/
  logs/
```

## Module map

| Module                    | Responsibility                              |
| ------------------------- | ------------------------------------------- |
| `WalWriter` / `WalReader` | Append-only log, fsync, framed replay       |
| `MemTable`                | Deterministic skip list                     |
| `FlushManager`            | MemTable → SSTable                          |
| `SSTableWriter/Reader`    | Binary format, index, bloom, atomic install |
| `CompactionManager`       | Level merges and tombstone collection       |
| `MergingIterator`         | Ordered range scans                         |
| `Recovery`                | Startup WAL replay                          |
| `BloomFilter`             | Probabilistic negative lookups              |

`StorageEngine` owns these managers by composition — no God class.

## Concurrency

None. The engine is single-threaded: flush and compaction run inline inside `Put`, there are
no locks on data, and the only mutex in the project guards the logger. The immutable MemTable
slot exists and the read path handles it, but because flushing is synchronous it is never
non-null across a call boundary.
