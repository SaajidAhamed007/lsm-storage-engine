# Engineering trade-offs

## Write amplification

Each key may be rewritten during flush and again during each compaction promotion (L0→L1→L2). Size-tiered compaction batches many files into one merge, trading larger merges for fewer of them compared to leveled compaction.

**Benefit:** sequential disk writes, high Put throughput.  
**Cost:** more bytes written to disk than user payload.

## Read amplification

A point Get may consult MemTable(s) plus several SSTables. Bloom filters eliminate many negative disk scans; sparse indexes avoid full-file scans.

**Benefit:** correct newest-value semantics across versions.  
**Cost:** worst-case multiple file touches without bloom hits.

Measured missing-key reads (~5M ops/s) are much faster than positive SSTable reads because blooms reject early.

## Space amplification

Obsolete versions and tombstones occupy space until compaction drops them. L0 may temporarily hold overlapping files.

**Benefit:** simple immutable files, crash-safe replacement.  
**Cost:** temporary extra disk usage between compactions.

## Sync vs throughput

`sync_writes=true` fsyncs the WAL on every Put — durable but slower. Benchmarks use `sync_writes=false` to measure engine overhead; production-like durability should enable sync (or group commit, a stretch goal).

## Determinism

Skip-list height and Bloom hashes are derived from key content (no RNG), so tests and file layouts are reproducible for the same inputs.
