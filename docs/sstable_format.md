# SSTable binary format

Little-endian. Magic `LSM1`.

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

Point lookups binary-search the index, then scan forward from the chosen offset until the key is found or passed.

## Bloom filter block

Serialized as:

```
bits_per_key:u32 | num_hashes:u32 | nbytes:u32 | bitset bytes
```

Uses double hashing (FNV-1a + mix). Empty bloom ⇒ treated as “maybe contain”.

## Footer (`kSstFooterSize` bytes)

```
magic[4] = 'L','S','M','1'
index_offset:u64
index_size:u32
bloom_offset:u64
bloom_size:u32
entry_count:u64
crc32:u32          # CRC of all footer bytes except this field
```

Corrupt magic or CRC ⇒ `Status::Corruption` and Open fails.
