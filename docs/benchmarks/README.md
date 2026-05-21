# Benchmark notes

Machine-local results from:

```bash
./build/benchmarks/lsmdb_bench -n 20000 -o docs/benchmarks/results.csv
```

Configuration highlights:

- `CMAKE_BUILD_TYPE=Release`
- `sync_writes=false` for write/read benches
- Bloom bits-per-key = 10 (default)
- Write buffer 1 MiB (write bench) / 512 KiB (read bench)

See `results.csv` for the raw numbers used in the README table.

Re-run before citing performance in a resume or blog — absolute throughput varies with CPU, disk, and governor settings.
