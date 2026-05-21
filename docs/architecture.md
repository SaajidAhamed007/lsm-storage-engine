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

Size-tiered compaction: when a level has ≥ `size_tiered_threshold` files (default 4), merge them into one SSTable on the next level. Newest sequence wins; tombstones are dropped for keys fully covered by the compacted set.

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

| Module | Responsibility |
|---|---|
| `WALManager` | Append-only log, fsync, replay |
| `MemTable` | Deterministic skip list |
| `FlushManager` | MemTable → SSTable |
| `SSTableWriter/Reader` | Binary format, index, bloom |
| `CompactionManager` | Size-tiered merges |
| `MergingIterator` | Ordered range scans |
| `Recovery` | Startup WAL replay |
| `BloomFilter` | Probabilistic negative lookups |

`StorageEngine` owns these managers by composition — no God class.
