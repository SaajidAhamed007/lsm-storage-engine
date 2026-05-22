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
  uint64_t tombstones_dropped{0};
  uint64_t tombstones_kept{0};
};

using LevelTables = std::vector<std::vector<std::shared_ptr<SSTableReader>>>;

class CompactionManager {
public:
  explicit CompactionManager(Options options) : options_(std::move(options)) {}

  // If `level` has >= size_tiered_threshold files, merge them into one SSTable
  // on the next level, delete the inputs, and return the new reader. Returns an
  // empty shared_ptr when there is no work to do.
  //
  // Takes every level because tombstone collection has to consult the levels
  // below the output before it can discard a delete marker.
  [[nodiscard]] StatusOr<std::shared_ptr<SSTableReader>>
  MaybeCompact(int level, LevelTables *levels,
               const std::filesystem::path &db_path,
               uint64_t *next_file_number);

  [[nodiscard]] const CompactionStats &last_stats() const {
    return last_stats_;
  }

private:
  Options options_;
  CompactionStats last_stats_;
};

} // namespace lsmdb
