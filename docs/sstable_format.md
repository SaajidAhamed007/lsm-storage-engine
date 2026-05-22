# SSTable binary format

Little-endian. Magic `LSM2`.

> `LSM1` files are not readable: `LSM2` added `max_sequence` to the footer, which changed
> `kSstFooterSize`. Since the footer is located by seeking backwards from EOF, the offsets
> shift and an old file fails the magic check.

## Layout

```
[ data entries ... ]
[ sparse index block ]
[ bloom filter block ]   # may be empty if bloom_bits_per_key == 0
[ footer ]               # fixed size
```

## Data entry

```
key_len:u32 | key | type:u8 | sequence:u64 | value_len:u32 | value
```

`type`: `1 = Put`, `2 = Delete` (tombstone).

Entries are sorted by `(key asc, sequence desc)`. The writer collapses to the newest version per key before writing.

## Sparse index

Every `sparse_index_interval` keys (default 16):

```
key_len:u32 | key | data_offset:u64
```

Point lookups binary-search the index (`std::upper_bound`, then step back one), then scan
forward from the chosen offset until the key is found or passed.

There is **no block layer**: no fixed-size blocks, no restart points, no per-block length or
checksum, and no prefix compression. `Options::block_restart_interval` is currently unused.
The only grouping is implicit — the run of entries between two index entries — so the
post-seek search must be sequential.

## Bloom filter block

Serialized as:

```
bits_per_key:u32 | num_hashes:u32 | nbytes:u32 | bitset bytes
```

Uses double hashing (FNV-1a + mix). Empty bloom ⇒ treated as “maybe contain”.

## Footer (`kSstFooterSize` = 48 bytes)

```
magic[4] = 'L','S','M','2'
index_offset:u64
index_size:u32
bloom_offset:u64
bloom_size:u32
entry_count:u64
max_sequence:u64   # largest sequence in this file; recovered at startup
crc32:u32          # CRC of all footer bytes except this field
```

`max_sequence` is what lets `Open` restore the sequence counter after a flush has deleted the
WAL. Without it the counter restarts at 0 and reissues sequence numbers that already exist
on disk.

## Validation scope

Corrupt magic or footer CRC ⇒ `Status::Corruption`, and `Open` fails.

Be precise about what that does _not_ cover: only the 44 checksummed footer bytes are
verified. There is no per-entry, per-block, or index checksum, so **bit rot inside the data
region is not detected**. Field-level bounds checks in `DecodeEntryAt` keep such a read safe
rather than out-of-bounds, but the value returned may be wrong. Per-block CRCs are listed as
future work.

## Atomic installation

Files are written to `<name>.sst.tmp`, `fsync`ed, `rename`d into place, and then the parent
directory is `fsync`ed. A crash therefore leaves either a complete `.sst` or a stray `.tmp`
that recovery deletes — never a half-written file at a name recovery would try to open.
