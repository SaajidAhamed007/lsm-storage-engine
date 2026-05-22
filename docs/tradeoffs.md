# Engineering trade-offs

## Write amplification

Each key is written to the WAL, then to an L0 SSTable, then again on every compaction
promotion — at least 4× with `max_level = 2` before counting repeated merges within a level.

This implementation is worse than either textbook strategy, and it is worth being honest about
why: because a compaction merges an _entire_ level into a _single_ output file, every L0→L1
merge rewrites the whole L1 file. The cost of the Nth compaction therefore grows with N. True
size-tiered compaction merges only similarly sized runs; leveled compaction merges one file
against its overlapping neighbours.

**Benefit:** all writes are sequential, so amplification costs bandwidth rather than seeks.  
**Cost:** many more bytes written than the user payload, growing with level size.

## Read amplification

A point Get may consult both MemTables plus every SSTable in every level. There are no per-file
key ranges, so Bloom filters are the only pruning mechanism.

**Benefit:** correct newest-value semantics across versions.  
**Cost:** O(files) probes; worst case is every filter false-positiving into an index search.

Measured missing-key reads (~2.9M ops/s) are far faster than positive reads because the filter
rejects immediately. Note the mechanism precisely: since whole SSTables are held in RAM, the
Bloom filter is eliminating **CPU scans, not disk I/O**.

## Space amplification

Obsolete versions occupy space until compaction rewrites them, tombstones must be retained
until no deeper level can expose the value they shadow, compaction output briefly coexists with
its inputs, and `max_level` is never compacted so it only grows.

**Benefit:** immutable files, and installation is genuinely crash-safe — files are written to
`.tmp`, `fsync`ed, `rename`d, and the directory `fsync`ed, so a crash leaves either a complete
file or a stray temp file that recovery deletes.  
**Cost:** temporary extra disk usage between compactions, plus tombstones that live longer than
the data they hide.

## Memory

Resident memory is roughly **the size of the database**, because `SSTableReader` loads each file
fully into memory and never evicts. That is why there is no block cache. It also means `Open`
is O(bytes on disk). The MemTable additionally retains every superseded version until flush,
and its size accounting (`key + value + 32`) ignores string capacity and per-node allocations,
so real usage exceeds `write_buffer_size` by a multiple.

## Sync vs throughput

`sync_writes=true` fsyncs the WAL on every Put. With no group commit this is one device flush
per write, and the cost is three orders of magnitude:

| Configuration        | Write throughput | p50      |
| -------------------- | ---------------- | -------- |
| tmpfs, fsync off     | 330,392 ops/s    | 2.4 µs   |
| ext4 NVMe, fsync off | 44,769 ops/s     | 17.0 µs  |
| ext4 NVMe, fsync on  | 160 ops/s        | 6,325 µs |

Two caveats that make published LSM benchmarks easy to misread, and that apply here: the
system temp directory is tmpfs on most Linux setups, so `fsync` there is a no-op — use the
benchmark's `--dir` flag to target real storage. Group commit is the standard fix and is listed
as future work.

## Determinism

Skip-list height and Bloom hashes are derived from key content (no RNG), so tests and file
layouts are reproducible for the same inputs. The trade-off is that a key set which hashes
into short skip-list heights stays that way — you cannot reseed.
