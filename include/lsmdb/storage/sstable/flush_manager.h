#pragma once

#include <memory>

#include "lsmdb/options.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/memtable/memtable.h"
#include "lsmdb/storage/sstable/sstable_reader.h"
#include "lsmdb/storage/sstable/sstable_writer.h"

namespace lsmdb {

// Flushes an immutable MemTable into an L0 SSTable file.
class FlushManager {
 public:
  explicit FlushManager(Options options) : options_(std::move(options)) {}

  [[nodiscard]] StatusOr<std::shared_ptr<SSTableReader>> FlushToFile(
      MemTable& table, const std::filesystem::path& path) const;

 private:
  Options options_;
};

}  // namespace lsmdb
