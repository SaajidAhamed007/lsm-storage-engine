#pragma once

#include <filesystem>
#include <memory>
#include <vector>

#include "lsmdb/options.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/sstable/sstable_reader.h"

namespace lsmdb {

struct CompactionStats {
  int input_files{0};
  int output_files{0};
  uint64_t entries_written{0};
};

class CompactionManager {
 public:
  explicit CompactionManager(Options options) : options_(std::move(options)) {}

  // If a level has >= size_tiered_threshold files, merge them into one SSTable
  // on the next level (or same max level), delete inputs, and return the new
  // reader. Returns nullopt StatusOr empty shared_ptr when no work.
  [[nodiscard]] StatusOr<std::shared_ptr<SSTableReader>> MaybeCompact(
      int level,
      std::vector<std::shared_ptr<SSTableReader>>* level_tables,
      const std::filesystem::path& db_path,
      uint64_t* next_file_number);

  [[nodiscard]] const CompactionStats& last_stats() const { return last_stats_; }

 private:
  Options options_;
  CompactionStats last_stats_;
};

}  // namespace lsmdb
