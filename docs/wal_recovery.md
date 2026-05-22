# WAL recovery policy

On startup, `lsmdb` replays `data/wal/000001.wal` into the MemTable.

## Physical record

```
crc32 (u32 LE) | length (u32 LE) | payload
```

CRC covers `length || payload`.

## Corruption / crash handling

- If a record header is incomplete at EOF, replay stops. Earlier records are kept.
- If CRC does not match, replay stops at that record (torn write). Earlier
  records are kept. The trailing corrupt bytes are ignored.
- Payload decode errors return `Corruption` and abort Open.

This matches the LevelDB-style "stop at first bad record" recovery model.

## Durability order

Writes always follow:

1. Append WAL record
2. `fsync` (when `sync_writes` is enabled)
3. Insert into MemTable

Acknowledged Puts are therefore present in the WAL before crash recovery.

There is no group commit: one `Put` is one `write` plus one `fsync`. On real storage that caps
durable throughput at roughly one device flush per write (measured: ~160 ops/s on NVMe ext4,
versus ~45,000 ops/s with `sync_writes=false`).

## Rotation

There is a single WAL file, `wal/000001.wal`, and the name is fixed. After a successful flush,
`RotateWal` closes the writer, deletes the file, and reopens it empty — the flushed records are
already in an SSTable, so replaying them is unnecessary. There is no multi-file WAL, no
generation numbering, no size-based rotation, and no log-number-to-SSTable mapping.

A crash between "SSTable installed" and "WAL deleted" is harmless: replay puts those records
back into the MemTable, which is consulted before SSTables, so reads return the same values.

## Sequence numbers

`last_sequence_` is restored from **both** sources: the maximum sequence found during WAL
replay, and the `max_sequence` field in every SSTable footer. The second half matters because
a flush deletes the WAL — recovering from the log alone would restart the counter at 0 and
reissue sequence numbers that already exist on disk.
