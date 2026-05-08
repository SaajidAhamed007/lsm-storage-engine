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
