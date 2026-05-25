# lsmdb — Deep Dive

A code-verified walkthrough of what this repository actually implements.

Every claim below is tied to a file and, where useful, a line. Where the README or
`docs/` describes something that is not in the code, it is marked
**DOCUMENTED BUT NOT IMPLEMENTED**. Where something is half-built, it is marked
**PARTIAL** with the exact gap named.

> **Revision note.** This document originally identified two correctness bugs, both
> reproduced by compiling a probe against `build/src/liblsmdb.a` rather than inferred from
> reading. **Both are now fixed**, along with the missing atomic file installation:
>
> | Bug                                          | Symptom                                                                                                                | Fix                                                                                                                                             | Regression test                                                              |
> | -------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------- |
> | Tombstones dropped unconditionally           | A deleted key reappeared once its tombstone was compacted while an older value survived in a deeper level              | Drop only when no level below the merge output can still hold the key (`NoOlderVersionBelow`)                                                   | `compaction_test.cpp` — "Compaction does not resurrect a deleted key"        |
> | `last_sequence_` recovered from the WAL only | After a flush deleted the WAL, a reopen restarted sequencing at 0 and a later compaction could resurrect a stale value | `max_sequence` persisted in the SSTable footer (format `LSM2`) and restored in `LoadSSTables`; compaction tie-break now favours the newer input | `recovery_test.cpp` — "Sequence numbers survive a flush and reopen"          |
> | SSTables written at their final path         | A crash mid-flush left a truncated `.sst` that made the database unopenable                                            | Write `.tmp` → `fsync` → `rename` → `fsync` directory; recovery deletes stray temp files                                                        | `recovery_test.cpp` — "Partial SSTable from an interrupted flush is ignored" |
>
> The sections below describe the **current** behaviour and keep the original bug analysis as
> historical context, because the reasoning is the interesting part. 39/39 tests pass.

---

# Part 0 — Orientation

## 0.1 The 30-second explanation

`lsmdb` is an ordered key-value store that turns random writes into sequential writes.

A write is appended to a log file (so it survives a crash), then inserted into a sorted
in-memory structure (a skip list). When that structure gets big enough, it is dumped to
disk in one sequential pass as an immutable sorted file (an SSTable) and the log is
thrown away. Reads check memory first, then the on-disk files newest-to-oldest,
using a Bloom filter to skip files that certainly don't hold the key and a sparse index
to jump near the key's byte offset instead of scanning. Because files accumulate,
a compaction step periodically merges several of them into one, discarding superseded
versions.

Nothing is ever updated in place. Deletes are writes too — they append a _tombstone_
marker that shadows older values.

## 0.2 The complete system flow

```
Put(k,v)                                   Get(k)
   |                                          |
   v                                          v
WAL append (crc|len|payload)            active MemTable  --hit--> value / NotFound
   |                                          |miss
   v                                          v
fsync  (only if sync_writes=true)        immutable MemTable (if present)
   |                                          |miss
   v                                          v
MemTable::Put (skip list)                for each level L0,L1,L2:
   |                                       for each file, newest first:
   v                                         Bloom filter -- "no" --> skip file
memory >= write_buffer_size ?                     |"maybe"
   |yes                                           v
   v                                        sparse index binary search
freeze -> immutable, new MemTable                 |
   |                                              v
   v                                        linear scan <= 16 entries
SSTableWriter: sort, collapse, build              |
one buffer, single write(), fsync()               v
   |                                        key found -> Put? value : NotFound
   v
L0/00000N.sst ; delete WAL
   |
   v
level file count >= 4 ?  -> merge whole level -> one file in next level
```

## 0.3 Everything implemented, at a glance

| Concept                                      | Implemented?        | Where                                             |
| -------------------------------------------- | ------------------- | ------------------------------------------------- |
| Skip list MemTable                           | Yes                 | `src/storage/memtable/memtable.cpp`               |
| Deterministic (hash-derived) node height     | Yes                 | `MemTable::DeterministicHeight`                   |
| Write-ahead log, CRC-framed                  | Yes                 | `src/storage/wal/wal.cpp`                         |
| `fsync` per write                            | Yes, optional       | `WalWriter::Append` → `Sync`                      |
| Immutable MemTable                           | PARTIAL             | exists as a field, but never concurrent           |
| SSTable writer/reader, binary format         | Yes                 | `src/storage/sstable/*.cpp`                       |
| Sparse index + binary search                 | Yes                 | `SSTableReader::Get`                              |
| Bloom filter (hand-rolled, double hashing)   | Yes                 | `src/storage/bloom/bloom_filter.cpp`              |
| Tombstones / delete                          | Yes                 | `ValueType::kDelete`                              |
| Safe tombstone collection                    | Yes                 | `NoOlderVersionBelow` in `compaction_manager.cpp` |
| Size-tiered compaction                       | PARTIAL             | file-count trigger only, no size tiers            |
| k-way merge range scan (min-heap)            | Yes                 | `src/storage/iterator/merging_iterator.cpp`       |
| Crash recovery (WAL replay + file discovery) | Yes                 | `Recovery::ReplayWal`, `LoadSSTables`             |
| CRC-32 checksums                             | PARTIAL             | WAL: every record. SSTable: footer only           |
| Sequence numbers persisted and recovered     | Yes                 | `SstFooter::max_sequence`, `LoadSSTables`         |
| Atomic rename on file install                | Yes                 | `.tmp` → `fsync` → `rename` → `fsync` dir         |
| Data blocks / restart points                 | **NOT IMPLEMENTED** | `block_restart_interval` unused                   |
| MANIFEST / version metadata                  | **NOT IMPLEMENTED** | `metadata/` created, never written                |
| Block cache                                  | Not needed / N/A    | whole file is held in RAM                         |
| Concurrency (threads, locks, atomics)        | **NOT IMPLEMENTED** | only the logger has a mutex                       |
| Compression                                  | **NOT IMPLEMENTED** | listed as future work                             |
| Snapshots / MVCC reads                       | **NOT IMPLEMENTED** | no snapshot sequence pinning                      |

## 0.4 Algorithms and data structures, at a glance

Algorithms: skip-list search/insert, FNV-1a hashing, Bloom filter with double hashing,
binary search (`std::upper_bound`), k-way merge via binary min-heap, comparison sort
(`std::sort`, introsort), CRC-32 (bit-reflected, table-driven), little-endian
fixed-width integer encoding, log replay with stop-at-first-bad-record.

Data structures: skip list, `std::vector`, `std::priority_queue`, `std::string` as a
byte buffer, bit array over `std::vector<uint8_t>`, `std::variant` (in `StatusOr`),
`std::unique_ptr`/`std::shared_ptr` ownership graphs, `std::optional`.

Notably absent: no hash map anywhere in the storage path, no B-tree, no red-black tree,
no `std::set`/`std::map`, no LRU cache.

---

# 1. High-level architecture

## 1.1 Ownership

`StorageEngine` (`include/lsmdb/storage_engine.h`) is the façade. It owns, by
composition:

```
StorageEngine
├── DBOptions options_
├── unique_ptr<MemTable>      memtable_          (active)
├── unique_ptr<MemTable>      immutable_         (being flushed)
├── unique_ptr<WalWriter>     wal_
├── unique_ptr<FlushManager>  flush_manager_
├── unique_ptr<CompactionManager> compaction_manager_
├── SequenceNumber last_sequence_
├── uint64_t next_file_number_
└── vector<vector<shared_ptr<SSTableReader>>> levels_   // levels_[L], newest first
```

`levels_` is sized `max_level + 1` (default 3 → L0, L1, L2) in the constructor
(`src/storage_engine.cpp:32`). Within each level the vector is **newest file first**,
which is what makes the read path's "first hit wins" correct.

## 1.2 Write path, stage by stage

`StorageEngine::Put` (`src/storage_engine.cpp:295`).

| Stage             | Implemented by                             | Structure            | Algorithm                       | Time              | Space  | Why                                    |
| ----------------- | ------------------------------------------ | -------------------- | ------------------------------- | ----------------- | ------ | -------------------------------------- |
| Validate          | `Put` lines 296–301                        | —                    | reject closed DB, empty key     | O(1)              | O(1)   | fail fast, clear `Status`              |
| Assign sequence   | `last_sequence_ + 1`                       | `uint64_t` counter   | monotonic counter               | O(1)              | O(1)   | orders versions of a key               |
| Encode WAL record | `EncodeWalPhysical` (`wal.cpp:126`)        | `std::string` buffer | LE fixed-width + CRC-32         | O(k+v)            | O(k+v) | self-describing, corruption-detectable |
| Append            | `WalWriter::Append` → `WriteAll`           | fd opened `O_APPEND` | `write()` retry loop on `EINTR` | O(k+v)            | O(1)   | append-only ⇒ sequential I/O           |
| Durability        | `WalWriter::Sync`                          | —                    | `fsync(fd)`                     | one device flush  | O(1)   | survive process **and** power loss     |
| Memory insert     | `MemTable::Put` (`memtable.cpp:65`)        | skip list            | probabilistic search + splice   | O(log n) expected | O(n)   | keeps data sorted with no rebalancing  |
| Maybe rotate      | `MaybeFlush` (`:261`)                      | —                    | threshold on `approx_bytes_`    | O(1) check        | —      | bounds memory                          |
| Flush             | `FlushImmutable` (`:276`) → `FlushManager` | `vector<Entry>`      | sort + collapse + one `write()` | O(n log n)        | O(n)   | one sequential file write              |
| Compact           | `MaybeCompactLevels` (`:243`)              | min-heap             | k-way merge                     | O(N log K)        | O(N)   | bounds file count / read amplification |

The durability invariant — WAL, then fsync, then MemTable — is real, not just
documented: the `wal_->Append` call at line 310 returns before `memtable_->Put` at
line 313, and `Append` calls `Sync()` itself when `sync_writes` is set
(`wal.cpp:194`).

Two things about this path are worth internalizing because they explain the whole
design: the WAL write is sequential and never seeks, and the MemTable insert never
touches the disk. That is the entire reason an LSM tree absorbs writes faster than a
B-tree, which must eventually write a random page.

## 1.3 Read path, stage by stage

`StorageEngine::Get` (`src/storage_engine.cpp:351`).

| Stage              | Implemented by                | Structure                      | Algorithm                                 | Time          | Why                                       |
| ------------------ | ----------------------------- | ------------------------------ | ----------------------------------------- | ------------- | ----------------------------------------- |
| Active MemTable    | `GetFromMemTables` (`:340`)   | skip list                      | search, first node with `key >= target`   | O(log n)      | newest data lives here                    |
| Immutable MemTable | same function                 | skip list                      | same                                      | O(log n)      | data mid-flush must stay visible          |
| Level walk         | `Get` lines 363–376           | `vector<vector<shared_ptr>>`   | linear over levels, newest-first in level | O(F) files    | newer versions shadow older               |
| Bloom check        | `SSTableReader::Get` (`:157`) | bit array                      | k probes, `(h1 + i·h2) mod m`             | O(k) = O(1)   | skip files that can't contain the key     |
| Sparse index       | `SSTableReader::Get` (`:167`) | sorted `vector<SstIndexEntry>` | `std::upper_bound`, step back one         | O(log(n/16))  | land within one index interval of the key |
| Entry scan         | `SSTableReader::Get` (`:178`) | flat byte run                  | linear decode until `key` found or passed | O(16) entries | avoids storing an offset per key          |
| Resolve            | lines 369–374                 | —                              | tombstone ⇒ `NotFound`                    | O(1)          | deletes must win over older puts          |

An important structural fact: `SSTableReader::Load` (`sstable_reader.cpp:27`) reads the
**entire file** into `data_`, a `std::string` member, and keeps it there for the
reader's lifetime. So after `Open`, the whole database is resident in RAM. This is why
there is no block cache and why the sparse index saves CPU rather than disk I/O — every
"disk read" in the read path is actually a memory read. Be precise about this in an
interview; it is the single biggest gap between this engine and LevelDB.

Also note there is **no per-file key-range pruning**. `Get` probes every file in every
level (Bloom-filtered, but still). LevelDB stores smallest/largest key per file and
binary-searches within a level; here `SstFooter` carries no key range, so it can't.

## 1.4 Recovery path

`StorageEngine::Open` (`src/storage_engine.cpp:192`):

1. Validate options (`write_buffer_size > 0`, `size_tiered_threshold >= 2`, `max_level >= 0`).
2. `EnsureDirectoryLayout` — `mkdir -p` for `wal/`, `sstables/L0..Lmax/`, `metadata/`, `logs/`.
3. `LoadSSTables` (`:127`) — for each level, `directory_iterator`, keep `*.sst`,
   `std::sort` by path, then insert in **reverse** so the highest-numbered (newest) file
   is first. Each file is opened and fully validated (`ParseFooter` → magic, CRC, range
   checks; then `ParseIndex`). `next_file_number_` is set to `max(stem) + 1`.
4. `RecoverFromWal` → `Recovery::ReplayWal` (`src/storage/recovery/recovery.cpp:12`) —
   replays every valid record into the fresh MemTable and tracks `last_sequence_`.
5. `OpenWalWriter` — reopen `wal/000001.wal` in append mode.

Cost: O(total bytes of all SSTables) for step 3 — the dominant term — plus O(R log R)
for R WAL records in step 4.

## 1.5 Range scan path

`StorageEngine::NewIterator` (`:404`) builds one `InternalIterator` per source (active
MemTable, immutable if present, then every SSTable in read order) and hands them to
`MergingIterator`, which merges them with a binary min-heap. Details in §9.

---

# 2. MemTable

Files: `include/lsmdb/storage/memtable/memtable.h`, `src/storage/memtable/memtable.cpp`.

## 2.1 Simple explanation

Imagine a sorted linked list where lookups would be slow because you must walk one node
at a time. A skip list adds express lanes: some nodes also appear in a higher-level list
that skips over many nodes. You search top-down — ride the express lane until the next
stop would overshoot your key, drop a level, repeat. You end up doing about
`log n` steps instead of `n`.

## 2.2 Technically

It is a **skip list**, not a tree. `kMaxHeight = 12` (`memtable.h:18`).

```cpp
struct Node {
  Entry entry;                 // key, value, sequence, type
  int height;
  std::vector<Node*> next;     // one forward pointer per level
};
```

- **Head sentinel**: allocated at full `kMaxHeight` in the constructor
  (`memtable.cpp:19–23`) and pushed into `nodes_` so it is owned like any other node.
- **Ordering**: `AheadOf` (`memtable.cpp:10`) — `key` ascending, then `sequence`
  **descending**. So all versions of a key are adjacent, newest first. This one
  comparator is what makes "newest wins" fall out of iteration order for free.
- **Height**: `DeterministicHeight` (`:36`). `HashKey` is 64-bit FNV-1a
  (offset basis `14695981039346656037`, prime `1099511628211`), then:

```cpp
int height = 1;
while (height < kMaxHeight && (h & 0x3u) == 0u) { ++height; h >>= 2; }
```

Each promotion requires the low two bits to be zero, i.e. **p = 1/4**, consuming two
bits of hash per level. So it is _probabilistic in distribution but deterministic per
key_ — the same key always gets the same height, with no RNG and no shared mutable
state. Expected height `1/(1-p) = 1.33` pointers per node; expected search
`≈ (1/p)·log_{1/p} n = 4·log₄ n`. `kMaxHeight = 12` with p = 1/4 comfortably covers
`4¹² ≈ 16.7M` keys.

Trade-off vs LevelDB's `rnd_.OneIn(4)`: reproducible file layouts and testable
behaviour, but you cannot reseed. A key set that happens to hash badly stays bad
forever, because height is a pure function of the key.

- **Search**: `FindGreaterOrEqual` (`:46`) descends from `current_height_ - 1` to 0,
  advancing while `next->entry.key < key`. It compares **key only**, so it lands on the
  first node with `key >= target`, which by the ordering is the _newest_ version. That is
  why `Get` (`:147`) needs no version filtering.
- **Insert**: `Put` (`:65`) / `Delete` (`:107`) each collect a `prev[]` array using
  `AheadOf` (key **and** sequence, so the new node lands ahead of older versions of the
  same key), grow `current_height_` if needed, then splice the node in at each of its
  levels. The two functions are near-duplicates; the only differences are the absence of
  a value and `type = kDelete`.
- **Duplicates / updates**: nothing is overwritten. Every `Put` of an existing key
  **appends a new version node**. Consequence: an overwrite-heavy workload grows the
  MemTable without bound until the size threshold trips, and `memtable_test.cpp:29`
  explicitly asserts both versions of `"a"` are visible in iteration order (seq 4 then
  seq 2).
- **Memory**: nodes are owned by `std::vector<std::unique_ptr<Node>> nodes_` in
  insertion order; the skip-list pointers are non-owning. Destruction is a linear
  `unique_ptr` teardown — deliberately not recursive, so no stack overflow on large
  tables. There is **no deletion of nodes** (an LSM MemTable never needs it).
  Cost: two allocations per entry (the `Node` and its `next` vector) plus a `unique_ptr`
  slot, which is why real memory materially exceeds the accounted size.
- **Size accounting**: `approx_bytes_ += key.size() + value.size() + 32`
  (`:102`, `:142`). This is a deliberate underestimate — it ignores `std::string`
  capacity, the `next` vector, and allocator overhead. If you set
  `write_buffer_size = 4 MiB`, expect real usage several times that.
- **Freeze trigger**: `MaybeFlush` (`storage_engine.cpp:261`) compares
  `ApproximateMemoryUsage()` against `write_buffer_size` **after** every `Put`/`Delete`.
  On trip: `immutable_ = std::move(memtable_)`, allocate a fresh MemTable, then flush
  immediately and synchronously.

## 2.3 Tiny example

`Put("b",…,1)`, `Put("a",…,2)`, `Put("a","1b",4)` produces level-0 order:

```
head → a(seq4) → a(seq2) → b(seq1) → null
```

`Get("a")` walks to the first `key >= "a"` → `a(seq4)` → `"1b"`. Exactly
`memtable_test.cpp:19–20`.

## 2.4 Complexity

| Operation        | Expected                                    | Worst case                |
| ---------------- | ------------------------------------------- | ------------------------- |
| `Put` / `Delete` | O(log n)                                    | O(n) (all nodes height 1) |
| `Get`            | O(log n)                                    | O(n)                      |
| `Iterator::Next` | O(1)                                        | O(1)                      |
| `SeekToFirst`    | O(1)                                        | O(1)                      |
| `Seek`           | O(log n)                                    | O(n)                      |
| Memory           | O(n) entries incl. every superseded version | —                         |

## 2.5 Interview questions

- Why a skip list rather than a balanced tree? (Simpler concurrent insert story; no
  rotations; ordered iteration is a level-0 walk.)
- Why is height derived from the key hash instead of an RNG?
- Why is the comparator `(key asc, sequence desc)` and not `(key asc, sequence asc)`?
- What happens to memory if a client overwrites one key a million times?
- Why does `FindGreaterOrEqual` compare only the key when insert compares key _and_
  sequence?

---

# 3. WAL / durability

Files: `include/lsmdb/storage/wal/wal.h`, `src/storage/wal/wal.cpp`.

## 3.1 File and record format

One file: `<db>/wal/000001.wal`, from `StorageEngine::WalPath` (`storage_engine.cpp:89`).
The name is hard-coded; the `000001` is cosmetic.

Physical record (`EncodeWalPhysical`, `wal.cpp:126`):

```
+--------+--------+------------------------+
| crc32  | length | payload                |
| u32 LE | u32 LE | `length` bytes         |
+--------+--------+------------------------+
```

The CRC covers `length || payload`, not just the payload — `Crc32(view.substr(4))` at
line 133. Including the length in the checksum is what makes a torn header detectable.

Payload (`EncodeWalPayload`, `:77`):

```
type:u8 (1=Put, 2=Delete) | sequence:u64 LE | key_len:u32 LE | key | value_len:u32 LE | value
```

There is no per-file header, no version byte, no magic number, and no record-type field
for fragmentation. Unlike LevelDB, records are **not** split into 32 KiB blocks with
FULL/FIRST/MIDDLE/LAST types — a record is written whole, however large.

## 3.2 Append and fsync

`WalWriter::Open` (`:174`) uses `O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC`, mode `0644`.
`O_APPEND` makes every `write()` atomic with respect to the file offset, so writes are
strictly sequential and never seek.

`WriteAll` (`:59`) loops until all bytes are written and retries on `EINTR` — the correct
handling of short writes, which is easy to get wrong.

`Append` (`:184`) → `if (sync_writes_) return Sync();`. `Sync` (`:200`) calls
`::fsync(fd_)` and resets the `unsynced_` counter. `Close` (`:212`) syncs first if
anything is unsynced, so a clean shutdown is always durable even with
`sync_writes = false`.

