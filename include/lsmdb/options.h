#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace lsmdb {

struct Options {
  // Approximate MemTable size before flush to an SSTable.
  std::size_t write_buffer_size = 4 * 1024 * 1024;  // 4 MiB

  // Bloom filter bits per key (0 disables bloom once implemented).
  int bloom_bits_per_key = 10;

  // Fsync WAL after every write when true.
  bool sync_writes = true;

  // Size-tiered compaction: compact when a level has at least this many files.
  int size_tiered_threshold = 4;

  // Sparse index: emit an index entry every N keys.
  int sparse_index_interval = 16;

  // Restart interval inside SSTable data blocks.
  int block_restart_interval = 16;

  // Maximum LSM level directory (L0 .. Lmax).
  int max_level = 2;
};

struct DBOptions {
  std::filesystem::path db_path{"data"};
  Options options{};
  bool create_if_missing = true;
  bool error_if_exists = false;
};

}  // namespace lsmdb