- `fsync` is used; **`fdatasync` is not** (would be a legitimate optimization here since
  the file size change is the only metadata that matters, and `O_APPEND` changes it
  anyway).
- The containing **directory is never fsynced**. On a fresh database the `wal/000001.wal`
  directory entry itself may not be durable after a crash even though the file's data is.
- **No group commit / no batching.** One `Put` = one `write` + one `fsync`. This is the
  single biggest throughput limiter with `sync_writes = true`.

`write()` vs `fsync()`: `write()` copies bytes into the kernel page cache and returns.
The data survives a _process_ crash (`kill -9`) because the kernel still holds it, but it
does **not** survive a power loss or kernel panic. `fsync()` blocks until the storage
device reports the data (and the file's metadata) persisted. That is the difference
between "durable to the OS" and "durable to the disk".

## 3.3 Replay

`WalReader::Replay` (`:232`):

1. `open` read-only; **`ENOENT` returns `Status::OK()`** — a missing WAL is a normal
   state (it was deleted by the last flush).
2. Read the entire file into a `std::string` in 64 KiB chunks. So replay memory is
   proportional to WAL size.
3. Loop while `offset + 8 <= size`:
   - decode `crc`, `length`;
   - if `header_off + length > size` → **incomplete trailing record, `break`** (treated as
     a clean crash truncation);
   - recompute `Crc32(length || payload)`; on mismatch → **`break`** (torn write);
   - `DecodeWalPayload`; on failure → `return Status::Corruption(...)`, which **aborts
     `Open`**;
   - invoke the visitor; a visitor error aborts.

EOF detection is purely "fewer than 8 bytes remain, or the declared length runs past the
buffer". There is no explicit end-of-log marker.

Note the asymmetry, which is intentional and matches LevelDB's spirit: a bad _frame_
(length/CRC) truncates the log silently, but a structurally invalid _payload_ behind a
**valid** CRC is treated as a bug/real corruption and fails loudly. `DecodeWalPayload`
is strict — unknown type, truncated fields, and `offset + value_len != payload.size()`
(a trailing-garbage check) all produce `Corruption`.

`Recovery::ReplayWal` (`src/storage/recovery/recovery.cpp:12`) is the visitor that
applies records: it tracks `max(sequence)` into `last_sequence_` and calls
`memtable->Put` / `memtable->Delete` with the **record's original sequence**, not a new
one. That is what makes replay idempotent in effect.

## 3.4 Rotation

`StorageEngine::RotateWal` (`storage_engine.cpp:176`) closes the writer,
`std::filesystem::remove`s the file, and reopens the same path. So:

- **No multi-file WAL**, no numbered generations, no log-number-to-SSTable mapping.
- **No WAL size-based rotation** — the WAL is only ever discarded by a flush.
- `remove` failure returns `IOError`; a crash between "SSTable written" and "WAL removed"
  leaves a WAL whose records are already in the SSTable. That is harmless: replay puts
  them back in the MemTable, and the MemTable is consulted before SSTables, so reads
  return the same values. It costs a little duplicate work, not correctness.
- The directory is not fsynced after the removal either.

**Latent hazard** at `MaybeFlush` (`:266`): if `immutable_` were non-null on entry, the
code flushes it, and `FlushImmutable` calls `RotateWal`, deleting a WAL that still
contains the _active_ MemTable's records. Today this branch is unreachable
(`FlushImmutable` always clears `immutable_`, and flushing is synchronous), so it is
dead defensive code — but it becomes a data-loss bug the moment flushing goes
asynchronous.

## 3.5 Crash matrix

| Crash point                                         | Outcome                                                                                 | Why                                                           |
| --------------------------------------------------- | --------------------------------------------------------------------------------------- | ------------------------------------------------------------- |
| Before the WAL write                                | Write is lost, `Put` never returned OK                                                  | Nothing was promised                                          |
| After `write`, before `fsync` (`sync_writes=true`)  | `Put` has not returned yet, so the client was never acked. Data may or may not be there | Ack happens after `Sync()` returns                            |
| `sync_writes=false`, process killed                 | Data survives (kernel page cache)                                                       | `write()` already reached the kernel                          |
| `sync_writes=false`, power loss                     | Unsynced tail is lost                                                                   | Never reached the platter                                     |
| After `fsync`, before `MemTable::Put`               | **Data is safe.** Replay reinserts it                                                   | This is exactly why WAL precedes MemTable                     |
| Mid-flush, partial `.sst` written                   | **DB fails to open** with `Corruption`                                                  | File is written at its final name, no atomic rename — see §12 |
| Mid-flush, `.sst` complete, WAL not yet removed     | Safe; duplicate replay                                                                  | MemTable shadows the SSTable                                  |
| Mid-compaction, output partly written               | **DB fails to open** with `Corruption`                                                  | Same root cause                                               |
| Mid-compaction, output complete, inputs not deleted | Safe; disk space leak                                                                   | Inputs hold the same-or-older versions and are read first     |

## 3.6 Interview questions

- Why does the CRC cover the length field?
- Why is a truncated last record OK but a decode failure fatal?
- Why is `fsync` before the MemTable insert and not after?
- What would group commit buy you, and what would it cost?
- Why is deleting the WAL after flush safe? What must be true first?

---

# 4. SSTable

Files: `include/lsmdb/storage/sstable/sstable_writer.h`,
`src/storage/sstable/sstable_writer.cpp`, `src/storage/sstable/sstable_reader.cpp`.

## 4.1 Layout

```
+-------------------------------------------+ offset 0
| data entries, sorted by key ascending     |
+-------------------------------------------+ index_offset
| sparse index entries                      |
+-------------------------------------------+ bloom_offset
| bloom filter block (absent if disabled)   |
+-------------------------------------------+ file_size - 40
| footer (40 bytes, fixed)                  |
+-------------------------------------------+
```

There is **no header** — only a footer, read by seeking to `size - kSstFooterSize`.
`kSstFooterSize = 4+8+4+8+4+8+4 = 40` (`sstable_writer.h:15`).

**Data entry** (`EncodeEntry`, `sstable_writer.cpp:52`):

```
key_len:u32 LE | key | type:u8 | sequence:u64 LE | value_len:u32 LE | value
```

Note the layout puts `key_len | key` first, which is what lets the sparse index point at
an entry boundary and lets `DecodeEntryAt` compare keys before touching the value.
There is **no prefix compression / shared-key encoding** — each key is stored in full.

**Sparse index entry**: `key_len:u32 | key | data_offset:u64`, emitted for every
`sparse_index_interval`-th entry (default 16, `options.h:24`), by _entry count_ not by
byte count (`sstable_writer.cpp:91–99`).

**Bloom block**: `bits_per_key:u32 | num_hashes:u32 | nbytes:u32 | bits`
(`bloom_filter.cpp:72`). Written only when `bloom_bits_per_key > 0` **and** the table is
non-empty.

**Footer**:

```
magic[4] = "LSM2" | index_offset:u64 | index_size:u32
| bloom_offset:u64 | bloom_size:u32 | entry_count:u64 | crc32:u32
```

The CRC is over the first 36 bytes (everything but itself).

Everything multi-byte is little-endian via `PutFixed32`/`PutFixed64`
(`include/lsmdb/utils/coding.h`), written byte-by-byte rather than by `memcpy` of a
native integer — so the format is genuinely portable and not accidentally
host-endian-dependent.

## 4.2 Creation

`SSTableWriter::Add` (`:65`) just pushes into `std::vector<Entry> entries_`.
`Finish` (`:67`) then:

1. `std::sort` by `(key asc, sequence desc)` — O(n log n).
2. Collapse: keep the first entry per key, i.e. the newest version (`:79–85`).
3. Build the whole file in one `std::string`, emitting a sparse index entry every 16th
   record.
4. Append the index, then the Bloom filter (built over the collapsed keys, tombstones
   included).
5. Append the footer with its CRC.
6. `WriteFile` (`:19`): `open(O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0644)`, a `write()`
   retry loop, `fsync`, `close`.

Three consequences worth naming:

- **The writer is not streaming.** The full entry set _and_ the full serialized file are
  in memory simultaneously — roughly 2× the data size, on top of the MemTable it came
  from.
- **The sort is redundant on both call paths.** `FlushManager::FlushToFile` feeds entries
  from a MemTable iterator (already sorted) and `CompactionManager` feeds them from a
  k-way merge (already sorted), yet `Finish` sorts again. Harmless, but it converts an
  O(n) job into O(n log n).
- **Atomic install (fixed).** `WriteFile` now writes `00000N.sst.tmp`, `fsync`s it, `rename`s
  it into place, and `fsync`s the directory. `rename` within a directory is atomic on POSIX, so
  a reader sees either no file or a complete one, and the four syscalls are exactly the standard
  recipe. Previously the file was created at its final path, so a crash mid-`write` left a short
  `00000N.sst` that the next `Open` rejected — making the whole database unopenable.

## 4.3 Opening, reading, validation

`SSTableReader::Open` (`:17`) → `Load` (`:27`):

1. Read the **entire file** into `data_` (64 KiB chunks).
2. Reject files smaller than the footer.
3. `ParseFooter` (`:69`): check magic `LSM2`; recompute the footer CRC; decode all seven
   fields; bounds-check that `index_offset + index_size` and
   `bloom_offset + bloom_size` fall inside the data region.
4. Deserialize the Bloom filter if present.
5. `ParseIndex` (`:106`): decode every index entry into `std::vector<SstIndexEntry>`.

Validation coverage is the important nuance: **only the footer is checksummed.** There
is no per-entry, per-block, or per-index CRC. So bit rot in the middle of the data region
is _not detected_ — you'd get a wrong value, or a `Corruption` only if the corrupted
length field happens to run past the end (`DecodeEntryAt` bounds-checks every field via
`GetFixed*`/`GetBytes`, which is why it fails safely rather than reading out of bounds).
`docs/sstable_format.md` says "Corrupt magic or CRC ⇒ Corruption", which is true but easy
to over-read as "data corruption is detected". It isn't.

`robustness_test.cpp:20` and `:44` verify the magic and footer-CRC rejections
respectively, and `:68` verifies that a corrupt file makes `StorageEngine::Open` fail.

## 4.4 Naming, versioning, discovery

- Name: `fmt::format("{:06}.sst", next_file_number_++)` → `000001.sst`, `000002.sst`, …
  (`storage_engine.cpp:93`). One global counter shared across levels, so numbers are
  globally increasing and encode creation order.
- Location: `<db>/sstables/L{level}/`. The level is directory-encoded, not stored in the
  file.
- Discovery at `Open`: `directory_iterator` per level dir, filter `.sst`,
  `std::sort` on path (lexicographic — which equals numeric because of zero-padding to 6
  digits), then push in **reverse** so `levels_[L][0]` is the newest.
  `next_file_number_` = `max(stem) + 1`, with a `try/catch` around `std::stoull` that
  silently ignores non-numeric names.
- Six digits caps clean ordering at 999999 files; past that, zero-padding breaks and the
  lexicographic sort would misorder. Not a practical concern at this scale, but it is the
  kind of detail an interviewer likes.

## 4.5 Why immutable?

- A reader needs no locks and no copy: `SSTableReader` holds `data_` and is handed out as
  a `shared_ptr`, so concurrent readers would be safe by construction.
- Crash safety becomes "the file is either complete or ignored", instead of "a partially
  updated page needs undo".
- Writes stay sequential; there is no read-modify-write of a page.
- Caching is trivial — an immutable file's bytes never go stale.
- The cost is exactly compaction: you must rewrite whole files to reclaim superseded
  data, which is where write amplification comes from.

## 4.6 Interview questions

- Why a footer instead of a header?
- What corruption does the current checksumming catch, and what does it miss?
- Why sort by `(key, sequence desc)` and collapse before writing?
- What's the memory cost of `Finish`, and how would you stream it instead?
- Why is writing straight to the final filename unsafe?

---

# 5. Bloom filter

File: `src/storage/bloom/bloom_filter.cpp` (101 lines — read it in full, it's the most
self-contained interesting component in the repo).

## 5.1 Simple explanation

A Bloom filter answers "have I definitely _not_ seen this key?" It is a bit array. To
insert, hash the key several ways and set those bits. To query, hash the same ways and
check those bits: if any is 0 the key was definitely never inserted; if all are 1 it was
_probably_ inserted — some other combination of keys may have set exactly those bits.
False positives cost a wasted lookup; false negatives are impossible, which is what makes
it safe to use as a skip-this-file gate.

## 5.2 The exact implementation

**Two base hashes, then double hashing** (`Hash`, `:18`):

```cpp
// h1: textbook 64-bit FNV-1a
uint64_t a = 14695981039346656037ull;
for (unsigned char c : key) { a ^= c; a *= 1099511628211ull; }

// h2: a custom multiply-xorshift mix (NOT standard FNV)
uint64_t b = 0xcbf29ce484222325ull;
for (unsigned char c : key) { b ^= (uint64_t)c * 0x100000001b3ull; b ^= (b >> 17); }

*h1 = a;
*h2 = b | 1ull;   // force odd
```

Both loops use the FNV constants, but `h2` is a different construction: it multiplies the
_character_ by the FNV prime and folds in a right-shift-17 avalanche step. Forcing `h2`
odd is the standard trick for keeping the double-hashing stride coprime with the modulus.

**Bit positions** (`Insert` `:41`, `MayContain` `:55`) — Kirsch–Mitzenmacher double
hashing:

```
bit_i = (h1 + i * h2) mod nbits,   for i = 0 .. k-1
```

So only **two** hash computations happen per key regardless of `k`; the remaining `k`
positions are cheap arithmetic. This is exactly what LevelDB does
(`bloom.cc` uses `h + delta` instead, but the idea is identical).

**Sizing** (constructor, `:9`):

```cpp
bits_per_key_ = max(1, bits_per_key);
num_hashes_   = max(1, (int)(0.69 * bits_per_key_));       // k = ln2 * (m/n)
bit_count     = max(64, expected_keys * bits_per_key_);     // m = n * bits_per_key
bits_.assign((bit_count + 7) / 8, 0);
```

`k = ⌊0.69 · bpk⌋` is the truncated optimum `k = ln2 · (m/n)`. The `max(64, …)` floor
prevents a degenerate tiny filter. `m` is rounded **up** to a byte boundary, so the
effective `m` is slightly larger than `n · bpk`.

**Bit array**: `std::vector<uint8_t>`, `bits_[i/8] |= 1 << (i%8)` — LSB-first within each
byte (`SetBit` `:33`, `GetBit` `:37`).

**Serialization**: `bits_per_key | num_hashes | nbytes | bytes`. `Deserialize` (`:81`) is
**fail-open**: on any malformed input it returns a default-constructed filter with an
empty `bits_`, and both `MayContain` (`:56`) and `SSTableReader::Get` (`:157`) treat an
empty filter as "may contain". So a corrupt Bloom block silently degrades to a full scan
rather than reporting corruption. Defensible (the filter is only an optimization) but it
is a silent failure mode.

**No false negatives** is guaranteed by construction: `Insert` and `MayContain` compute
the same positions from the same key, and bits are only ever set, never cleared.
`bloom_test.cpp:10` asserts this over 100 keys.

## 5.3 Derived vs. measured false-positive rate

With `m = n · bpk` and `k = ⌊0.69 · bpk⌋`:

```
FPR ≈ (1 - e^(-k·n/m))^k = (1 - e^(-k/bpk))^k
```

I measured this against the actual implementation (10,000 inserted keys, 100,000 absent
probes):

| bits/key     | k = ⌊0.69·bpk⌋ | Predicted FPR | **Measured FPR** | Bits per 1M keys |
| ------------ | -------------- | ------------- | ---------------- | ---------------- |
| 4            | 2              | 15.5%         | **15.80%**       | 0.5 MB           |
| 8            | 5              | 2.17%         | **2.18%**        | 1.0 MB           |
| 10 (default) | 6              | 0.84%         | **0.85%**        | 1.25 MB          |
| 16           | 11             | 0.047%        | **0.036%**       | 2.0 MB           |

The agreement is essentially exact, which tells you the hash pair behaves like
independent uniform hashes at these scales.

Reading the trade-off: memory is linear in `bits_per_key`, but FPR falls
_exponentially_ — 10 → 16 bits/key is +60% filter memory for ~23× fewer false positives.
The default 10 is the usual sweet spot. Below ~6 bits/key the truncation of `k` starts to
hurt disproportionately (at bpk = 4 you only get k = 2).

One nit: `% nbits` where `nbits` is a multiple of 8 but not a power of two. The comment
"ensure odd for full period" is only strictly true for power-of-two moduli; the modulo is
also slightly biased and costs a hardware division per probe. Masking with a
power-of-two `m`, or LevelDB's `delta = rotate(h, 15)` scheme, would be faster.

## 5.4 Interview questions

- Why can a Bloom filter never produce a false negative here?
- Derive `k = ln2 · m/n`.
- Why only two real hashes for `k` probes?
- What happens if the Bloom block is corrupted?
- Why are tombstone keys included in the filter? (Because a delete must be findable —
  otherwise the filter would let a `Get` skip past a tombstone to an older value.)

---

# 6. Sparse index

Built in `SSTableWriter::Finish` (`sstable_writer.cpp:91`), consumed by
`SSTableReader::Get` (`:167`) and `SSTableReader::Iterator::Seek` (`:204`).

## 6.1 What is indexed

Every `sparse_index_interval`-th entry (default 16) **after collapsing to one version per
key**. Stored as `{key, byte offset of that entry}`. So for a 16,000-entry table the index
has 1,000 entries — roughly 1/16th of the keys, and none of the values.

"Sparse" is the whole point: a dense index (offset per key) would cost as much as the data
and defeat the purpose. The interval is the knob that trades index size against the
post-seek scan length.

Because the writer emits index entries in the same ascending pass that writes the data,
the index vector is sorted by construction — no separate sort needed.

## 6.2 Lookup

**Binary search**, via `std::upper_bound` with a custom comparator, then step back one:

```cpp
auto it = std::upper_bound(index_.begin(), index_.end(), key,
    [](std::string_view k, const SstIndexEntry& e) { return k < e.key; });
if (it != index_.begin()) --it;
start = it->offset;
```

`upper_bound` finds the first index key strictly greater than the target; decrementing
gives the last index key `<= target`, i.e. the start of the interval that must contain the
key if it exists. The `it != begin()` guard handles a target smaller than every index key
(scan from offset 0).

Then a **linear forward scan** decoding entries one at a time
(`DecodeEntryAt`), stopping on:

- `e.key == key` → found, return the entry (which may be a tombstone);
- `e.key > key` → the key cannot exist further on, return `nullopt` (this early exit is
  what bounds the scan);
- `off >= data_end` → end of the data region.

So the search is two-phase: O(log(n/16)) comparisons to locate the interval, then at most
~16 entry decodes. A linear search over the index would be O(n/16) — for a 1M-key table
that's 62,500 string compares instead of 16.

## 6.3 Complete `GET key` flow through one SSTable

```
Get("k42")
  │
  ├─ 1. Bloom: h1,h2 = Hash("k42"); check bits (h1 + i·h2) % m for i<k
  │      any bit == 0 ────────────────────────────► return NotFound   (~0.85% of misses
  │                                                                    slip through)
  │      all bits == 1 → "maybe"
  │
  ├─ 2. Sparse index: upper_bound over 1/16 of the keys, step back one
  │      → byte offset of the interval start, e.g. 4096
  │
  ├─ 3. Scan from 4096: decode key_len|key first, compare, skip value if no match
  │      ≤ 16 iterations; bail out early if decoded key > "k42"
  │
  └─ 4. Found entry → type == kDelete ? NotFound : value
```

Division of labour: the Bloom filter eliminates _whole files_ for absent keys; the sparse
index eliminates _most of a file_ for present keys. They are complementary — the Bloom
filter does nothing for a key that is present, and the index does nothing to save you from
opening a file that doesn't contain the key.

Ordering matters: Bloom first, because it is O(1) arithmetic on data already in cache,
while the index search costs `log` string comparisons.

## 6.4 On-disk representation and its limits

The index lives in its own region between the data and the Bloom block, located by
`index_offset`/`index_size` in the footer, and is fully parsed into
`std::vector<SstIndexEntry>` at `Open` — so it is a RAM structure at query time, never
re-read from disk.

Two limits worth stating: the index has no notion of blocks (see §7), and the footer
carries no first/last key, so a caller cannot cheaply ask "could this file contain key
X?" without consulting the Bloom filter.

## 6.5 Interview questions

- Why `upper_bound` then decrement, instead of `lower_bound`?
- What does `sparse_index_interval` trade off in both directions?
- Why is the index parsed eagerly at `Open` rather than lazily?
- Bloom filter or index first, and why?

---

# 7. Data blocks

## 7.1 Verdict: **DOCUMENTED BUT NOT IMPLEMENTED**

There is no block abstraction in this codebase. Specifically:

- `Options::block_restart_interval` (`include/lsmdb/options.h:27`, commented "Restart
  interval inside SSTable data blocks") is **never read anywhere**. Grep the repo: it
  appears exactly once, at its declaration.
- There is no `Block`, `BlockBuilder`, `BlockHandle`, or `BlockReader` class.
- There are no restart points, no prefix/delta key compression, and no per-block
  checksum or per-block length.
- The footer has no `data_block_size` or block count.

What actually exists is a **flat, unframed byte run** of variable-length entries from
offset 0 to `index_offset`, walked by `DecodeEntryAt`
(`sstable_reader.cpp:127`). The sparse index points into the middle of this run at
arbitrary entry boundaries. So the closest thing to a "block" is _the span between two
sparse-index entries_ — 16 entries, variable byte length, with no header and no checksum.

Where the docs overstate: `docs/sstable_format.md` and the README both describe the read
path as "Bloom → sparse index → **block**", and `docs/architecture.md` line 53 says the
same. Read "block" there as "index interval".

## 7.2 What is actually implemented

| Question                         | Answer                                                               |
| -------------------------------- | -------------------------------------------------------------------- |
| Block size                       | N/A — no fixed-size blocks. Effective granularity = 16 entries       |
| Record layout                    | `key_len:u32 \| key \| type:u8 \| seq:u64 \| value_len:u32 \| value` |
| Encoding                         | Fixed-width little-endian, full keys, no compression                 |
| Offset handling                  | Absolute `uint64` byte offsets from file start, in the sparse index  |
| Search within an interval        | **Sequential scan** with early exit on `key > target`                |
| Binary search within an interval | No — impossible, entries are variable-length with no offset array    |
| Boundaries                       | Implicit: `[index_i.offset, index_{i+1}.offset)`                     |
| Deserialization                  | `DecodeEntryAt`, bounds-checked field by field                       |
| Checksums                        | None below the footer                                                |
| Memory                           | The whole file is held in `SSTableReader::data_`                     |

## 7.3 Why blocks exist in real engines (and what their absence costs here)

Real engines use blocks because the disk has a minimum useful transfer unit. A 4 KiB
block is the unit you read, checksum, cache, and compress:

- **I/O granularity** — read 4 KiB, not the whole file.
- **Cache granularity** — an LRU block cache holds hot blocks, not whole files.
- **Checksum granularity** — verify 4 KiB on read; detect bit rot before returning data.
- **Compression granularity** — Snappy/LZ4 compress a block at a time.
- **Restart points** — within a block, keys are delta-encoded against the previous key
  and every Nth key restarts with a full key, enabling binary search _inside_ the block.

Because `lsmdb` loads whole files into RAM, it doesn't currently _need_ I/O or cache
granularity — but it pays for that by making memory usage equal to database size, and it
forgoes data checksums and compression entirely. Introducing blocks is the natural
prerequisite for the "Block cache" and "Compression" items in the README's future-work
list.

---

# 8. Compaction

File: `src/storage/compaction/compaction_manager.cpp` (123 lines), driven by
`StorageEngine::MaybeCompactLevels` (`storage_engine.cpp:243`).

## 8.1 What the README claims vs. what the code does

README: _"Size-tiered compaction across L0 / L1 / L2."_

Verdict: **PARTIAL.** There are three levels and merges do promote L0→L1→L2, but it is
not size-tiered in the Cassandra/ScyllaDB sense. Real size-tiered compaction groups files
into _tiers of similar size_ and compacts a tier. Here the trigger is purely a **file
count** per level, and when it fires **every file in that level** is merged regardless of
size.

Precisely:

| Aspect                       | Implementation                                                                                   |
| ---------------------------- | ------------------------------------------------------------------------------------------------ |
| Trigger                      | `level_tables->size() >= options_.size_tiered_threshold` (default 4)                             |
| When checked                 | `MaybeCompactLevels`, called at the end of every `FlushImmutable`, and by the public `Compact()` |
| Levels checked               | `for (level = 0; level < max_level; ++level)` — so **L0 and L1 only**                            |
| Files selected               | **All** files in the level. No size bucketing, no overlap analysis, no "pick the oldest N"       |
| Output                       | Exactly **one** file, in `L{min(level+1, max_level)}`                                            |
| Inputs from the target level | **Not included** — the output is simply prepended to the next level                              |
| Level size limits            | None                                                                                             |
| Key ranges                   | Overlap freely at every level, including L1 and L2                                               |
| Sync/async                   | Fully **synchronous**, on the calling thread, inside `Put`                                       |
| Background threads           | None                                                                                             |

Two direct consequences: **L2 never compacts** (the loop stops before `max_level`), so it
accumulates files forever; and because each compaction emits a single file, L1/L2 files
grow without bound.

## 8.2 The algorithm, step by step

`CompactionManager::MaybeCompact` (`:35`):

1. Reset `last_stats_`. If `level_tables` is null or below threshold, return an empty
   `shared_ptr` (the "no work" signal).
2. Copy the level's readers and `std::reverse` them, so index 0 is the **oldest** file.
3. For each input, create an `SSTableReader::Iterator`, `SeekToFirst()`, and if valid push
   `HeapItem{entry, table_index, &iterator}` into a `std::priority_queue`.
4. Drain the heap. For each popped item, if its key differs from `last_key`:
   - if `type == kPut`, `writer.Add(entry)`;
   - if it's a tombstone, **emit nothing** (see the bug below);
   - record `last_key`.
     Then advance that item's child iterator and re-push if still valid.
5. `create_directories` for `sstables/L{out_level}`, allocate
   `{:06}.sst` from the shared `next_file_number_`, `writer.Finish(path)`.
6. `SSTableReader::Open` the new file.
7. `std::filesystem::remove` every input file (errors swallowed into an ignored
   `error_code`), `level_tables->clear()`, log, and return the new reader.

The caller then prepends the returned reader to `levels_[out_level]`
(`storage_engine.cpp:251–256`).

Heap ordering (`HeapCompare`, `:20`) is a min-heap on `(key asc, sequence desc,
table_index asc)`.

## 8.3 Duplicate resolution

Because the heap pops all copies of a key consecutively in `(sequence desc)` order, the
**first** pop for a key is the newest version, and the `top.entry.key != last_key` guard
means every later copy is skipped. That's a clean, allocation-free way to keep newest-wins
without a separate dedup pass.

## 8.4 Atomicity and failure handling

There is none beyond ordering. No temp file, no rename, no MANIFEST, no directory fsync.
The ordering (write output → open output → delete inputs) is the only safety mechanism,
and it makes crash-after-output-before-delete benign, as analyzed in §3.5.

Failures return a `Status` up through `Put`, which means **a compaction error surfaces as
a failed `Put`** even though the user's write already succeeded and is durable in the WAL.

Two code-quality notes:

- `HeapItem` stores a raw `SSTableReader::Iterator*` into the `iters` vector. This is only
  safe because of `iters.reserve(inputs.size())` at line 52 — remove that one line and
  every stored pointer dangles on the first reallocation. Fragile by design.
- `std::filesystem::remove(t->path(), ec)` ignores `ec`, so undeletable inputs leak
  silently while the in-memory level is cleared.

## 8.5 ✅ FIXED (was a verified bug): unsafe tombstone dropping resurrected deleted keys

**Current behaviour.** A tombstone is emitted into the output unless
`NoOlderVersionBelow(levels, level + 1, key)` confirms that no level deeper than the inputs
can still hold that key. Because every reader is already resident with its Bloom filter
loaded, the check costs one Bloom probe per deeper file and short-circuits on the first hit.
`CompactionStats` now reports `tombstones_dropped` and `tombstones_kept`, and the log line
includes both. Two tests pin the behaviour from both directions:
"Compaction does not resurrect a deleted key" and "Tombstone is discarded once nothing below
it survives" (`tests/compaction_test.cpp`).

Note the probe starts at `level + 1`, not the output level: the inputs are exactly one level,
the output lands below them, and files _already_ in the output level are not inputs — so they
are precisely what can still hide an older value. When there is no deeper level, dropping is
unconditionally safe.

**The original bug, for context**, since the reasoning is the instructive part. The code
dropped tombstones unconditionally, with this justification:

> _"Tombstones are dropped during compaction (size-tiered full merge of selected set —
> safe because all overlapping files for these keys in this level are inputs)."_

The reasoning only covers **this level**. It ignores older versions of the same key
sitting in _deeper_ levels, which are not inputs. A tombstone is the only thing shadowing
them; delete it and the old value becomes visible again.

Reproduced against `build/src/liblsmdb.a` with `size_tiered_threshold = 2`:

```
Put A=1, Flush          → L0/000001.sst
Put B=1, Flush          → L0/000002.sst, L0 hits 2 → compacted to L1/000003.sst
Delete A, Flush         → L0/000004.sst  (tombstone)
    Get("A") = <NotFound>                     ✅ correct
Put C=1, Flush          → L0/000005.sst, L0 hits 2 → compacted to L1/000006.sst
                          (tombstone for A dropped; A=1 still lives in L1/000003.sst)
                          L1 now hits 2 → compacted to L2/000007.sst, which emits A=1
    Get("A") = 1                              ❌ deleted key is back
    scan     = A=1 B=1 C=1                    ❌ and it's in range scans too
```

The tests at the time didn't catch it: `compaction_test.cpp` and `integration_test.cpp` both
deleted a key and then compacted in a state where the tombstone's file was the _only_ L0
file, so the threshold wasn't met and the tombstone was never dropped. That is the general
lesson worth carrying: those tests exercised the code path's _name_ but never its dangerous
state.

The rule (LevelDB's) is that a tombstone may only be dropped when nothing reachable below it
can still expose the key, and no live snapshot needs it. Since this engine has no snapshots,
the deeper-level check alone is sufficient.

## 8.6 Theory vs. this implementation

| LSM theory                                                                | This implementation                                     |
| ------------------------------------------------------------------------- | ------------------------------------------------------- |
| Tiered compaction groups runs of similar size                             | Trigger is file **count**; all files in the level merge |
| Leveled compaction keeps non-overlapping files per level with size ratios | No size ratios, no non-overlap invariant                |
| Compaction picks inputs from level L **and** overlapping files from L+1   | Only level L; output is prepended to L+1                |
| Tombstones dropped only when provably safe                                | Dropped always — **bug**, §8.5                          |
| Compaction runs in background threads with write stalls/throttling        | Synchronous, inline in `Put`                            |
| Deepest level is compacted to reclaim space                               | `max_level` is never compacted                          |
| Files carry key ranges for pruning                                        | No key range in the footer                              |
| Installs via MANIFEST edit + atomic rename                                | Direct file creation, no manifest                       |

## 8.7 Interview questions

- When is it safe to drop a tombstone? (Then explain why this code gets it wrong — owning
  a known bug in your own project reads as strength, not weakness.)
- Size-tiered vs. leveled: which amplification does each optimize?
- Why merge oldest-to-newest and rely on sequence order?
- Why does compaction failure surface as a `Put` failure, and how would you decouple them?
- What breaks first as L2 grows unbounded?

---

# 9. K-way merge / iterators

Files: `include/lsmdb/storage/iterator/merging_iterator.h`,
`src/storage/iterator/merging_iterator.cpp`, plus `include/lsmdb/iterator.h` for the
public interface.

## 9.1 Structure

`Iterator` is the public pure-virtual interface (`Valid`, `SeekToFirst`, `Seek`, `Next`,
`key`, `value`, `status`). `InternalIterator` is the internal variant that additionally
exposes `entry()` — the full `Entry` including sequence and type — because merging needs
version information that the public interface deliberately hides.

Two adapters make heterogeneous sources uniform:

- `MemTableInternalIterator` wraps `MemTable::Iterator` (`status()` is always OK — a
  memory walk can't fail).
- `SSTableInternalIterator` wraps `SSTableReader::Iterator` (`status()` forwards decode
  errors).

`StorageEngine::NewIterator` (`storage_engine.cpp:404`) assembles children in read
priority order: active MemTable, immutable MemTable if present, then every SSTable across
all levels newest-first.

## 9.2 The merge

A `std::priority_queue<HeapNode, vector<HeapNode>, HeapOrder>` — a binary min-heap holding
**at most one entry per child** (`merging_iterator.h:96`). `HeapNode` is
`{Entry entry, size_t child_index}`.

`HeapOrder` (`:78`) makes the top the smallest by `(key asc, sequence desc,
child_index asc)`. The tie-break chain matters: same key → higher sequence first; same key
_and_ sequence → lower child index first, and since children are built in read-priority
order, that means the higher-priority source wins.

- `RebuildHeap(target)` (`:26`): clear the heap, `Seek(target)` (or `SeekToFirst()`) every
  child, push each valid head. Any child error propagates into `status_` and invalidates
  the iterator.
- `FindNextVisible` (`:86`): look at the top; if `end_` is set and `key >= end_`, stop; if
  the entry is a tombstone, skip the whole key and continue; otherwise it's the answer.
  **This is where deletes are hidden from scans.**
- `AdvancePastCurrentKey` (`:68`): while the top has the current key, pop it, `Next()` its
  child, and re-push if still valid. This correctly handles a _single_ child holding
  multiple versions of a key — which a MemTable does, since overwrites append versions —
  because the loop re-checks the top after each re-push.
- `Next()` = `AdvancePastCurrentKey()` then `FindNextVisible()`.
- Range bounds: `start_` is applied by seeking children to it; `end_` is checked
  exclusively (`key >= end_` ends the scan), so the range is `[start, end)`.
  `iterator_test.cpp:46` pins this down: `NewIterator("b","d")` over `{a,b,c(deleted),d}`
  yields exactly `{b}`.

Dead code: the private `InRange()` (`:16`) is never called — `FindNextVisible` does its
own `end_` check.

## 9.3 Worked example

Three sources (as in the prompt), all as SSTables, with `child_index` 0/1/2 and sequences
that make source C newest for its keys:

```
child 0 (A): A C E G
child 1 (B): B C D F
child 2 (C): A D H
```

Initial heap after `SeekToFirst` on all three — one head per child:

```
heap: [A(c0), A(c2), B(c1)]        top = A (tie on key; sequence/child_index breaks it)
```

| Step | Top | Action                                                                             | Output | Heap after          |
| ---- | --- | ---------------------------------------------------------------------------------- | ------ | ------------------- |
| 1    | A   | emit A; `AdvancePastCurrentKey` pops **both** A(c0) and A(c2), advances c0→C, c2→D | **A**  | B(c1), C(c0), D(c2) |
| 2    | B   | emit B; advance c1→C                                                               | **B**  | C(c0), C(c1), D(c2) |
| 3    | C   | emit C; pop C(c0) and C(c1), advance c0→E, c1→D                                    | **C**  | D(c1), D(c2), E(c0) |
| 4    | D   | emit D; pop D(c1), D(c2), advance c1→F, c2→H                                       | **D**  | E(c0), F(c1), H(c2) |
| 5    | E   | emit E; advance c0→G                                                               | **E**  | F(c1), G(c0), H(c2) |
| 6    | F   | emit F; c1 exhausted                                                               | **F**  | G(c0), H(c2)        |
| 7    | G   | emit G; c0 exhausted                                                               | **G**  | H(c2)               |
| 8    | H   | emit H; c2 exhausted                                                               | **H**  | empty               |

Result: `A B C D E F G H` — each key once, from its highest-priority source. If any winner
had been a tombstone, `FindNextVisible` would have skipped that key entirely and moved on.

## 9.4 Complexity

Let `K` = number of children, `N` = entries scanned, `n` = entries per source.

| Operation                    | Time                                          | Notes                                      |
| ---------------------------- | --------------------------------------------- | ------------------------------------------ |
| Construction / `SeekToFirst` | O(K log K) plus K seeks                       | An SSTable seek is O(log(n/16) + 16)       |
| `Seek(key)`                  | same — **rebuilds the whole heap**            | No incremental reseek                      |
| `Next()`                     | O(d · log K), d = duplicate copies of the key | Amortized O(log K)                         |
| Full scan                    | **O(N log K)**                                | Optimal for comparison-based k-way merge   |
| Space                        | O(K) heap + O(K) children                     | Plus each `SSTableReader`'s in-RAM `data_` |

Note `HeapNode` stores an `Entry` **by value** (two `std::string`s), so every push/pop
copies key and value. LevelDB keeps `Slice`s into a pinned block instead. This is the
merge path's main constant-factor cost, and it applies to compaction too.

## 9.5 Snapshot semantics (or the lack of them)

The iterator holds raw pointers to the live MemTable and `shared_ptr`s to readers, and
does **not** pin a sequence number. Mutating the DB while iterating — especially a `Put`
that triggers a flush and replaces `memtable_` — leaves `MemTableInternalIterator`
pointing at a freed table. There is no snapshot isolation and no protection against this;
it is a "don't do that" contract, unenforced and untested.

## 9.6 Interview questions

- Why a heap instead of merging pairwise?
- Why is `O(N log K)` optimal here?
- How are multiple versions of one key inside a _single_ child handled?
- Where are tombstones filtered on the scan path, and why not in the child iterators?
- What happens if someone writes during a scan?

---

# 10. Key versioning / MVCC-like behavior

## 10.1 What exists

**Sequence numbers.** `using SequenceNumber = uint64_t` (`include/lsmdb/entry.h:13`), and
every `Entry` carries one alongside `ValueType`:

```cpp
struct Entry {
  std::string key;
  std::string value;
  SequenceNumber sequence{0};
  ValueType type{kPut};   // kPut = 1, kDelete = 2
};
```

The counter is `StorageEngine::last_sequence_`, incremented once per `Put`/`Delete`
(`storage_engine.cpp:303`, `:326`). It is written into the WAL record and into every
SSTable entry, so version information is fully persisted.

Four mechanisms cooperate to answer "which value is newer":

1. **In the MemTable** — comparator `(key asc, sequence desc)`, so the newest version of a
   key is the first node reached.
2. **Within an SSTable** — the writer sorts by `(key asc, sequence desc)` and _collapses_
   to one entry per key, so a single SSTable holds at most one version of a key. The
   sequence survives in the file but is no longer needed for intra-file resolution.
3. **Across files** — file _ordering_ decides: `levels_[L]` is newest-first and levels are
   consulted L0 → L1 → L2, so `Get` returns the first hit
   (`storage_engine.cpp:363–376`). This is ordering-based, not sequence-comparison-based.
4. **During merges** — the heap comparators in both `MergingIterator` and
   `CompactionManager` use `sequence` descending as the primary tie-break, falling back to
   source index.

## 10.2 Worked resolution: `B → old`, then `B → new`

```
Put("B","old")   seq=7  → MemTable node B(seq7,"old")
Put("B","new")   seq=9  → MemTable node B(seq9,"new")  inserted BEFORE B(seq7)
```

- `Get("B")`: `FindGreaterOrEqual("B")` returns the first node with key ≥ "B" = `B(seq9)`
  → `"new"`. ✅
- Flush: the writer sorts and collapses, so the SSTable stores only `B(seq9,"new")`;
  `B(seq7)` is discarded and never reaches disk.
- If instead they were flushed into _separate_ SSTables, the file holding seq 9 is newer,
  so it sits earlier in `levels_[0]` and `Get` finds it first. ✅
- During compaction, both copies enter the heap; `(key, sequence desc)` pops seq 9 first,
  `last_key` suppresses seq 7. ✅

## 10.3 Is this MVCC? No.

MVCC requires readers to pin a version and see a consistent snapshot. This engine has
none of that:

- No `Snapshot` object, no `GetSnapshot()`, no read sequence parameter. `Get(key)` always
  reads the latest.
- No sequence filtering on the read path — nothing anywhere compares an entry's sequence
  against a reader's sequence.
- Old versions are collapsed away at flush time, so they could not be served even if you
  asked.
- Iterators don't pin a sequence (§9.5).

Sequence numbers here exist purely for **write ordering and conflict resolution during
merges** — the substrate MVCC would be built on, not MVCC itself. Say it that way in an
interview; claiming MVCC would not survive a follow-up question.

## 10.4 ✅ FIXED (was a verified bug): sequence numbers were not recovered from SSTables

**Current behaviour.** `SstFooter` carries `max_sequence` (the largest sequence in that file,
computed in `SSTableWriter::Finish` after collapsing duplicates), and `LoadSSTables` folds it
in with `last_sequence_ = max(last_sequence_, reader->max_sequence())`. Combined with WAL
replay, the counter is now restored from whichever source is authoritative. Adding the field
changed `kSstFooterSize`, so the format magic moved from `LSM1` to `LSM2`; because the footer
is located by seeking backwards from EOF, `LSM1` files are not readable.

The tie-break was the other half of the fix. Inputs are no longer reversed — they stay in read
order (newest first) — and `HeapCompare` resolves an equal `(key, sequence)` toward the lower
`table_index`, which is now the newer file. Test: "Sequence numbers survive a flush and
reopen" (`tests/recovery_test.cpp`).

**The original bug, for context.** `Open` restored `last_sequence_` **only** from WAL replay
(`Recovery::ReplayWal` tracks `max(record.sequence)`). `LoadSSTables` read the footer and index
of every file but never looked at sequence numbers, and `SstFooter` had no field to look at.

Since a flush **deletes the WAL**, reopening a database whose data was entirely in SSTables
started the counter at **0**, handing out sequence numbers already in use on disk.
Newly written data then tied with older data, and the tie-break in
`CompactionManager::HeapCompare` resolved ties by `table_index ascending` — and because inputs
were reversed to oldest-first, **the oldest file won the tie**. The comment just above it
claimed "Merge oldest→newest so newer tables win via sequence", but on a tie it did the
opposite. Two defects lining up: a counter that could repeat, and a tie-break that preferred
stale data. Either alone was survivable; together they silently lost writes.

Reproduced against `build/src/liblsmdb.a` with `size_tiered_threshold = 2`:

```
Put A=v1, Flush                → last_sequence = 1, WAL deleted, L0/000001.sst holds A@1
Close, reopen                  → last_sequence = 0   ❌ should be ≥ 1
Put A=v2  (gets seq 1 again)
Flush                          → L0/000002.sst holds A@1 = "v2"
                                 L0 hits 2 → auto-compaction merges [000001, 000002]
                                 tie on (key=A, seq=1) → lower table_index (the OLDER
                                 file) wins → emits A="v1"
Get("A") = v1                  ❌ the overwrite was silently lost
```

A `MANIFEST` would still be the better long-term answer, since it would persist
`last_sequence` alongside the file set atomically instead of deriving it by scanning every
file. The footer field is the cheap correct fix; the MANIFEST is the right architecture.

## 10.5 Interview questions

- Where is a version comparison actually performed, and where does file ordering substitute
  for it?
- Why does a single SSTable never hold two versions of a key?
- What would you have to add to support snapshot reads?
- Why must `last_sequence` be persisted, and what breaks when it isn't?

---

# 11. Delete / tombstones

**DELETE IS IMPLEMENTED**, end to end.

| Stage          | Mechanism                                                           | Location                         |
| -------------- | ------------------------------------------------------------------- | -------------------------------- |
| API            | `Status Delete(std::string_view key)`                               | `storage_engine.cpp:318`         |
| Representation | `ValueType::kDelete` on an `Entry` with an **empty value**          | `entry.h:8`                      |
| Helper         | `Entry::IsTombstone()`                                              | `entry.h:21`                     |
| WAL            | `WalRecordType::kDelete`, same framing, `value_len = 0`             | `wal.h:16`                       |
| MemTable       | `MemTable::Delete` inserts a **new node**, not a removal            | `memtable.cpp:107`               |
| Read (memory)  | `MemTable::GetValue` maps tombstone → `NotFound`                    | `memtable.cpp:160`               |
| Read (engine)  | `Get` maps tombstone → `NotFound` at both memory and SSTable stages | `storage_engine.cpp:357`, `:370` |
| SSTable        | `type:u8` byte per entry; tombstones are written and Bloom-indexed  | `sstable_writer.cpp:55`          |
| Scans          | `MergingIterator::FindNextVisible` skips the whole key              | `merging_iterator.cpp:94`        |
| Recovery       | Replay calls `memtable->Delete(key, seq)`                           | `recovery.cpp:26`                |
| Compaction     | Tombstone reached first ⇒ **nothing emitted**                       | `compaction_manager.cpp:73–79`   |

Key idea: a delete is a _write_. It cannot be an in-place removal because the value it must
hide may live in an immutable file. So the tombstone must travel the same path as a put and
must be _findable_ — which is why tombstone keys are inserted into the Bloom filter
(otherwise a filter miss would let `Get` fall through to an older file and resurrect the
value).

**Physical removal** happens during compaction, and this is exactly where the §8.5 bug
lives: the tombstone is dropped as soon as it participates in _any_ compaction, without
checking deeper levels. So the answer to "when are tombstones physically removed" is "too
early".

A design note visible in the code: a `Delete` of a never-existing key still costs a WAL
record and a MemTable node. There is no existence check, and there shouldn't be — checking
would require a read, defeating the write-optimized design.

Interview questions: Why can't delete just remove the key? Why must tombstones be in the
Bloom filter? Why do tombstones cause _space_ amplification, and what is a "tombstone
storm" in a range scan? When is it safe to drop one?

---

# 12. Crash recovery

Entry point: `StorageEngine::Open` (`storage_engine.cpp:192`); replay in
`src/storage/recovery/recovery.cpp`.

## 12.1 The algorithm

1. **Validate options.** Empty `db_path`, `write_buffer_size == 0`,
   `size_tiered_threshold < 2`, `max_level < 0` → `InvalidArgument`. Also honours
   `create_if_missing` and `error_if_exists`.
2. **`EnsureDirectoryLayout`** — create `wal/`, `sstables/L0..Lmax/`, `metadata/`, `logs/`.
   Idempotent.
3. **`LoadSSTables`** — discover, order, and _fully validate_ every `.sst` file per level
   (details in §4.4). Any corrupt file fails the whole `Open` with `Corruption`.
   `next_file_number_` is restored as `max(stem) + 1`.
4. **`RecoverFromWal`** → `Recovery::ReplayWal` — replay `wal/000001.wal` into the fresh
   active MemTable, in **file order** (which is sequence order, since the WAL is
   append-only), tracking `max(sequence)`.
5. **`OpenWalWriter`** — reopen the same WAL path in append mode. Note it is _not_
   truncated: replayed records stay on disk and will be replayed again on the next open,
   until a flush deletes the file.
6. `open_ = true`, log `(seq, sstable count)`.

Ordering rationale: SSTables are loaded before WAL replay so that a key present in both is
served from the MemTable, which holds the newer version by definition.

## 12.2 Malformed and incomplete records

Covered in §3.3. Summary: incomplete trailing record → stop silently; CRC mismatch → stop
silently; valid CRC but undecodable payload → `Corruption`, `Open` fails.
`wal_test.cpp:60` verifies that appending junk after a good record still recovers the good
record.

## 12.3 Complexity

| Phase              | Cost                                                                   |
| ------------------ | ---------------------------------------------------------------------- |
| Directory scan     | O(F) files, one `stat`+`open` each                                     |
| SSTable load       | **O(total bytes of all SSTables)** — every file is read fully into RAM |
| Footer/index parse | O(index entries) per file                                              |
| WAL read           | O(WAL bytes)                                                           |
| WAL apply          | O(R log R) for R records (skip-list inserts)                           |
| Peak memory        | Entire on-disk data set + replayed MemTable                            |

Step 3 dominates. The benchmark's "recovery: 17.1 ms for 20k keys" is measuring mostly WAL
replay, because at the default 4 MiB `write_buffer_size` those 20k tiny keys never flush —
so it does **not** measure the expensive path.

## 12.4 What survives a crash

| Situation                                                | Result                                                                                                                                      |
| -------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| Unflushed MemTable                                       | Rebuilt from the WAL. With `sync_writes=true`, every acked write returns                                                                    |
| `sync_writes=false` + power loss                         | Unsynced tail lost. Prefix consistency preserved (replay stops at the first bad frame)                                                      |
| Crash mid-flush, partial file                            | Safe: the partial file is a `.tmp` that was never renamed, so recovery ignores and deletes it. `recovery_test.cpp` asserts this             |
| Crash mid-flush, `.sst` complete, WAL still present      | Safe: duplicate replay, MemTable shadows the file                                                                                           |
| Crash mid-compaction, partial output                     | Same as partial flush: the `.tmp` is discarded and the inputs are still in place                                                            |
| Crash mid-compaction, output written, inputs not deleted | Safe: data duplicated, reads still correct (inputs are read first and hold the same-or-newer versions), disk space leaked                   |
| Crash after a flush deleted the WAL                      | Safe: data is in the SSTable and `last_sequence_` is restored from the footer (§10.4)                                                       |
| A genuinely corrupt `.sst` (bit rot, external damage)    | **`Open` fails with `Corruption` — the database is unopenable.** No quarantine, no skip-and-continue. `robustness_test.cpp:68` asserts this |

## 12.5 Missing durability machinery

- **MANIFEST / version metadata: NOT IMPLEMENTED.** `metadata/` is created and
  `status_engine_test.cpp:50` asserts it exists, but nothing is ever written to it. State
  is reconstructed by scanning directories, so there is still no atomic multi-file transition;
  `last_sequence` is now derived from SSTable footers rather than persisted directly.
- **Atomic rename: IMPLEMENTED.** `SSTableWriter::Finish` writes to `<name>.sst.tmp`, `fsync`s
  the file, `rename`s it into place, then `fsync`s the parent directory. Both flush and
  compaction go through this path. `LoadSSTables` deletes any `.tmp` a crash left behind.
- **Directory fsync: PARTIAL.** `SyncDirectory` (`src/utils/file_util.cpp`) is called after an
  SSTable install and after compaction deletes its inputs. The WAL path does not yet sync its
  directory after rotation — harmless, since a resurrected WAL only causes redundant replay.
- **File locking: NOT IMPLEMENTED.** No `LOCK` file, no `flock`. Two processes can open the
  same database and corrupt it.
- **No quarantine of corrupt files** and no `paranoid_checks`/`ignore_corruption` option.

## 12.6 Interview questions

- Walk me through recovery after `kill -9`. After a power cut.
- Why are SSTables loaded before the WAL is replayed?
- Why does a crash mid-flush brick the database, and what's the one-line-ish fix?
- What does a MANIFEST give you that directory scanning can't?
- Is replay idempotent? Why?

---

# 13. Concurrency / threading

## 13.1 Verdict: **NOT IMPLEMENTED — the engine is strictly single-threaded**

A repo-wide grep for `std::mutex`, `std::thread`, `std::atomic`, `shared_mutex`,
`condition_variable`, `lock_guard`, `unique_lock`, `jthread`, `async` returns hits in
exactly one place: `src/utils/logger.cpp` (three `lock_guard`s) and
`include/lsmdb/utils/logger.h` (one `std::mutex`). Those protect log output only.

So:

| Feature                       | Status                                                                                                                                                           |
| ----------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Background flush thread       | No — `FlushImmutable` runs inline inside `Put`                                                                                                                   |
| Background compaction thread  | No — `MaybeCompactLevels` runs inline at the end of every flush                                                                                                  |
| Locks / mutexes on data       | No                                                                                                                                                               |
| Atomics                       | No                                                                                                                                                               |
| Thread-safe queues            | No                                                                                                                                                               |
| Concurrent readers            | Unsafe — `Get` is `const` but `SSTableReader` mutates `bloom_checks_`/`bloom_rejections_` through `mutable`, and `levels_` can be mutated by a concurrent writer |
| Concurrent writer + reader    | Unsafe — a flush swaps `memtable_` under the reader                                                                                                              |
| Snapshots                     | No                                                                                                                                                               |
| Write batching / group commit | No                                                                                                                                                               |

The `immutable_` MemTable therefore exists as a **structure without its purpose**: its
whole reason for being is to let writes continue into a fresh MemTable while a background
thread flushes the frozen one. Here `MaybeFlush` freezes and flushes in the same call
stack, so `immutable_` is non-null only for the duration of one function. `HasImmutableMemTable()`
essentially always returns false from a caller's perspective. That is why it's marked
**PARTIAL**: the plumbing (the field, the read-path fallback at
`GetFromMemTables`, the extra iterator child) is all there and correct, waiting for a
thread.

The user-visible consequence: **`Put` latency is bimodal.** Most puts are a few
microseconds; the put that trips `write_buffer_size` pays for a full sort, file
serialization, `write`, `fsync`, and possibly one or two whole-level compactions. That is
exactly the p99 tail in the benchmark table, and it's why the write benchmark's p99
(10.49 µs) sits ~2× its p50 (4.75 µs) — with larger buffers the ratio gets much worse.

## 13.2 Compared with LevelDB / RocksDB

| Concern             | LevelDB / RocksDB                                                                                                    | `lsmdb`                                     |
| ------------------- | -------------------------------------------------------------------------------------------------------------------- | ------------------------------------------- |
| Write serialization | A single `mutex_` plus a writer queue; one thread becomes the leader and does a **group commit** for the whole batch | No lock, no batching, one `fsync` per `Put` |
| MemTable            | Lock-free concurrent skip list (RocksDB), atomic pointer publication                                                 | Plain skip list, no atomics                 |
| Flush               | Background thread; writers continue into the new MemTable; write stalls when immutables pile up                      | Inline; the writer _is_ the flusher         |
| Compaction          | Dedicated thread pool, multiple concurrent jobs, rate limiter, level-based scoring                                   | Inline, one at a time, unthrottled          |
| Reads               | Take a reference-counted `Version`, so the file set can't change underfoot                                           | Raw access to `levels_`; no versioning      |
| Snapshots           | Sequence-pinned, released explicitly                                                                                 | None                                        |
| File deletion       | Deferred until no `Version` references the file                                                                      | Immediate `remove`                          |
| Statistics          | Atomic counters                                                                                                      | Plain `mutable uint64_t`                    |

The honest framing for an interview: _"Single-threaded by design so the data structures and
the LSM invariants are the subject, not the locking. I know exactly which three things need
to change to go concurrent — a `Version` object with reference-counted file sets, an atomic
MemTable handoff, and a background job queue — and the `immutable_` slot is already there
for the second one."\_

---

# 14. File system / storage techniques

## 14.1 What is actually used

| Technique                                    | Used?               | Where                                                                                                                 |
| -------------------------------------------- | ------------------- | --------------------------------------------------------------------------------------------------------------------- |
| POSIX `open`                                 | Yes                 | `wal.cpp:176`, `:233`; `sstable_writer.cpp:20`; `sstable_reader.cpp:28`                                               |
| Raw file descriptors (`int fd`)              | Yes                 | `WalWriter::fd_`; local `fd` elsewhere                                                                                |
| `write()` with short-write/`EINTR` retry     | Yes                 | `WriteAll` (`wal.cpp:59`), `WriteFile` (`sstable_writer.cpp:26`)                                                      |
| `read()` in 64 KiB chunks                    | Yes                 | `WalReader::Replay`, `SSTableReader::Load`                                                                            |
| `fsync()`                                    | Yes                 | `WalWriter::Sync`, `WriteFile`                                                                                        |
| Append-only writes (`O_APPEND`)              | Yes                 | WAL only                                                                                                              |
| `O_TRUNC` create                             | Yes                 | SSTable write                                                                                                         |
| `O_CLOEXEC`                                  | Yes                 | every `open` — good hygiene                                                                                           |
| Buffered (page-cache) I/O                    | Yes — the only mode | no `O_DIRECT` anywhere                                                                                                |
| RAII fd ownership                            | PARTIAL             | `WalWriter` owns its fd with move semantics + destructor; SSTable/WAL-read paths use manual `close()` on every branch |
| `std::filesystem`                            | Yes                 | `create_directories`, `directory_iterator`, `exists`, `remove`, `remove_all`, `file_size`                             |
| Directory scanning for discovery             | Yes                 | `LoadSSTables`                                                                                                        |
| Zero-padded numeric file naming              | Yes                 | `{:06}.sst`                                                                                                           |
| `fdatasync`                                  | **No**              | would suffice for the WAL                                                                                             |
| `pread` / `pwrite`                           | **No**              | sequential `read`/`write` only                                                                                        |
| `mmap`                                       | **No**              | listed as future work                                                                                                 |
| `O_DIRECT` / direct I/O                      | **No**              |                                                                                                                       |
| `posix_fadvise` / readahead hints            | **No**              |                                                                                                                       |
| Atomic `rename()` install                    | **No**              | see §12.5                                                                                                             |
| Directory `fsync`                            | **No**              | see §12.5                                                                                                             |
| File locking (`flock` / `LOCK` file)         | **No**              | multi-process opens are unprotected                                                                                   |
| `sync_file_range`, `fallocate`, sparse files | **No**              |                                                                                                                       |
| Compression                                  | **No**              | future work                                                                                                           |

## 14.2 Notes worth knowing

- **`O_APPEND` is load-bearing.** It makes each WAL `write()` atomic w.r.t. the file
  offset, so the writer never needs to track or seek to a position, and two writes can
  never interleave into the same bytes.
- **Everything is read whole.** Both `WalReader::Replay` and `SSTableReader::Load`
  accumulate the entire file into a `std::string`. No `pread`, no offset reads, no partial
  loads. This is the design decision with the widest blast radius: it eliminates the need
  for a block cache and makes reads fast, at the cost of RAM proportional to the database
  and a slow `Open`.
- **Error strings are good.** Every failure path formats `strerror(errno)` (or
  `error_code::message()`) into the `Status`, e.g.
  `"failed to open wal {}: {}"`. Debuggability here is better than in a lot of student
  projects.
- **`logs/` is never used.** `Logger::SetLogFile` exists (`src/utils/logger.cpp:36`) but is
  never called, so all logging goes to stderr and the `logs/` directory stays empty.
- **The CLI is a real demo front-end.** `src/cli/main.cpp` exposes `put` / `get` / `delete` /
  `scan` / `flush` / `compact` / `stats`, plus an interactive REPL when no subcommand is given.
  Values may contain spaces in the REPL via quotes or by joining trailing tokens.

---

# 15. Algorithms used

`n` = entries in one structure, `N` = total entries, `K` = number of merge sources,
`F` = number of files, `k` = Bloom hash count, `I` = `sparse_index_interval` (16).

| Component                           | Algorithm / technique                                                          | Why used                                                     | Time                                      | Space                          |
| ----------------------------------- | ------------------------------------------------------------------------------ | ------------------------------------------------------------ | ----------------------------------------- | ------------------------------ |
| MemTable (`memtable.cpp`)           | Skip list search + splice, p = 1/4, max height 12                              | Sorted order with no rebalancing; simple insert              | O(log n) expected, O(n) worst             | O(n) nodes, 1.33 ptrs/node avg |
| Node height (`DeterministicHeight`) | 64-bit FNV-1a, then count trailing 2-bit zero groups                           | Deterministic, reproducible, no RNG state                    | O(len)                                    | O(1)                           |
| Bloom filter (`bloom_filter.cpp`)   | Kirsch–Mitzenmacher double hashing, `(h1 + i·h2) mod m`, `k = ⌊0.69·bpk⌋`      | Skip whole files on absent keys with 2 hashes                | O(k) ≈ O(1)                               | `n·bpk` bits                   |
| Bloom hashes                        | FNV-1a + a multiply/xor-shift mix, `h2 \|= 1`                                  | Two independent-enough hashes; odd stride                    | O(len)                                    | O(1)                           |
| Sparse index lookup                 | `std::upper_bound` binary search, step back one                                | Locate the interval containing the key                       | O(log(n/I))                               | O(n/I) entries                 |
| Intra-interval search               | Sequential decode with early exit on `key > target`                            | Variable-length records make binary search impossible        | O(I) = O(16)                              | O(1)                           |
| SSTable build (`Finish`)            | `std::sort` (introsort) by `(key asc, seq desc)`, then adjacent-dedup collapse | Produce a sorted, single-version run                         | O(n log n)                                | O(n) twice over                |
| MemTable flush                      | Level-0 skip-list walk, skipping duplicate keys                                | Already-sorted extraction                                    | O(n) walk (+ the writer's redundant sort) | O(n)                           |
| Compaction merge                    | k-way merge on a binary min-heap `(key asc, seq desc, idx asc)`                | Merge K sorted runs in one streaming pass                    | O(N log K)                                | O(K) heap + O(N) writer buffer |
| Range scan                          | Same k-way merge, plus tombstone suppression                                   | Ordered global view over all sources                         | O(N log K)                                | O(K)                           |
| Duplicate resolution                | "First pop for a key wins", tracked by `last_key`                              | Newest-wins with no extra pass                               | O(1) per entry                            | O(1)                           |
| CRC-32 (`crc32.cpp`)                | Bit-reflected polynomial `0xEDB88320`, 256-entry table built with `consteval`  | Detect torn/corrupt records; table generated at compile time | O(bytes)                                  | 1 KiB table (static)           |
| Integer encoding (`coding.h`)       | Fixed-width little-endian, byte-at-a-time                                      | Portable, endian-independent, simple                         | O(1)                                      | 4 or 8 bytes                   |
| WAL replay                          | Frame-walk with stop-at-first-bad-record                                       | Tolerate a torn tail, reject real corruption                 | O(bytes + R log R)                        | O(WAL size)                    |
| SSTable discovery                   | `directory_iterator` + `std::sort` on zero-padded names + reverse insert       | Recover creation order without a manifest                    | O(F log F)                                | O(F)                           |
| Point read across levels            | Linear over levels/files, first hit wins                                       | Newest shadows oldest                                        | O(F · (k + log(n/I) + I))                 | O(1)                           |
| Error propagation                   | `Status` / `StatusOr<T>` over `std::variant`, `[[nodiscard]]`                  | Explicit errors, no exceptions in the hot path               | O(1)                                      | O(1) + message                 |

Not present, despite being common in this space: varint encoding, prefix/delta key
compression, block compression (Snappy/LZ4), a hash index, an LRU cache with its
eviction policy, fence-pointer binary search across files, and interpolation search.

---

# 16. Data structures used

| Data structure                                             | Where used                                                                                   | Purpose                                        | Complexity                                             |
| ---------------------------------------------------------- | -------------------------------------------------------------------------------------------- | ---------------------------------------------- | ------------------------------------------------------ |
| **Skip list** (custom `MemTable::Node`)                    | `memtable.h:39`                                                                              | Sorted in-memory write buffer                  | search/insert O(log n) expected                        |
| `std::vector<std::unique_ptr<Node>>`                       | `MemTable::nodes_`                                                                           | Owns all nodes; linear, non-recursive teardown | O(1) amortized push, O(n) destroy                      |
| `std::vector<Node*>` per node                              | `Node::next`                                                                                 | Forward pointers, one per level                | O(height) space; an allocation per node                |
| `std::vector<Entry>`                                       | `SSTableWriter::entries_`                                                                    | Buffers a whole table before writing           | O(n) memory, O(n log n) sort                           |
| `std::string` as a byte buffer                             | `SSTableWriter::Finish`, `SSTableReader::data_`, WAL encode/replay                           | Serialization target and whole-file cache      | O(file size)                                           |
| `std::vector<SstIndexEntry>`                               | `SSTableReader::index_`                                                                      | In-RAM sparse index, sorted                    | binary search O(log(n/16))                             |
| **Bit array** over `std::vector<uint8_t>`                  | `BloomFilter::bits_`                                                                         | Bloom bitset, LSB-first per byte               | O(1) get/set                                           |
| **`std::priority_queue`** (binary min-heap)                | `MergingIterator::heap_`, `CompactionManager` local                                          | k-way merge frontier, one entry per source     | push/pop O(log K)                                      |
| `std::vector<std::vector<std::shared_ptr<SSTableReader>>>` | `StorageEngine::levels_`                                                                     | Level → files, newest-first                    | O(1) front insert is actually O(F) (`insert(begin())`) |
| `std::shared_ptr<SSTableReader>`                           | levels, compaction inputs                                                                    | Shared read-only file ownership                | O(1)                                                   |
| `std::unique_ptr`                                          | MemTables, WAL writer, managers, iterators                                                   | Single ownership, move-only engine             | O(1)                                                   |
| `std::variant<Status, T>`                                  | `StatusOr<T>` (`status.h:102`)                                                               | Value-or-error without exceptions              | O(1)                                                   |
| `std::optional<Entry>`                                     | `MemTable::Get`, `SSTableReader::Get`                                                        | "found / not found" distinct from "error"      | O(1)                                                   |
| `std::function<Status(const WalRecord&)>`                  | `WalReader::Visitor`                                                                         | Decouples framing from application             | O(1) per call, heap-allocated closure                  |
| Polymorphic iterator hierarchy                             | `Iterator`, `InternalIterator` + 2 adapters                                                  | Uniform merging over heterogeneous sources     | virtual dispatch per `Next`                            |
| `std::array<uint32_t,256>` (`consteval`)                   | `crc32.cpp:22`                                                                               | Compile-time CRC table                         | 1 KiB static                                           |
| `std::filesystem::path`                                    | everywhere                                                                                   | Portable path handling                         | —                                                      |
| POD structs                                                | `Entry`, `WalRecord`, `SstFooter`, `SstIndexEntry`, `CompactionStats`, `HeapItem`/`HeapNode` | Plain data carriers                            | —                                                      |

Absent by design or omission: no `unordered_map`, no `map`/`set`, no `deque`, no
`std::bitset` (a runtime-sized bitset needs a vector), no intrusive lists, no arena/slab
allocator (a real MemTable would use one — see §18).

One inefficiency worth naming: `levels_[L].insert(begin(), ...)` is used to keep files
newest-first, which is O(F) per insert and shifts the whole vector. A `std::deque` or
storing oldest-first and iterating in reverse would be O(1).

---

# 17. Complexity analysis

`n` = MemTable entries, `N` = total live entries, `F` = SSTable count, `K` = merge sources,
`I` = 16, `R` = WAL records, `B` = total bytes on disk.

| Operation                      | Average / expected                                                              | Worst case                                                         | Dominated by                                |
| ------------------------------ | ------------------------------------------------------------------------------- | ------------------------------------------------------------------ | ------------------------------------------- |
| **PUT**                        | O(log n) + one `write` (+ one `fsync` if `sync_writes`)                         | O(n log n + file write + full compaction) when it triggers a flush | The `fsync`, then the flush tail            |
| **GET** (in MemTable)          | O(log n)                                                                        | O(n)                                                               | Skip-list search                            |
| **GET** (on disk, hit)         | O(F·k + log(n/I) + I)                                                           | O(F · (k + log n + n))                                             | Number of files probed                      |
| **GET** (miss, Bloom works)    | O(F·k) ≈ O(F)                                                                   | O(F·(log(n/I)+I)) when every filter false-positives                | Bloom probes                                |
| **DELETE**                     | Same as PUT                                                                     | Same as PUT                                                        | Identical path                              |
| **Flush**                      | O(n log n) time, O(n) extra memory, 1 `write` + 1 `fsync`                       | + triggered compaction                                             | The redundant `std::sort` and serialization |
| **SSTable creation**           | O(n log n) sort + O(n) encode                                                   | same                                                               | Sort                                        |
| **SSTable lookup**             | O(k) + O(log(n/I)) + O(I) decodes                                               | O(n) if the index is empty                                         | Interval scan                               |
| **Bloom lookup**               | O(k) with k = ⌊0.69·bpk⌋ (6 by default)                                         | O(k)                                                               | Two hash passes over the key                |
| **Compaction**                 | O(N log K) merge + O(N log N) writer re-sort; reads and writes O(bytes)         | same                                                               | Sort + I/O                                  |
| **Range scan**                 | O(log-ish setup + N log K)                                                      | O(N log K)                                                         | Heap operations, plus `Entry` copies        |
| **Seek** on a merging iterator | O(K · (log(n/I) + I)) — rebuilds the whole heap                                 | same                                                               | Per-child seek                              |
| **WAL recovery**               | O(R log R) + O(WAL bytes)                                                       | same                                                               | Skip-list inserts                           |
| **Open (full recovery)**       | **O(B)** — every SSTable byte is read into RAM — plus O(F log F) and WAL replay | same                                                               | Reading all files                           |
| Memory at steady state         | O(MemTable) + **O(B)** for all resident SSTables + O(Σ index) + O(Σ Bloom)      | same                                                               | Resident file bytes                         |

The two numbers that surprise people: `Open` is linear in the _whole database_, and
resident memory is also linear in the whole database. Both follow from
`SSTableReader::Load` reading files whole.

---

# 18. Performance trade-offs

## 18.1 Write amplification

Every byte is written at least twice — once to the WAL, once to an L0 SSTable — plus once
per compaction promotion. With `max_level = 2` a key can be written to the WAL, to L0, to
L1, and to L2: **≈4× minimum**, before counting repeated compactions within a level.

But the amplification here is unusually _lumpy_, because each compaction merges an entire
level into a single file. As L1 grows, every L0→L1 compaction rewrites the whole L1
file — the cost of the Nth compaction grows with N. This is worse than either textbook
strategy: real size-tiered compaction merges only same-size runs, and leveled compaction
merges one file against its overlapping neighbours. Consider it the biggest algorithmic
weakness after the tombstone bug.

Mitigation present: writes are sequential, and compaction reads and writes whole files
sequentially, so amplification costs bandwidth rather than seeks.

## 18.2 Read amplification

A point read may touch: active MemTable → immutable → every file in L0, L1, L2. With no
per-file key ranges, the only pruning is the Bloom filter. So:

- **Miss**: `F` Bloom probes, ~0.85% of which false-positive into an index+scan. Very
  cheap — this is what the "2.85M ops/s missing read" number measures.
- **Hit in the deepest file**: `F` Bloom probes (all but one negative), plus one
  index search and one ≤16-entry scan.
- **Worst case**: every filter false-positives, giving `F` full index+scan cycles.

Leveled compaction plus fence pointers would make this O(1) files per level instead of
O(files per level).

## 18.3 Space amplification

Sources: superseded versions living in older files until compaction; tombstones occupying
space (and, given §8.5, being dropped too eagerly rather than too late); the compaction
output coexisting with its inputs until they are deleted (transient 2× for the merged
set); L2 never being compacted, so it grows monotonically; and orphaned files when
`remove` fails silently.

## 18.4 Memory

| Consumer          | Cost                                                                                                                                                                                                                                                       |
| ----------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| MemTable          | `write_buffer_size` _accounted_, but real usage is several times that: `key+value+32` ignores `std::string` capacity, the per-node `next` vector, the `unique_ptr` slot, and allocator overhead. **Every superseded version is also retained** until flush |
| Resident SSTables | **Sum of all `.sst` file sizes** — the whole database                                                                                                                                                                                                      |
| Sparse indexes    | ~1/16 of the keys, in RAM                                                                                                                                                                                                                                  |
| Bloom filters     | `bits_per_key` bits per key: 1.25 MB per million keys at the default 10                                                                                                                                                                                    |
| Flush transient   | ~2× the MemTable's data (entry vector + serialized string)                                                                                                                                                                                                 |
| Merge transient   | `Entry` copies in and out of the heap (two `std::string`s per push)                                                                                                                                                                                        |

The single highest-leverage improvement would be an arena allocator for MemTable nodes:
one bump-pointer allocation instead of three heap allocations per entry, and free-by-arena
instead of per-node teardown.

## 18.5 WAL and fsync overhead

WAL framing adds 8 bytes of header plus 13 bytes of payload metadata (type + sequence +
two lengths) per record. For a 10-byte key and 10-byte value that is 21 bytes of overhead on
20 bytes of data — **over 2× on small records**. Varint encoding would cut most of it.

`fsync` overhead dominates everything else when enabled: one flush per `Put`, no group
commit. Expect roughly device-IOPS-bound throughput (order 10²–10³ ops/s on a spinning
disk, 10³–10⁴ on consumer SSD) versus the ~148k ops/s the benchmarks report with
`sync_writes = false`. **All benchmarks in this repo run with `sync_writes = false`**, so
none of the published numbers include a single `fsync`.

## 18.6 Bloom filter memory trade-off

Measured in §5.3: 4 bits/key → 15.8% FPR, 10 → 0.85%, 16 → 0.036%. Memory is linear, FPR
falls exponentially, so the interesting region is 8–16. Setting `bloom_bits_per_key = 0`
disables the filter entirely, and `SSTableReader` then treats every file as "maybe" —
useful for measuring what the filter buys you.

## 18.7 SSTable size trade-offs

`write_buffer_size` sets L0 file size. Small buffers mean more, smaller files: faster
flushes, lower flush latency spikes, but more files to probe on reads and more frequent
compactions. Large buffers mean fewer files and better read amplification, but multi-second
stalls on the unlucky `Put` (since flush is synchronous) and more data lost as re-do work if
you crash before flushing. Because compaction output is always one file, deeper levels have
no size control at all.

## 18.8 Why LSM is good for write-heavy workloads

A B-tree must place each key at its sorted position _now_, which means reading, modifying,
and writing a page somewhere random on the device — one or more random I/Os per write, plus
its own WAL. An LSM tree defers all placement: a write is an append to a log plus an
in-memory insert, and the expensive sorted placement is deferred and **batched** into
sequential merges of large files.

The result: writes become sequential (bandwidth-bound instead of IOPS-bound), many logical
writes are absorbed into one physical merge, and superseded versions are often eliminated
before they are ever rewritten. You pay for it with read amplification (several places to
look, mitigated by Bloom filters and indexes) and write amplification (the same data
rewritten by compactions). That trade — cheap writes now, deferred merge cost later, reads
paying a bounded tax — is precisely the question this repository set out to answer.

---

# 19. Benchmarks

File: `benchmarks/bench_main.cpp`. Run as
`./build/benchmarks/lsmdb_bench -n 20000 -o docs/benchmarks/results.csv`.

## 19.1 What is measured

Five phases, each on a fresh database under `/tmp` (`BenchDb` does `remove_all` first):

| Phase          | Setup                                                                                          | What it times                                               |
| -------------- | ---------------------------------------------------------------------------------------------- | ----------------------------------------------------------- |
| `write`        | `write_buffer_size = 1 MiB`, `sync_writes = false`                                             | Per-`Put` latency for `n` sequential puts, keys `k0…kn-1`   |
| `read`         | `write_buffer_size = 512 KiB`, then `Flush()`                                                  | Per-`Get` latency for the same `n` keys, in insertion order |
| `missing_read` | same DB                                                                                        | `n` gets for `missing-<i>`, none of which exist             |
| `recovery`     | default 4 MiB buffer, write `n` keys, `Close`                                                  | Wall time of a single `StorageEngine::Open`                 |
| `compaction`   | `write_buffer_size = 8 KiB`, threshold 4, `n` puts over 100 distinct keys, `Flush()` every 200 | Wall time of one explicit `Compact()`                       |
| `range_scan`   | write `n` keys, `Flush()`                                                                      | Full `SeekToFirst`→`Next` scan, reported as keys/s          |

## 19.2 Methodology

- **Clock**: `std::chrono::steady_clock`, one `now()` before and after _each_ operation.
- **Throughput**: `ops / total_ms`, where `total_ms` wraps the whole loop — so it
  _includes_ the timing overhead of 2n `now()` calls.
- **Percentiles** (`Summarize`, `:26`): copy the latency vector, `std::sort`,
  `p50 = sorted[size/2]`, `p99 = sorted[size*0.99]`. Nearest-rank, no interpolation. Fine
  for `n = 20000`; at small `n` the p99 bucket is coarse.
- **Output**: stdout plus an optional CSV whose header
  (`metric,ops_per_sec_or_ms,p50_us,p99_us,extra`) doesn't match every row —
  `range_scan` writes six fields, `compaction_ms` writes two. The CSV is loosely
  structured; don't parse it programmatically without fixing this.

## 19.3 Limitations — read before quoting any number

1. **The database directory defaulted to the system temp dir, which is tmpfs on most Linux
   setups — so it never touched a disk at all.** `df -hT /tmp` on this machine reports
   `tmpfs`. On tmpfs `fsync` is a no-op, which is why adding `--sync` initially changed write
   throughput by less than 15%. This invalidated every durability number and is the single
   most important methodological finding here. **Now addressed**: the harness takes
   `--sync` and `--dir`, and re-measuring on ext4/NVMe gives the real spread:

   | Configuration        | Write throughput | p50      |
   | -------------------- | ---------------- | -------- |
   | tmpfs, fsync off     | 330,392 ops/s    | 2.4 µs   |
   | ext4 NVMe, fsync off | 44,769 ops/s     | 17.0 µs  |
   | ext4 NVMe, fsync on  | 160 ops/s        | 6,325 µs |

   That is a ~2,000× spread, and the 6.3 ms p50 is a real device flush — one per `Put`,
   because there is no group commit. Any LSM write benchmark that doesn't state both the
   filesystem and the fsync policy is unfalsifiable.

2. **Reads never touch the disk**, independently of the above. `SSTableReader::Load` puts
   every file in RAM at `Open`, so a point read measures an in-memory binary search plus a
   ≤16-entry scan. It says nothing about I/O behaviour, and it means the sparse index and
   Bloom filter are being credited for CPU savings, not I/O savings.
3. **No warmup phase** and no discarded first iterations, so the write numbers include
   first-touch page faults and allocator warmup.
4. **Access pattern is not random.** Keys are `k0, k1, …` written in that order and read
   back in that order. Lexicographically that's scattered (`k1 < k10 < k2`), which
   exercises the skip list reasonably, but reads are perfectly correlated with writes —
   no Zipfian or uniform-random distribution, and no measurement of a cold or adversarial
   pattern.
5. **No mixed read/write workload.** Each phase is pure. There is no YCSB-style
   50/50 or 95/5 ratio, so the interaction between flush stalls and read latency is never
   measured.
6. **`missing_read` is a best case for the Bloom filter.** All probes share the prefix
   `missing-` and none exist, so essentially every probe is rejected by the first filter.
   The ~2.9M ops/s figure is the Bloom fast path measured in isolation.
7. **The `compaction` phase mostly measures nothing.** `Flush()` internally calls
   `MaybeCompactLevels`, so with threshold 4 and a flush every 200 puts, almost all
   compaction work already happened _during the write loop_. The timed `Compact()` call
   often finds every level below threshold and returns immediately.
8. **The `recovery` phase doesn't exercise the expensive path.** With the default 4 MiB
   buffer and `n` tiny keys, no flush occurs, so `Open` replays the WAL and loads zero
   SSTables. It does not measure the O(total bytes) `LoadSSTables` cost that dominates a
   real recovery.
9. **Single-threaded, single-run, no repetitions**, no confidence intervals, no
   `-DCMAKE_BUILD_TYPE` assertion in the harness, and no CPU pinning or page-cache drop
   between phases.
10. **Values are tiny** (`"v" + to_string(i)`, a few bytes), so per-record framing
    overhead dominates and results won't extrapolate to realistic value sizes.

## 19.4 What I'd change to make them defensible

The filesystem-and-fsync gap in item 1 is now fixed, and both settings are reported.
Remaining: add a warmup; use uniform-random and
Zipfian key selection; add a mixed 95/5 and 50/50 phase; size the dataset well beyond RAM
(which requires fixing whole-file loading first); drop caches between phases; run each
phase 5× and report median with min/max; measure compaction throughput as
bytes-merged-per-second from `CompactionStats` rather than wall time of a possibly-empty
call; and record write amplification as (bytes written to disk / bytes of user payload).

---

# 20. Test coverage

14 files, 39 test cases, Catch2 v3 via `FetchContent`, wired into CTest. All passing.

One caveat that applies to the whole suite: tests use `std::filesystem::temp_directory_path()`,
which is **tmpfs** on most Linux systems. So the durability tests verify _logic_ (replay,
ordering, temp-file cleanup) but never verify behaviour against a real device flush.

| Feature                                  | Tested?        | Test file                         | What is verified                                                                                                                                         |
| ---------------------------------------- | -------------- | --------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `Status` / `StatusOr`                    | Yes            | `status_engine_test.cpp:8`, `:21` | Factories, `ToString`, value-vs-error, `value_or`                                                                                                        |
| Directory layout on `Open`               | Yes            | `status_engine_test.cpp:32`       | `wal/`, `sstables/L0..L2/`, `metadata/`, `logs/` exist                                                                                                   |
| Option validation                        | PARTIAL        | `status_engine_test.cpp:61`       | Empty path only; `write_buffer_size == 0`, `threshold < 2`, `max_level < 0` are **untested**                                                             |
| WAL round-trip                           | Yes            | `wal_test.cpp:19`                 | Put + Delete records replay with correct type/key/value/sequence                                                                                         |
| WAL corruption                           | Yes            | `wal_test.cpp:60`                 | Junk appended after a good record → good record still recovered                                                                                          |
| WAL payload codec                        | Yes            | `wal_test.cpp:97`                 | Encode → decode preserves fields                                                                                                                         |
| WAL truncated _mid-record_               | **No**         | —                                 | Only appended junk is tested, never a genuinely truncated file                                                                                           |
| MemTable put/get/update/delete           | Yes            | `memtable_test.cpp:8`             | Overwrite wins, tombstone visible via `Get`, hidden via `GetValue`                                                                                       |
| MemTable ordering + versions             | Yes            | `memtable_test.cpp:29`            | `(key asc, seq desc)`; both versions of `a` iterate                                                                                                      |
| MemTable `Seek`                          | Yes            | `memtable_test.cpp:52`            | `Seek("b")` lands on `c`                                                                                                                                 |
| Skip-list height distribution            | **No**         | —                                 | `DeterministicHeight` is never tested directly                                                                                                           |
| Write path + reopen                      | Yes            | `write_path_test.cpp:17`          | Put/Get/Delete survive a restart; `LastSequence == 3`                                                                                                    |
| WAL file grows                           | Yes            | `write_path_test.cpp:47`          | File exists and is non-empty                                                                                                                             |
| SSTable format                           | Yes            | `sstable_writer_test.cpp:11`      | `LSM2` magic, all footer fields, `entry_count == 3`, `max_sequence == 7`                                                                                 |
| SSTable from MemTable order              | Yes            | `sstable_writer_test.cpp:63`      | Dedup-by-key extraction produces 3 entries                                                                                                               |
| SSTable point lookup + tombstone         | Yes            | `sstable_reader_test.cpp:19`      | Newest version wins, tombstone returned as such, absent key → `nullopt`                                                                                  |
| Engine flush then read                   | Yes            | `sstable_reader_test.cpp:58`      | `SSTableCount() == 1`, MemTable shadows the file after re-put                                                                                            |
| Auto flush on threshold                  | Yes            | `flush_test.cpp:18`               | 50 puts at 256-byte buffer produce ≥1 SSTable                                                                                                            |
| Bloom no false negatives                 | Yes            | `bloom_test.cpp:10`               | 100 keys all present; FPR < 5% on 1000 absent probes                                                                                                     |
| Bloom serialize round-trip               | Yes            | `bloom_test.cpp:29`               | Restored filter answers correctly                                                                                                                        |
| Bloom wired into SSTable                 | Yes            | `bloom_test.cpp:40`               | `bloom_checks`/`bloom_rejections` counters increment                                                                                                     |
| Bloom FPR vs `bits_per_key`              | **No**         | —                                 | Only the default is exercised; the memory/accuracy curve is untested                                                                                     |
| Compaction merges L0, "drops tombstones" | Yes (but weak) | `compaction_test.cpp:18`          | Newest value wins; deleted key `NotFound`. **The tombstone is never actually dropped in this test** — L0 holds a single file, so the threshold isn't met |
| Compaction L1 → L2                       | **No**         | —                                 | Multi-level promotion is never asserted                                                                                                                  |
| `LevelFileCount` per level               | **No**         | —                                 | The accessor exists but no test checks level placement                                                                                                   |
| Range scan + merge + range bounds        | Yes            | `iterator_test.cpp:19`            | `{a,b,d}` with `c` deleted; `["b","d")` yields `{b}`                                                                                                     |
| Multi-version merge across ≥3 sources    | **No**         | —                                 | Only 1 SSTable + MemTable are merged in any test                                                                                                         |
| Crash recovery from WAL                  | Yes            | `recovery_test.cpp:19`            | Destructor-without-`Close`, values and `LastSequence == 3` restored                                                                                      |
| Recovery after flush (empty WAL)         | Yes            | `recovery_test.cpp:49`            | Flushed and pending keys both readable                                                                                                                   |
| `Recovery::ReplayWal` unit               | Yes            | `recovery_test.cpp:78`            | Sequence and value propagate                                                                                                                             |
| Corrupt SSTable magic                    | Yes            | `robustness_test.cpp:20`          | `Corruption`                                                                                                                                             |
| Corrupt SSTable footer CRC               | Yes            | `robustness_test.cpp:44`          | `Corruption`                                                                                                                                             |
| Corrupt file fails `Open`                | Yes            | `robustness_test.cpp:68`          | Engine `Open` returns `Corruption`                                                                                                                       |
| Empty key rejected                       | Yes            | `robustness_test.cpp:105`         | `kInvalidArgument`                                                                                                                                       |
| End-to-end persistence                   | Yes            | `integration_test.cpp:19`         | 100 keys + 1 delete survive reopen                                                                                                                       |
| End-to-end recovery + compaction + scan  | Yes            | `integration_test.cpp:52`         | 5 flush rounds, delete, compact, ranged scan, reopen, `count == 29`                                                                                      |
| End-to-end Bloom effectiveness           | Yes            | `integration_test.cpp:110`        | 200 absent lookups all `NotFound`                                                                                                                        |
| Version string                           | Yes            | `smoke_test.cpp:5`                | `"0.1.0"`                                                                                                                                                |

## 20.1 The important missing tests

Ranked by risk:

1. ~~**Tombstone must not resurrect after a multi-level compaction**~~ — **added.** Puts a key,
   forces it into L1, deletes it, then forces an L0 compaction, and checks both `Get` and a
   full scan, before and after a reopen. A companion test asserts the tombstone _is_ collected
   when nothing below it survives, so the fix can't regress into "never drop anything".
2. ~~**`last_sequence` must be restored from SSTables**~~ — **added.** Asserts `LastSequence()`
   after a reopen equals the value before the close, and that an overwrite survives a
   compaction across a restart.
3. ~~**Crash-during-flush recovery**~~ — **added.** Plants a `.tmp` file and asserts `Open`
   succeeds, prior data is intact, and the temp file is cleaned up.
4. **Genuinely truncated WAL** (cut the file mid-record, not append junk).
5. **Bit-flip in the SSTable _data_ region** — would demonstrate that data corruption is
   undetected.
6. **Level promotion assertions** using `LevelFileCount(0/1/2)` to pin down when files move.
7. **Corrupt Bloom block** — verify the fail-open path is intentional.
8. **Large-scale / fuzz test**: a model-based comparison against `std::map` over
   100k+ randomized put/delete/get/scan operations. This class of test finds all of the
   above automatically and is the single highest-value addition.
9. **Value edge cases**: empty value (allowed — only empty _keys_ are rejected), very large
   key/value, binary keys containing `\0`.
10. **`Options` sweeps**: `bloom_bits_per_key = 0`, `sparse_index_interval = 1`,
    `max_level = 0`, `threshold = 2`.

---

# 21. What I actually built

## IMPLEMENTED

- Skip-list MemTable with deterministic, hash-derived node heights (p = 1/4, max height 12),
  `(key asc, sequence desc)` ordering, and multi-version retention.
- CRC-32-framed, append-only write-ahead log with correct short-write/`EINTR` handling and
  optional per-write `fsync`, giving a real WAL→fsync→MemTable durability ordering.
- LevelDB-style "stop at the first bad record" WAL replay that tolerates a torn tail but
  rejects structurally invalid payloads.
- Immutable SSTables with a hand-written binary format: little-endian fixed-width encoding,
  data region, sparse index, Bloom block, and a 48-byte CRC-checked footer with `LSM2` magic.
- Sparse index (every 16th key) with `std::upper_bound` binary search plus a bounded forward
  scan.
- Hand-rolled Bloom filter using Kirsch–Mitzenmacher double hashing over two FNV-derived
  hashes, `k = ⌊0.69 · bits_per_key⌋`, with serialization — measured FPR matches theory to
  within 0.02 percentage points.
- Automatic MemTable rotation and flush on a size threshold.
- Multi-level file layout (L0/L1/L2) with promotion on merge, and file discovery + ordering
  by zero-padded generation number at startup.
- k-way merge over a binary min-heap, used for both range scans and compaction, with
  newest-wins duplicate resolution and tombstone suppression on scans.
- Range scans with `[start, end)` bounds over a unified view of MemTable + immutable +
  every SSTable.
- Deletes as first-class tombstones through every layer.
- Crash recovery: SSTable discovery and validation, then WAL replay into a fresh MemTable.
- Corruption detection for SSTable magic and footer CRC, and for WAL record CRCs, surfaced
  through an exception-free `Status`/`StatusOr<T>` API with `[[nodiscard]]` discipline.
- CRC-32 with a `consteval`-generated table.
- A benchmark harness measuring write/read/missing-read/recovery/compaction/range-scan with
  p50/p99 and CSV output.
- 14 test files / 39 Catch2 cases covering unit, integration, and robustness paths, including
  regression tests for tombstone resurrection, sequence recovery, and interrupted installs.
- Crash-safe file installation (temp file, `fsync`, `rename`, directory `fsync`) with stray
  temp files cleaned up at startup.
- Tombstone garbage collection that consults deeper levels before discarding a delete marker.
- Clean modular layout — `StorageEngine` composes `FlushManager`, `CompactionManager`,
  `Recovery`, `WalWriter`, `MemTable`, `SSTableReader` rather than being a god class.

## PARTIALLY IMPLEMENTED

- **Size-tiered compaction** — the trigger is a per-level _file count_, and the whole level
  is merged into exactly one output file. No size tiers, no overlap analysis, no level size
  limits, no key-range metadata. `max_level` (L2) is never compacted.
- **Tombstone garbage collection** — now correct, but conservative: a tombstone is retained
  whenever any deeper file contains the key, even if that entry is itself a tombstone, and
  `max_level` is never compacted so tombstones that reach L2 live forever (§8.5).
- **Immutable MemTable** — the field, read-path fallback, and iterator wiring all exist, but
  flushing is synchronous, so it is never non-null across a call boundary and buys nothing
  yet.
- **Checksums** — every WAL record is checksummed; SSTables checksum only the 36-byte
  footer, so data-region bit rot is undetected.
- **RAII for file descriptors** — `WalWriter` owns its fd properly (move-only, destructor
  closes); `SSTableReader::Load`, `WriteFile`, and `WalReader::Replay` use manual `close()`
  on each path instead.
- **CLI** — `--version` and `--db` only; no `put`/`get`/`delete`/`scan` subcommands.
- **Option validation** — four checks exist in `Open`, three of them untested.

## DOCUMENTED BUT NOT IMPLEMENTED

- **Data blocks and restart points.** `Options::block_restart_interval` is declared and
  never read. `docs/sstable_format.md` and the README describe reads as
  "Bloom → index → block"; there is no block layer, only a flat entry run. (§7)
- **MANIFEST / version metadata.** `metadata/` is created and asserted by a test, and the
  README lists "MANIFEST" under future work, but nothing is ever written there. State is
  rebuilt by scanning directories.
- **WAL rotation.** `docs/wal_recovery.md` and the write-path diagram say "Rotate / truncate
  WAL"; `RotateWal` deletes and recreates a single hard-coded `000001.wal`. There is no
  multi-file WAL and no size-based rotation. (Doc now corrected.)
- **`logs/` directory.** Created, and `Logger::SetLogFile` exists, but it is never called —
  all logging goes to stderr.
- **The claim that Bloom filters "eliminate negative disk scans"** (`docs/tradeoffs.md`) —
  true in spirit, but since whole files are held in RAM, they eliminate _CPU_ scans, not
  disk I/O.
- Concurrency, block cache, compression, `mmap`, and leveled compaction are correctly listed
  as future work in the README and are indeed absent.

## COMPLETED SINCE THE FIRST REVIEW

1. **Tombstone-drop rule** (§8.5) — deeper-level check plus two regression tests.
2. **`max_sequence` in the footer** and `last_sequence_` restored in `LoadSSTables`, plus the
   compaction tie-break flipped toward the newer input (§10.4).
3. **Atomic install** — `.sst.tmp`, `fsync`, `rename`, `fsync` the directory, with stray temp
   files cleaned up at startup. Turns "unopenable database" into "ignore the incomplete file".
4. **Benchmark honesty** — `--sync` and `--dir` flags, after discovering the default directory
   was tmpfs and `fsync` was therefore a no-op (§19.3).
5. **Documentation** — README and `docs/` no longer claim data blocks, MANIFEST, or WAL
   rotation, and now carry an explicit known-limitations list.

## FUTURE IMPROVEMENTS (in the order I'd actually do them)

1. **A MANIFEST** recording the file set, per-level assignment, and `last_sequence`, so
   recovery stops depending on directory scans and file-name parsing.
2. **Streaming SSTable writer + real data blocks** with per-block CRC — the prerequisite for
   block cache, compression, and bounded memory.
3. **Stop loading whole files**: `pread` per block plus an LRU block cache, so memory stops
   scaling with database size.
4. **Per-file key ranges (fence pointers)** in the footer to prune files without a Bloom
   probe.
5. **Background flush and compaction threads** with a reference-counted `Version` for
   readers — the `immutable_` slot is already waiting.
6. **Group commit** for the WAL to make `sync_writes = true` usable.
7. **Real leveled compaction** with size ratios and overlap-based input selection.
8. **Arena allocator** for MemTable nodes.
9. **Varint encoding + prefix compression** to cut the >2× framing overhead on small records.
10. **Snapshots** (sequence pinning) and iterator invalidation safety.
11. **A model-based fuzz test** against `std::map`.
12. `WriteBatch` for atomic multi-key writes; a `LOCK` file.

---

# 22. Interview preparation

Everything here is answerable from this codebase. Where the honest answer is "I didn't
implement that", it says so — naming a gap precisely is a stronger signal than glossing
over it.

## A + B. Twenty likely questions

### 1. Walk me through what happens on `Put("user:1", "alice")`.

- **Testing**: Do you understand your own write path and the durability ordering?
- **Short**: Assign a sequence number, append a CRC-framed record to the WAL and `fsync`
  it, insert into the skip-list MemTable, then check whether the MemTable exceeded
  `write_buffer_size` and flush if so.
- **Deep**: `last_sequence_ + 1` → `EncodeWalPhysical` builds `crc|len|payload` where the
  CRC covers `len||payload` → `WriteAll` loops over `write()` handling short writes and
  `EINTR` → `fsync` if `sync_writes` → `MemTable::Put` computes a deterministic height from
  the key hash, builds a `prev[]` array using `(key asc, seq desc)`, and splices a new node
  at each level → `last_sequence_` advances → `MaybeFlush`. The WAL must precede the
  MemTable so an acked write is recoverable; reversing it would ack data that only exists in
  volatile memory.
- **Code**: `StorageEngine::Put`, `src/storage_engine.cpp:295`.

### 2. Why a skip list and not a B-tree or red-black tree for the MemTable?

- **Testing**: Data-structure judgement in context, not textbook recall.
- **Short**: Ordered iteration is a linked-list walk, insertion needs no rebalancing, and
  it's the structure that admits a lock-free concurrent version later.
- **Deep**: A red-black tree gives the same O(log n) but requires rotations, which are
  painful to make concurrent and mean parent pointers to maintain. A B-tree optimizes for
  block-oriented storage — irrelevant in RAM where the MemTable lives, and its node splits
  are exactly the rebalancing we're avoiding. A skip list's insert only mutates forward
  pointers at each of the node's levels, which is why RocksDB can make it lock-free with
  CAS. It also gives ordered range scans for free, which a hash map wouldn't.
- **Code**: `include/lsmdb/storage/memtable/memtable.h:39`.

### 3. Your skip-list heights are deterministic. Why, and what does it cost?

- **Testing**: Do you know why you deviated from the standard algorithm?
- **Short**: Height is derived from a 64-bit FNV-1a hash of the key, so the same input
  always produces the same structure — reproducible tests and byte-identical SSTables.
- **Deep**: `while (height < 12 && (h & 3) == 0) { ++height; h >>= 2; }` — each promotion
  consumes two hash bits, giving p = 1/4, the same distribution as LevelDB's
  `rnd_.OneIn(4)`. The cost is that you can't reseed: a key set that hashes into
  pathologically short heights stays pathological forever, whereas an RNG would give a
  different shape on the next run. It's also _not_ a defence against an adversary who knows
  the hash function.
- **Code**: `MemTable::DeterministicHeight`, `src/storage/memtable/memtable.cpp:36`.

### 4. What's the difference between `write()` and `fsync()`, and why do you call both?

- **Testing**: Systems fundamentals. Very commonly asked.
- **Short**: `write()` reaches the kernel page cache; `fsync()` reaches the device.
- **Deep**: After `write()` returns, the data survives a process crash because the kernel
  owns it, but a power loss or panic loses it. `fsync()` blocks until the device
  acknowledges the data and the file metadata. That's why `sync_writes = true` costs one
  device flush per `Put`. I use `fsync`, not `fdatasync`, though `fdatasync` would be
  sufficient here since the only metadata that matters is the file size.
- **Code**: `WalWriter::Append`/`Sync`, `src/storage/wal/wal.cpp:184`, `:200`.

### 5. Why does the CRC cover the length field and not just the payload?

- **Testing**: Careful format design.
- **Short**: So a corrupted length is detectable before you trust it.
- **Deep**: The replay loop reads `crc|len`, then must decide whether `len` bytes of payload
  follow. If the CRC only covered the payload, a corrupted `len` would make you checksum the
  wrong byte range — possibly reading past valid data or into the next record — and you
  could never distinguish "bad length" from "bad payload". Checksumming `len||payload` makes
  the frame self-validating.
- **Code**: `EncodeWalPhysical`, `src/storage/wal/wal.cpp:133`.

### 6. Your WAL replay stops silently on a CRC mismatch but errors on a decode failure. Why the asymmetry?

- **Testing**: Do you distinguish expected crash artifacts from genuine corruption?
- **Short**: A bad frame is the normal signature of a crash mid-append; a _valid_ frame
  containing an invalid payload means something is actually wrong.
- **Deep**: A crash can leave a half-written record at the tail. Its CRC won't match, so
  stopping there and keeping the prefix is exactly right — the client was never acked for
  that write. But if the CRC matches and the payload still doesn't parse, either the format
  is misimplemented or corruption slipped past a 32-bit checksum. Failing loudly is safer
  than silently discarding valid-looking data. This is LevelDB's model.
- **Code**: `WalReader::Replay`, `src/storage/wal/wal.cpp:262–290`.

### 7. Explain your Bloom filter's hashing, exactly.

- **Testing**: Whether you actually implemented it or copied it.
- **Short**: Two hashes, then Kirsch–Mitzenmacher double hashing:
  `bit_i = (h1 + i·h2) mod m` for `i < k`, with `k = ⌊0.69 · bits_per_key⌋`.
- **Deep**: `h1` is standard 64-bit FNV-1a. `h2` is a different mix — it multiplies each
  character by the FNV prime and folds in `b ^= b >> 17` — and is forced odd so the stride
  stays coprime with the modulus. Only two hash passes over the key regardless of `k`, which
  is why the filter is ~O(1). `k = ln2 · (m/n)` is the optimum; at the default 10 bits/key
  that's 6 probes. I measured 0.85% FPR against a predicted 0.84%.
- **Code**: `BloomFilter::Hash`, `src/storage/bloom/bloom_filter.cpp:18`.

### 8. Can your Bloom filter produce a false negative? Prove it.

- **Testing**: Understanding why the filter is _safe_, not just useful.
- **Short**: No. Bits are only ever set, and query recomputes the identical positions.
- **Deep**: If key `x` was inserted, all `k` positions `(h1(x) + i·h2(x)) mod m` were set to
  1 and nothing ever clears a bit. `MayContain(x)` recomputes the same `h1`, `h2`, and `m`
  and finds all `k` bits set, so it returns true. This is essential: `Get` uses a "no" to
  skip a file entirely, so a false negative would silently lose data. The one caveat is
  `Deserialize` failing open to an empty filter, which returns `true` for everything — safe
  in the same direction.
- **Code**: `bloom_test.cpp:10` asserts it; `bloom_filter.cpp:55`.

### 9. How does a `Get` find one key among many SSTables?

- **Testing**: The whole read path.
- **Short**: MemTable, then immutable, then files newest-first across L0/L1/L2; per file,
  Bloom filter, then a binary search of the sparse index, then a ≤16-entry scan; the first
  hit wins, and a tombstone means `NotFound`.
- **Deep**: Correctness rests on ordering: `levels_[L]` is newest-first and levels are
  visited shallow-to-deep, so the first version found is the newest. Per file the Bloom
  probe is O(1) arithmetic; the index search is O(log(n/16)); the scan is bounded by the
  index interval because it bails out as soon as a decoded key exceeds the target. The
  weakness I'd call out: there's no per-file key range, so every file is probed. Real
  engines store min/max key per file and binary-search within a level.
- **Code**: `StorageEngine::Get` (`:351`), `SSTableReader::Get` (`sstable_reader.cpp:156`).

### 10. Why is the index sparse rather than dense?

- **Testing**: Space/time reasoning.
- **Short**: A dense index would cost as much memory as the keys themselves; one entry per
  16 keys costs 1/16 and only adds a bounded 16-entry scan.
- **Deep**: With 1M keys, dense means 1M `(key, offset)` pairs resident; sparse means 62,500.
  The `sparse_index_interval` knob trades index memory against scan length directly. Because
  records are variable-length with no per-entry offset array, the post-seek search _must_ be
  sequential — that's the structural reason blocks with restart points exist in LevelDB, and
  it's a feature I didn't build.
- **Code**: `sstable_writer.cpp:91`, `sstable_reader.cpp:167`.

### 11. Why are SSTables immutable?

- **Testing**: The central LSM design principle.
- **Short**: Immutability makes readers lock-free, makes crash recovery "complete file or
  ignore it", and keeps all writes sequential.
- **Deep**: No in-place update means no read-modify-write of a page, no torn pages to undo,
  no locking between a reader and a writer, and trivially valid caching. The price is that
  reclaiming space from superseded versions requires rewriting whole files — which _is_
  compaction, and is where write amplification comes from. Immutability is the trade that
  buys everything else.

### 12. What does compaction actually do in your implementation?

- **Testing**: Whether you'll overclaim.
- **Short**: When a level reaches `size_tiered_threshold` files (default 4), all files in
  that level are k-way merged into one file in the next level and the inputs are deleted.
- **Deep**: Be precise that it isn't really size-tiered — the trigger is file count and the
  input set is the whole level, with no size bucketing and no overlap analysis. It runs
  synchronously inside `Put`, only L0 and L1 are ever compacted (the loop stops before
  `max_level`), and each output is a single file, so L1/L2 files grow without bound. It also
  has a bug: it drops tombstones unconditionally (see Q14).
- **Code**: `CompactionManager::MaybeCompact`, `src/storage/compaction/compaction_manager.cpp:35`.

### 13. How does the merge decide which version of a duplicated key wins?

- **Testing**: Version resolution.
- **Short**: A min-heap ordered by `(key asc, sequence desc, source index asc)`, and the
  first pop for a key wins — later copies are suppressed by comparing against `last_key`.
- **Deep**: Because all copies of a key pop consecutively in descending-sequence order, a
  single `last_key` string is enough to dedupe with no extra pass and no allocation. The
  third tie-break level (source index) exists because sequences can collide — which, thanks
  to the `last_sequence` recovery bug, actually happens, and the tie-break currently favours
  the _older_ file.
- **Code**: `HeapCompare`, `compaction_manager.cpp:20`.

### 14. When is it safe to drop a tombstone? Does your code get it right?

- **Testing**: Deep LSM correctness — and intellectual honesty.
- **Short**: Only when no older version of that key can exist anywhere the tombstone was
  shadowing. My code drops them unconditionally, which is a bug I reproduced.
- **Deep**: The correct rule is: a tombstone may be dropped only when the compaction's input
  set covers every level that could hold an older version of the key (in practice, when
  output is the deepest level and no deeper file overlaps), and no live snapshot needs it.
  My `MaybeCompact` drops on the first compaction the tombstone participates in, even when
  an older value sits in L1/L2. I verified it: put A, promote it to L1, delete A, force an
  L0 compaction, and `Get("A")` returns the old value. The fix is to carry the tombstone
  into the output unless `out_level == max_level` and no overlap exists.
- **Code**: `compaction_manager.cpp:73–79`.

### 15. Explain your k-way merge and its complexity.

- **Testing**: Algorithmic core of range scans.
- **Short**: A binary min-heap holding at most one entry per source. Pop the smallest, emit
  it, advance that source, re-push. O(N log K) for N entries across K sources.
- **Deep**: Alternatives are worse: pairwise merging is O(N log K) too but does log K passes
  over all data (bad for I/O), and a linear scan of K heads is O(N·K). One entry per source
  keeps the heap at O(K) space. `AdvancePastCurrentKey` pops _all_ sources sharing the
  current key, which also handles one source holding multiple versions — a MemTable does,
  since overwrites append. One inefficiency: `HeapNode` stores `Entry` by value, so each
  push copies two `std::string`s; LevelDB uses slices into pinned blocks.
- **Code**: `src/storage/iterator/merging_iterator.cpp`.

### 16. Where are deletes hidden from a range scan?

- **Testing**: Tombstone plumbing.
- **Short**: In `MergingIterator::FindNextVisible` — if the winning entry for a key is a
  tombstone, the whole key is skipped.
- **Deep**: It has to be at the merge layer, not in the child iterators, because a child
  can't know whether _its_ tombstone is the winner. Only the merged view knows the newest
  version. `iterator_test.cpp` pins this: `{a, b, c(deleted), d}` scans as `{a, b, d}`.
- **Code**: `merging_iterator.cpp:94`.

### 17. Walk me through recovery after `kill -9`.

- **Testing**: The recovery path end to end.
- **Short**: Recreate directories, discover and validate every `.sst` per level, replay the
  WAL into a fresh MemTable, reopen the WAL for append.
- **Deep**: SSTables load _before_ replay so a key in both is served from the newer MemTable
  copy. Replay is in file order, which is sequence order because the log is append-only, and
  each record is applied with its original sequence, making replay idempotent. Truncated
  tail → stop; bad CRC → stop; bad payload behind a good CRC → fail. `Open` cost is O(all
  bytes on disk) because every SSTable is read fully into RAM.
- **Code**: `StorageEngine::Open` (`:192`), `Recovery::ReplayWal`.

### 18. Is your engine thread-safe? What would you change?

- **Testing**: Honesty plus a concrete plan.
- **Short**: No. Single-threaded by design — the only mutex in the repo is in the logger.
- **Deep**: Flush and compaction run inline inside `Put`, so writes have a bimodal latency
  profile. To go concurrent I'd need three things: a reference-counted `Version` object so a
  reader holds a stable file set while compaction installs a new one; an atomic MemTable
  handoff so writers move to a fresh table while a background thread flushes the frozen one
  (the `immutable_` slot already exists for exactly this); and a job queue with write stalls
  when immutables pile up. Group commit on the WAL would come along with it.
- **Code**: grep the repo — `src/utils/logger.cpp` is the only hit.

### 19. Why is `Put` latency bimodal, and what's your p99 dominated by?

- **Testing**: Do you understand your own performance profile?
- **Short**: Most puts are a WAL append plus a skip-list insert. The one that trips
  `write_buffer_size` also sorts the MemTable, serializes a file, writes and `fsync`s it,
  and may run one or two whole-level compactions — all synchronously.
- **Deep**: So p99 tracks flush and compaction cost, and it gets _worse_ with larger
  `write_buffer_size` even though larger buffers improve read amplification. Backgrounding
  the flush converts this from a latency spike into a throughput cost. My measured p99/p50
  is about 2.2× at a 1 MiB buffer; that ratio grows with buffer size.
- **Code**: `MaybeFlush` → `FlushImmutable` → `MaybeCompactLevels`, `storage_engine.cpp:261`.

### 20. What's the biggest weakness of this implementation?

- **Testing**: Self-assessment. The question that separates candidates.
- **Short**: Structurally, that whole SSTables are loaded into RAM — memory scales with
  database size, so there is no block cache and reads never touch I/O. Second, compaction
  merges an entire level into one file, so write amplification grows with level size.
- **Deep**: This is the place to tell the debugging story rather than recite a list. I found
  three real defects by writing probes against the built library, not by reading:
  1. **Tombstone resurrection.** Compaction dropped every tombstone it emitted, justified by a
     comment claiming all overlapping files were inputs. They weren't: a tombstone in L0 was
     discarded during the L0→L1 merge while the value it shadowed sat in L1 or L2 and was never
     part of the merge. The key came back from the dead. Fixed by probing the levels below the
     output before discarding — cheap here because every reader is already resident with its
     Bloom filter loaded.
  2. **Sequence reset.** `last_sequence_` was recovered only from the WAL, but a flush deletes
     the WAL, so reopening a fully flushed database restarted the counter at 0 and reissued
     sequences already on disk. The interesting part is that this needed a _second_ defect to
     become visible: the compaction tie-break resolved equal `(key, sequence)` toward the older
     file, contradicting the comment directly above it. Either bug alone was survivable;
     together they silently lost an overwrite. Fixed by persisting `max_sequence` in the footer
     (a format break, `LSM1`→`LSM2`) and flipping the tie-break.
  3. **Non-atomic install.** SSTables were written at their final path, so a crash mid-flush
     left a truncated `.sst` and `Open` rejected it — one interrupted write bricked the whole
     database. Fixed with the standard four syscalls.

  Each fix has a regression test that fails on the old code. The transferable lesson is that
  all three were invisible to a passing test suite because the existing compaction tests never
  reached the dangerous _state_ — they exercised the code path's name, not its precondition.
  And a fourth finding from the benchmarks: the default database directory was `/tmp`, which is
  tmpfs, so `fsync` was a no-op and every durability number was measuring RAM. Re-measured on
  ext4, durable writes are 160 ops/s versus 330,392 — about 2,000×.

## C. Ten "why X instead of Y?" questions

1. **Why LSM instead of a B-tree?** A B-tree must place a key at its sorted position
   immediately — a random page read-modify-write per insert, IOPS-bound. An LSM defers
   placement: append to a log, insert in memory, and batch the sorted placement into
   sequential merges, making writes bandwidth-bound. You pay in read amplification (several
   places to look) and write amplification (rewriting during compaction). Choose LSM for
   write-heavy or ingest workloads; choose a B-tree for read-heavy workloads needing
   predictable point-read latency.
2. **Why a skip list instead of a B-tree for the MemTable?** In RAM there's no block
   structure to exploit; insertion needs no rebalancing, ordered iteration is a level-0
   walk, and the structure is the one that admits a lock-free concurrent version. See Q2.
3. **Why a Bloom filter instead of just the sparse index?** The index tells you _where_ a
   key would be, not _whether_ it exists — you'd still search every file. The filter answers
   "definitely not here" in O(1) with ~1.25 bytes/key at the default, letting a miss skip a
   file entirely. Measured: 2.85M ops/s for absent keys vs 990k for present ones.
4. **Why a Bloom filter instead of storing min/max keys per file?** They solve different
   problems and real engines use both — ranges prune by _interval_, filters prune by
   _membership_. Ranges are nearly free (two keys per file) and I should have added them;
   filters catch the common case where the key falls inside a file's range but isn't present.
5. **Why a WAL instead of writing SSTables directly?** An SSTable write is a large sorted
   batch; doing it per key would mean a random-ish file write per operation. The WAL makes a
   durable write a single sequential append, and the sorted work is amortized over thousands
   of keys at flush time.
6. **Why `fsync` instead of trusting the page cache?** `write()` survives a process crash
   but not power loss. Without `fsync` you can't honestly ack a write as durable. It's an
   option (`sync_writes`) because the trade is real: one device flush per `Put` versus data
   loss of the unsynced tail.
7. **Why immutable SSTables instead of updating files in place?** Lock-free readers, "whole
   file or nothing" crash semantics, sequential writes, and trivially valid caching. The
   price is compaction. See Q11.
8. **Why size-tiered instead of leveled compaction?** Tiered has lower write amplification
   (fewer, bigger merges) at the cost of read and space amplification (more overlapping
   files per level). It's also much simpler to implement, which suited an educational
   project. Caveat honestly: what I built is a file-count trigger over a whole level, not
   true size-tiering, and leveled compaction is the listed next step.
9. **Why a k-way merge heap instead of merging two files at a time?** Pairwise merging does
   log K passes over all the data — the same asymptotic comparison count but K times the
   I/O. A single-pass heap merge reads and writes each byte once, with O(K) memory.
10. **Why `Status`/`StatusOr` instead of exceptions?** Explicit, allocation-light error
    paths in a storage engine's hot loop; `[[nodiscard]]` makes ignoring an error a compile
    warning; and it mirrors LevelDB's API so the code reads familiarly. The cost is
    verbosity — every call site needs an `if (!s.ok()) return s;`.

## D. Ten failure and crash scenario questions

1. **Crash after the WAL write but before the MemTable insert?** Data is safe. Replay
   reinserts it with its original sequence. This is precisely why the WAL precedes the
   MemTable. (`Recovery::ReplayWal`)
2. **Crash between `write()` and `fsync()` with `sync_writes = true`?** The `Put` hadn't
   returned, so the client was never acked. The record may or may not be on disk; either
   outcome is correct because nothing was promised.
3. **Crash during a MemTable flush, with a partial file on disk?** Safe. The partial file is
   a `.sst.tmp` that was never renamed, so `LoadSSTables` ignores it (it filters on the `.sst`
   extension) and deletes it. This used to brick the database: the file was created at its
   final name, so `Open` found a short file, `ParseFooter` failed, and `LoadSSTables` returned
   `Corruption` for the whole database. The fix is the standard four syscalls — write temp,
   `fsync`, `rename`, `fsync` the directory.
4. **Crash after the `.sst` is complete but before the WAL is deleted?** Safe. Replay puts
   those records back in the MemTable, which is consulted before SSTables, so reads return
   the same values. Cost: duplicate data until the next flush.
5. **Crash during compaction, output partly written?** Same as (3): the temp file is
   discarded, and because the inputs are only deleted _after_ the output is installed and
   opened, the pre-compaction state is fully intact.
6. **Crash during compaction, output complete but inputs not yet deleted?** Reads stay
   correct: the input files are in the shallower level and are read first, and they hold the
   same-or-newer versions than the merged output. The cost is duplicated data and leaked
   disk space, with no cleanup pass to reclaim it.
7. **An SSTable is corrupted (bit rot in the data region)?** **Undetected.** Only the
   44 checksummed footer bytes are verified. You'd get a wrong value, or a `Corruption` only if a
   mangled length field happens to run past the end — `DecodeEntryAt` bounds-checks every
   field, so it fails safely rather than reading out of bounds. Per-block CRCs are the fix.
8. **The WAL is truncated mid-record?** Replay reads `crc|len`, sees that `len` runs past
   the buffer, and breaks — keeping every earlier record. Treated as a clean crash
   truncation, which is correct because an incomplete record was never acked.
9. **The WAL has a valid CRC but a garbage payload?** `DecodeWalPayload` returns
   `Corruption` and `Open` fails loudly. Deliberate: it means either a format bug or
   corruption that defeated a 32-bit checksum, neither of which should be silently
   discarded.
10. **Two processes open the same database?** Nothing stops them, and they will corrupt each
    other — both will hand out the same `next_file_number_`, both will write and delete
    files. There's no `LOCK` file and no `flock`. A real engine takes an exclusive lock at
    `Open`.

**Bonus, and a strong thing to volunteer**: _"What happens if you delete a key and then
compact?"_ — walk them through the §8.5 bug, show you found it with a reproduction, and
state the fix. Interviewers remember candidates who bring a bug and a patch plan more than
candidates whose project has no known flaws.

---

# 23. Final architecture diagram

## Write path

```
                 Put(key, value) / Delete(key)
                              │
                              ▼
              ┌───────────────────────────────┐
              │ StorageEngine::Put            │  src/storage_engine.cpp:295
              │  seq = ++last_sequence_       │
              └───────────────┬───────────────┘
                              ▼
        ┌─────────────────────────────────────────────┐
        │ WAL  wal/000001.wal   (O_APPEND, sequential)│
        │  ┌────────┬────────┬────────────────────┐   │
        │  │ crc32  │ length │ payload            │   │
        │  │ u32 LE │ u32 LE │ type|seq|klen|k|   │   │
        │  │        │        │ vlen|v             │   │
        │  └────────┴────────┴────────────────────┘   │
        │  CRC covers  length || payload              │
        └─────────────────────┬───────────────────────┘
                              ▼
                    ┌──────────────────┐
                    │ fsync(fd)        │  only if sync_writes = true
                    └────────┬─────────┘
                             ▼   ◄── DURABILITY BARRIER: ack only after this
        ┌────────────────────────────────────────────────────┐
        │ Active MemTable — skip list, max height 12, p=1/4   │
        │                                                    │
        │  L3  head ──────────────────────────────► null      │
        │  L2  head ─────────► f ──────────────────► null     │
        │  L1  head ──► c ───► f ──────► m ────────► null     │
        │  L0  head ─► a b c d f h m q z ──────────► null     │
        │                                                    │
        │  order: (key asc, sequence desc)                   │
        │  height = f(FNV-1a(key))  ← deterministic          │
        └────────────────────────┬───────────────────────────┘
                                 │ approx_bytes_ >= write_buffer_size ?
                                 ▼ yes
        ┌────────────────────────────────────────────────────┐
        │ Immutable MemTable   (immutable_ = move(memtable_)) │
        │ new empty MemTable installed for writes            │
        │ NOTE: synchronous flush ⇒ this state lasts only     │
        │       for the duration of one call                 │
        └────────────────────────┬───────────────────────────┘
                                 ▼
        ┌────────────────────────────────────────────────────┐
        │ FlushManager → SSTableWriter::Finish               │
        │  1. std::sort  (key asc, seq desc)                 │
        │  2. collapse to newest version per key             │
        │  3. build entire file in one std::string           │
        │  4. write() + fsync() + close()                    │
        └────────────────────────┬───────────────────────────┘
                                 ▼
        ┌────────────────────────────────────────────────────┐
        │ sstables/L0/000007.sst      (immutable)            │
        │ ┌────────────────────────────────────────────────┐ │
        │ │ data entries   klen|key|type|seq|vlen|value ×n │ │
        │ ├────────────────────────────────────────────────┤ │
        │ │ sparse index   klen|key|offset  (every 16th)   │ │
        │ ├────────────────────────────────────────────────┤ │
        │ │ bloom block    bpk|k|nbytes|bits               │ │
        │ ├────────────────────────────────────────────────┤ │
        │ │ footer (48B)   "LSM2"|idx_off|idx_sz|          │ │
        │ │                bloom_off|bloom_sz|count|crc32  │ │
        │ └────────────────────────────────────────────────┘ │
        └────────────────────────┬───────────────────────────┘
                                 ▼
                     RotateWal(): delete + recreate WAL
                                 │
                                 ▼
        ┌────────────────────────────────────────────────────┐
        │ MaybeCompactLevels: for level in 0 .. max_level-1   │
        │   files_in_level >= size_tiered_threshold (4) ?     │
        └────────────────────────┬───────────────────────────┘
                                 ▼ yes
     L0 [f1 f2 f3 f4] ──k-way merge (min-heap)──► L1 [F1]   (inputs deleted)
     L1 [F1 F2 F3 F4] ──k-way merge (min-heap)──► L2 [G1]   (inputs deleted)
     L2 ─────────────── never compacted ───────► grows forever
```

## Read path

```
                          Get(key)
                             │
                             ▼
                 ┌───────────────────────┐
                 │ Active MemTable       │  O(log n) skip-list search
                 └───────────┬───────────┘
                     hit ────┴──── miss
                      │             │
      tombstone? ─────┤             ▼
      yes → NotFound  │   ┌───────────────────────┐
      no  → value     │   │ Immutable MemTable    │  (if present)
                      │   └───────────┬───────────┘
                      │        hit ───┴─── miss
                      │         │           │
                      │         │           ▼
                      │         │  ┌──────────────────────────────────┐
                      │         │  │ for level = L0, L1, L2:          │
                      │         │  │   for file in level (newest 1st) │
                      │         │  └───────────────┬──────────────────┘
                      │         │                  ▼
                      │         │      ┌───────────────────────────┐
                      │         │      │ Bloom filter              │
                      │         │      │ bit_i = (h1+i·h2) mod m   │
                      │         │      │ i < k = ⌊0.69·bpk⌋        │
                      │         │      └────┬──────────────┬───────┘
                      │         │      any bit 0        all bits 1
                      │         │           │                │
                      │         │           ▼                ▼
                      │         │    skip this file   ┌──────────────────────┐
                      │         │    (~99.15% of      │ Sparse index         │
                      │         │     true misses)    │ std::upper_bound,    │
                      │         │                     │ then step back one   │
                      │         │                     │ O(log(n/16))         │
                      │         │                     └──────────┬───────────┘
                      │         │                                ▼
                      │         │                     ┌──────────────────────┐
                      │         │                     │ Interval scan        │
                      │         │                     │ decode entries until │
                      │         │                     │ key found or passed  │
                      │         │                     │ ≤ 16 entries         │
                      │         │                     └──────────┬───────────┘
                      │         │                                ▼
                      │         │                        found? type == kDelete
                      │         │                          ├─ yes → NotFound
                      │         │                          └─ no  → value
                      ▼         ▼                                ▼
                    value     value      all files exhausted → NotFound
```

## Recovery path

```
             process crash / kill -9 / power loss
                             │
                             ▼
                 StorageEngine::Open(options)
                             │
        ┌────────────────────┴────────────────────┐
        │ 1. validate options                     │
        │ 2. EnsureDirectoryLayout (mkdir -p)     │
        └────────────────────┬────────────────────┘
                             ▼
        ┌─────────────────────────────────────────────────────┐
        │ 3. LoadSSTables — SSTable DISCOVERY                 │
        │    for level 0..max_level:                          │
        │      directory_iterator(sstables/L{level})           │
        │      keep *.sst, std::sort by name (= by number)     │
        │      open each: read WHOLE file into RAM,            │
        │        verify "LSM2" magic, verify footer CRC,       │
        │        bounds-check index and bloom regions,         │
        │        parse sparse index, load bloom filter         │
        │      insert reversed ⇒ levels_[L][0] = newest        │
        │    next_file_number_ = max(file stem) + 1            │
        │                                                     │
        │    any corrupt file ⇒ Open fails with Corruption     │
        └────────────────────┬────────────────────────────────┘
                             ▼
        ┌─────────────────────────────────────────────────────┐
        │ 4. Recovery::ReplayWal — WAL REPLAY                 │
        │    read wal/000001.wal whole (ENOENT ⇒ OK)           │
        │    while 8+ bytes remain:                            │
        │      read crc|len                                    │
        │      len runs past EOF?      → break  (torn tail)    │
        │      recomputed crc != crc?  → break  (torn write)   │
        │      decode payload fails?   → Corruption, ABORT     │
        │      apply to MemTable with the record's own seq     │
        │      last_sequence_ = max(last_sequence_, seq)       │
        └────────────────────┬────────────────────────────────┘
                             ▼
        ┌─────────────────────────────────────────────────────┐
        │ 5. MEMTABLE RECONSTRUCTED — identical skip list      │
        │    (heights are a pure function of the key, so the   │
        │     rebuilt structure is byte-for-byte the same)     │
        │ 6. OpenWalWriter — reopen for append, no truncation  │
        │ 7. open_ = true → normal operation resumes           │
        └─────────────────────────────────────────────────────┘

  Known gaps:  no MANIFEST · no atomic rename · no directory fsync
               no file lock · last_sequence_ not restored from SSTables
```

---

# 24. Learning order — how to actually absorb this project

Thirteen stops. Each is: plain-language idea → the technical version → a tiny example →
the exact code to read → algorithm and complexity → questions to test yourself. Read the
files in the order given; each stop only depends on the ones before it.

---

## Stop 1 — Key-value storage basics

**Simply**: A key-value store is a persistent dictionary. `Put` stores, `Get` retrieves,
`Delete` removes, and — because this one keeps keys sorted — you can also scan a range.
"Ordered" is the feature that forces sorted structures everywhere instead of a hash table.

**Technically**: The public contract is six operations returning explicit statuses:
`Put`, `Delete`, `Get`, `Flush`, `Compact`, `NewIterator(start, end)`. Errors travel as
values, not exceptions: `Status` wraps an `ErrorCode` + message, `StatusOr<T>` is a
`std::variant<Status, T>`, and both are `[[nodiscard]]`. Note the deliberate distinction
between "key absent" (`NotFound`, an expected outcome) and "something broke"
(`Corruption`, `IOError`).

**Example**: `Put("a","1")` then `Get("a")` → `StatusOr<std::string>` holding `"1"`;
`Get("zz")` → a `Status` with `IsNotFound()`. `Get` never throws.

**Read**: `include/lsmdb/status.h` (105 lines — read it fully),
`include/lsmdb/entry.h` (27 lines), `include/lsmdb/options.h`,
`include/lsmdb/storage_engine.h`, then `tests/status_engine_test.cpp`.

**Complexity**: O(1) for the wrappers themselves.

**Ask yourself**: Why is `NotFound` a status rather than an empty string? What does
`[[nodiscard]]` buy on `Put`? Why is `StorageEngine` move-only and non-copyable?

---

## Stop 2 — MemTable

**Simply**: Writes land in a sorted structure in memory first, because RAM is thousands of
times faster than disk. A skip list keeps things sorted using "express lanes" that let you
skip ahead instead of walking one node at a time.

**Technically**: A skip list with `kMaxHeight = 12` and promotion probability 1/4, where
height comes from the key's FNV-1a hash instead of an RNG. Order is `(key asc, sequence
desc)`, so all versions of a key are adjacent with the newest first — which is why lookup
needs no version comparison. Nothing is updated in place: an overwrite appends a node.

**Example**: `Put("b",1)`, `Put("a",2)`, `Put("a","1b",4)` gives level-0 order
`a(seq4) → a(seq2) → b(seq1)`. `Get("a")` stops at the first node with `key >= "a"` and
returns `"1b"`.

**Read**: `include/lsmdb/storage/memtable/memtable.h`, then
`src/storage/memtable/memtable.cpp` in this order: `AheadOf` (line 10) →
`HashKey`/`DeterministicHeight` (27, 36) → `FindGreaterOrEqual` (46) → `Put` (65) →
`Get` (147) → the `Iterator` (166+). Then `tests/memtable_test.cpp`.

**Algorithm**: Search descends from the top level, advancing while the next key is smaller,
dropping a level when it would overshoot. Insert does the same walk but records a `prev[]`
node per level, then splices the new node into levels `0..height-1`.

**Complexity**: O(log n) expected search and insert, O(n) worst case; O(n) space including
every superseded version; ~1.33 forward pointers per node on average.

**Ask yourself**: Why does insert compare sequence but search doesn't? What does p = 1/4
imply about expected height? Why is `nodes_` a flat vector of `unique_ptr` rather than
letting nodes own their successors?

---

## Stop 3 — WAL

**Simply**: Memory is lost on a crash, so before touching memory you append the operation
to a log file on disk. On restart you replay the log and you're back where you were.
Appending is fast because the disk head never moves.

**Technically**: One append-only file, `O_APPEND` so writes are atomic with respect to the
offset. Each record is `crc32 | length | payload`, the CRC covering `length || payload` so
the frame is self-validating. `fsync` after each append when `sync_writes` is on. Replay
walks frames and stops at the first bad one, keeping the valid prefix.

**Example**: `Put("k","v")` at sequence 5 produces
`[crc][len=27][type=1][seq=5][klen=1]["k"][vlen=1]["v"]`. Kill the process mid-append and
the trailing partial frame fails its CRC, so replay stops there and keeps everything
before it.

**Read**: `include/lsmdb/storage/wal/wal.h`, then `src/storage/wal/wal.cpp` in this order:
`AppendFixed32/64` (17, 27) → `EncodeWalPayload` (77) → `EncodeWalPhysical` (126) →
`WriteAll` (59) → `Append`/`Sync` (184, 200) → `Replay` (232). Then
`src/utils/crc32.cpp`, `tests/wal_test.cpp`, and `docs/wal_recovery.md`.

**Algorithm**: Framed log with checksums; replay is a linear frame walk with
stop-at-first-bad-record.

**Complexity**: O(k+v) per append plus one `fsync`; replay O(bytes + R log R) for R records
(the log term is the skip-list inserts).

**Ask yourself**: Why must the WAL write precede the MemTable insert? What exactly does
`fsync` guarantee that `write` doesn't? Why is a truncated tail acceptable but a bad payload
fatal?

---

## Stop 4 — Immutable MemTable

**Simply**: When the MemTable fills up, you can't write it to disk while still accepting
writes into it. So you freeze it, start a fresh one, and write the frozen copy out.

**Technically**: `MaybeFlush` moves `memtable_` into `immutable_` and installs a new
MemTable. Reads must check both, and range scans must include both. **Here the flush is
synchronous**, so `immutable_` is only non-null within a single call — the structure is
correct but doesn't yet buy the concurrency it exists for. That's the honest framing.

**Example**: With `write_buffer_size = 256`, the put that pushes `approx_bytes_` past 256
freezes the table, allocates a new one, writes an SSTable, deletes the WAL, and possibly
compacts — all before that `Put` returns.

**Read**: `StorageEngine::MaybeFlush` (`src/storage_engine.cpp:261`), `FlushImmutable`
(`:276`), `GetFromMemTables` (`:340`), and `tests/flush_test.cpp`. Then re-read §13 of this
document.

**Complexity**: O(1) to freeze; the flush itself is O(n log n).

**Ask yourself**: Why does the read path need to check the immutable table at all? What
would a background flush thread need in order to be safe? Why is `Put` latency bimodal?

---

## Stop 5 — SSTable

**Simply**: A sorted, immutable file of key-value pairs, written in one sequential pass.
Once written it never changes, which makes it safe to read without locks and easy to reason
about after a crash.

**Technically**: `[data entries][sparse index][bloom block][40-byte footer]`, little-endian
throughout, footer-first parsing (magic `LSM2` + CRC). The writer buffers all entries,
sorts by `(key asc, seq desc)`, collapses to one version per key, and emits the whole file
as a single `write` + `fsync`. The reader loads the entire file into memory and parses the
footer and index eagerly.

**Example**: Flushing `{a→1, b→2, c→3}` with `sparse_index_interval = 2` produces three
data entries, index entries for `a` and `c`, a Bloom block over all three keys, and a
footer recording `entry_count = 3`.

**Read**: `include/lsmdb/utils/coding.h` first (it's tiny and everything depends on it),
then `include/lsmdb/storage/sstable/sstable_writer.h` →
`src/storage/sstable/sstable_writer.cpp` (`EncodeEntry` at 52, then `Finish` at 67) →
`src/storage/sstable/flush_manager.cpp` (22 lines) →
`src/storage/sstable/sstable_reader.cpp` (`Load` 27, `ParseFooter` 69, `ParseIndex` 106,
`DecodeEntryAt` 127). Then `docs/sstable_format.md` and the two sstable tests.

**Complexity**: Build O(n log n); open O(file size); point lookup O(log(n/16) + 16).

**Ask yourself**: Why a footer and not a header? Why collapse versions at write time? What
memory does `Finish` need, and how would you make it streaming?

---

## Stop 6 — Bloom filter

**Simply**: A compact bit array that can say "definitely not here" or "maybe here". It lets
a lookup skip an entire file without searching it. It never wrongly says "not here", which
is what makes it safe.

**Technically**: `m = n · bits_per_key` bits, `k = ⌊0.69 · bits_per_key⌋` probes at
positions `(h1 + i·h2) mod m`, with `h1` = FNV-1a and `h2` a separate mix forced odd — two
hash passes total regardless of `k`.

**Example**: With `bits_per_key = 10`, k = 6. Inserting `"k5"` sets 6 bits; querying
`"missing"` computes its own 6 positions and almost certainly finds a 0, returning false
immediately. Measured false-positive rate: 0.85%.

**Read**: `src/storage/bloom/bloom_filter.cpp` end to end — all 101 lines. Then
`SSTableReader::Get` lines 156–163 to see the gate in place, and `tests/bloom_test.cpp`.
Then §5.3 here for the FPR table.

**Complexity**: O(k) ≈ O(1) per query; `n · bits_per_key` bits of space (1.25 MB per
million keys at the default).

**Ask yourself**: Derive `k = ln2 · m/n`. Why are two hashes enough for six probes? Why
must tombstone keys be in the filter? What happens if the filter is corrupted?

---

## Stop 7 — Sparse index

**Simply**: Instead of remembering where every key lives, remember where every 16th key
lives. Binary-search that small list to get close, then walk forward a few entries.

**Technically**: `(key, absolute byte offset)` per 16th entry, sorted by construction.
Lookup is `std::upper_bound` then a decrement, giving the last index key `<= target`, then a
sequential decode with an early exit when a decoded key exceeds the target.

**Example**: Index `[(a,0), (c,40), (e,80)]`, looking for `d`: `upper_bound("d")` → `(e,80)`;
step back → `(c,40)`; scan from byte 40; hit `d`, or bail out on `e`.

**Read**: `SSTableWriter::Finish` lines 91–108 (build) and `SSTableReader::Get` lines
165–192 (search). Compare with `Iterator::Seek` at line 204 — same search, different
continuation. Then §6.3 for the combined flow.

**Complexity**: O(log(n/16)) comparisons + ≤16 entry decodes; O(n/16) space.

**Ask yourself**: Why `upper_bound` then decrement instead of `lower_bound`? Why can't you
binary-search _inside_ the interval? What does raising `sparse_index_interval` to 128 do to
each cost?

---

## Stop 8 — The GET path

**Simply**: Look in the newest place first and stop at the first answer. A tombstone counts
as an answer — it means "deleted", not "keep looking".

**Technically**: Active MemTable → immutable → each level L0..L2, files newest-first; per
file Bloom → index → scan. Correctness rests entirely on ordering: `levels_[L]` is
newest-first and levels go shallow-to-deep, so the first hit is the newest version.

**Example**: `Put("x","1")`, `Flush()`, `Put("x","1b")`. Now `x` exists in both the
MemTable and an SSTable; `Get("x")` returns `"1b"` because the MemTable is checked first —
exactly `sstable_reader_test.cpp:74`.

**Read**: `StorageEngine::Get` (`src/storage_engine.cpp:351`) alongside
`GetFromMemTables` (`:340`), then re-read `SSTableReader::Get` with the whole pipeline in
mind.

**Complexity**: O(log n) in memory; on disk O(F·k + log(n/16) + 16) where F is the file
count.

**Ask yourself**: Why must a tombstone terminate the search? What's the worst-case number
of files probed, and what single piece of metadata would cut it? Why is Bloom checked before
the index?

---

## Stop 9 — Compaction

**Simply**: Flushes keep creating files, and reads get slower as files pile up. Compaction
merges several files into one, throwing away versions that nothing can see anymore.

**Technically**: When a level reaches `size_tiered_threshold` files, _all_ of them are
k-way merged via a min-heap into a single file in the next level, and the inputs are
deleted. Duplicate resolution is "first pop for a key wins" thanks to `(key asc, seq desc)`
ordering. Tombstones are dropped — **unsafely**, which is the bug in §8.5.

**Example**: L0 holds four files where the newest has `k1 → v3` and the oldest has
`k1 → v0`. The merge emits `k1 → v3` once. But if a tombstone for `k0` is among them while
an older `k0` still lives in L1, the tombstone is dropped and `k0` comes back.

**Read**: `src/storage/compaction/compaction_manager.cpp` in full (123 lines), especially
`HeapCompare` (20) and the drain loop (67–88). Then `MaybeCompactLevels`
(`storage_engine.cpp:243`), `tests/compaction_test.cpp`, and §8.5–8.6 here.

**Complexity**: O(N log K) merge + O(N log N) redundant re-sort in the writer; reads and
writes all N bytes.

**Ask yourself**: When is dropping a tombstone safe? Why merge oldest-to-newest? Why does a
compaction failure surface as a failed `Put`? What breaks as L2 grows forever?

---

## Stop 10 — L0 / L1 / L2

**Simply**: Files are organized into levels. New files land in L0; merging promotes data
deeper. Deeper levels hold older, larger, more consolidated data.

**Technically**: `levels_` is a vector of vectors sized `max_level + 1`, each newest-first.
`MaybeCompactLevels` iterates `0 .. max_level-1`, so **L2 is never compacted**. Levels are
directory-encoded (`sstables/L0/`, `L1/`, `L2/`); nothing about the level is stored inside a
file. There are no per-level size limits and key ranges overlap freely at every level —
which is why every file must be probed on a read.

**Example**: With threshold 2: `flush, flush` → L0 hits 2 → one file in L1.
Repeat → a second L1 file → L1 hits 2 → one file in L2. L2 then accumulates forever.

**Read**: `StorageEngine::LoadSSTables` (`:127`) to see how levels are reconstructed, the
constructor (`:32`) for sizing, `MaybeCompactLevels` (`:243`) for the loop bound, and
`NextSSTablePath` (`:93`) for naming. Then §8.1 and the theory-vs-implementation table in
§8.6.

**Complexity**: `Get` is O(total files) in the worst case since there's no per-level
pruning.

**Ask yourself**: In real LevelDB, why do L1+ files have non-overlapping key ranges, and
what does that buy? Why is `levels_[L][0]` the newest file, and where does that invariant
get used? What's wrong with never compacting the deepest level?

---

## Stop 11 — Range scan / k-way merge

**Simply**: To scan keys in order you must read from many sorted sources at once. Keep one
"next" candidate per source in a min-heap, always take the smallest, and refill from
whichever source you took it from.

**Technically**: `std::priority_queue` of `{Entry, child_index}` ordered
`(key asc, seq desc, child_index asc)`. Children are the active MemTable, the immutable if
present, and every SSTable in read order. `AdvancePastCurrentKey` pops every source sharing
the current key; `FindNextVisible` skips keys whose winner is a tombstone. Bounds are
`[start, end)`.

**Example**: The three-source walk in §9.3, which produces `A B C D E F G H`.

**Read**: `include/lsmdb/iterator.h`, then
`include/lsmdb/storage/iterator/merging_iterator.h` (note `HeapOrder` and the two
adapters), then `src/storage/iterator/merging_iterator.cpp` in full, then
`StorageEngine::NewIterator` (`:404`) and `tests/iterator_test.cpp`.

**Complexity**: O(N log K) time, O(K) heap space; each `Next` is amortized O(log K).

**Ask yourself**: Why a heap rather than pairwise merging? How are two versions of a key
_within one source_ handled? Why is tombstone filtering at the merge layer instead of in the
children? What happens if you write during a scan?

---

## Stop 12 — Crash recovery

**Simply**: On startup, find the files that already exist, replay whatever the log still
holds, and you're back to the pre-crash state — minus anything that was never durably
written.

**Technically**: Validate options → create directories → discover and fully validate every
SSTable per level (rebuilding `levels_` and `next_file_number_`) → replay the WAL into a
fresh MemTable, tracking `last_sequence_` → reopen the WAL for append. SSTables load first
so a key in both is served from the newer MemTable copy. Replay is idempotent because each
record is applied with its original sequence.

**Example**: `Put("durable","yes")`, `Put("keep","1")`, `Delete("keep")`, then destroy the
engine without `Close`. Reopen: `durable` → `"yes"`, `keep` → `NotFound`,
`LastSequence() == 3`. That's `recovery_test.cpp:19`.

**Read**: `StorageEngine::Open` (`:192`), `LoadSSTables` (`:127`), `RecoverFromWal` (`:123`),
`src/storage/recovery/recovery.cpp` (41 lines), `tests/recovery_test.cpp`,
`tests/robustness_test.cpp`. Then §12.4–12.5 here for the crash matrix and the missing
machinery.

**Complexity**: O(total bytes on disk) — dominated by loading every SSTable into RAM — plus
O(R log R) for replay.

**Ask yourself**: Why load SSTables before replaying? Which four syscalls make a file
installation atomic, and what does each one protect against? Why isn't `fsync` on the file
enough? Where does `last_sequence` come from when the WAL has been deleted? What would a
MANIFEST give you that scanning directories doesn't? Is replay idempotent, and why?

---

## Stop 13 — Performance trade-offs

**Simply**: LSM trees make writes cheap by deferring work, then pay for it later during
compaction and on reads. Every knob here moves cost between write speed, read speed, and
disk space.

**Technically**: Write amplification ≈4× minimum (WAL + L0 + L1 + L2) and worse here
because each compaction rewrites an entire level into one file. Read amplification is
O(files), mitigated only by Bloom filters since there are no per-file key ranges. Space
amplification comes from superseded versions, transient compaction output, and an
uncompacted L2. Memory equals the whole database, because whole files are held resident.
`fsync` dominates everything when enabled — and no benchmark in this repo enables it.

**Example**: 10 bits/key of Bloom costs 1.25 MB per million keys and cuts wasted lookups to
0.85%; 16 bits costs 2 MB and cuts them to 0.036%. Linear memory, exponential accuracy.

**Read**: `docs/tradeoffs.md`, then §18 and §19 here (especially the ten benchmark
limitations), then `benchmarks/bench_main.cpp` with those limitations in mind.

**Ask yourself**: Why is LSM good for write-heavy workloads — in one sentence about
sequential vs random I/O? Which amplification does size-tiered optimize, and which does
leveled? What would change in every published benchmark number if `sync_writes` were true?

---

## After the thirteen stops

Do these three things, in order:

1. **Fix the tombstone bug** (§8.5) and write the regression test that catches it. This is
   the single most valuable hour you can spend on this project, and it converts a flaw into
   the best story you have for an interview.
2. **Persist `max_sequence` in the footer** and restore it in `LoadSSTables` (§10.4).
3. **Add atomic install** — temp file, `fsync`, `rename`, `fsync` the directory — so a crash
   mid-flush can never brick the database.

Then re-run the benchmarks with `sync_writes = true` alongside `false` and update the README
table with both, so the numbers mean something.

If you can explain the write path, the read path, the merge, and the two bugs above from
memory, and you can say precisely why each technique exists and what it costs, you
understand this project better than most people understand the systems they work on.
