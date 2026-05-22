#include "lsmdb/storage/compaction/compaction_manager.h"

#include <algorithm>
#include <queue>
#include <string_view>

#include <fmt/format.h>

#include "lsmdb/storage/sstable/sstable_writer.h"
#include "lsmdb/utils/file_util.h"
#include "lsmdb/utils/logger.h"

namespace lsmdb {
namespace {

struct HeapItem {
  Entry entry;
  std::size_t table_index;
  SSTableReader::Iterator *it;
};

struct HeapCompare {
  bool operator()(const HeapItem &a, const HeapItem &b) const {
    if (a.entry.key != b.entry.key) {
      return a.entry.key > b.entry.key; // min-heap by key
    }
    // Higher sequence first (prefer newer).
    if (a.entry.sequence != b.entry.sequence) {
      return a.entry.sequence < b.entry.sequence;
    }
    // Sequences can collide across files. Inputs are ordered newest first, so
    // the lower index is the newer table and must win.
    return a.table_index > b.table_index;
  }
};

// A tombstone is only redundant once nothing below it can still expose an older
// version of the key. The inputs are exactly one level and the output lands
// below them, so every deeper level has to be consulted. Those readers are
// already resident, and each one rejects the key with a bloom probe in the
// common case.
StatusOr<bool> NoOlderVersionBelow(const LevelTables &levels, int from_level,
                                   std::string_view key) {
  for (std::size_t level = static_cast<std::size_t>(from_level);
       level < levels.size(); ++level) {
    for (const auto &table : levels[level]) {
      auto found = table->Get(key);
      if (!found.ok()) {
        return found.status();
      }
      if (found.value().has_value()) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

StatusOr<std::shared_ptr<SSTableReader>>
CompactionManager::MaybeCompact(int level, LevelTables *levels,
                                const std::filesystem::path &db_path,
                                uint64_t *next_file_number) {
  last_stats_ = {};
  if (levels == nullptr || level < 0 ||
      static_cast<std::size_t>(level) >= levels->size()) {
    return std::shared_ptr<SSTableReader>{};
  }
  auto *level_tables = &(*levels)[static_cast<std::size_t>(level)];
  if (static_cast<int>(level_tables->size()) < options_.size_tiered_threshold) {
    return std::shared_ptr<SSTableReader>{};
  }

  const int out_level = std::min(level + 1, options_.max_level);
  // Every level deeper than the inputs is untouched by this merge, including
  // the files already sitting in the output level, so those are what can still
  // hold shadowed data. When there is no deeper level, dropping is always safe.
  const int probe_from = level + 1;

  // Newest first, matching the read order, so the heap tie-break picks the
  // newer table when two files share a sequence number.
  const auto inputs = *level_tables;

  std::vector<SSTableReader::Iterator> iters;
  iters.reserve(inputs.size());
  std::priority_queue<HeapItem, std::vector<HeapItem>, HeapCompare> heap;

  for (std::size_t i = 0; i < inputs.size(); ++i) {
    iters.push_back(inputs[i]->NewIterator());
    iters.back().SeekToFirst();
    if (iters.back().Valid()) {
      heap.push(HeapItem{iters.back().entry(), i, &iters.back()});
    }
  }

  SSTableWriter writer(options_);
  std::string last_key;
  bool have_last = false;

  while (!heap.empty()) {
    auto top = heap.top();
    heap.pop();

    if (!have_last || top.entry.key != last_key) {
      // First sighting of this key is its newest version; older ones are
      // skipped below via last_key.
      if (top.entry.type == ValueType::kPut) {
        writer.Add(top.entry);
        ++last_stats_.entries_written;
      } else {
        auto droppable =
            NoOlderVersionBelow(*levels, probe_from, top.entry.key);
        if (!droppable.ok()) {
          return droppable.status();
        }
        if (droppable.value()) {
          ++last_stats_.tombstones_dropped;
        } else {
          // Carry the tombstone forward, otherwise the value it shadows in a
          // deeper level becomes visible again.
          writer.Add(top.entry);
          ++last_stats_.entries_written;
          ++last_stats_.tombstones_kept;
        }
      }
      last_key = top.entry.key;
      have_last = true;
    }

    top.it->Next();
    if (top.it->Valid()) {
      heap.push(HeapItem{top.it->entry(), top.table_index, top.it});
    }
  }

  const auto out_dir = db_path / "sstables" / fmt::format("L{}", out_level);
  std::error_code ec;
  std::filesystem::create_directories(out_dir, ec);
  if (ec) {
    return Status::IOError(ec.message());
  }

  const auto out_path =
      out_dir / fmt::format("{:06}.sst", (*next_file_number)++);
  if (Status s = writer.Finish(out_path); !s.ok()) {
    return s;
  }

  auto opened = SSTableReader::Open(out_path);
  if (!opened.ok()) {
    return opened.status();
  }

  // Only now are the inputs redundant. A crash before this point leaves them in
  // place, which costs disk space but keeps reads correct.
  last_stats_.input_files = static_cast<int>(level_tables->size());
  last_stats_.output_files = 1;
  for (const auto &t : *level_tables) {
    std::filesystem::remove(t->path(), ec);
    if (ec) {
      LogWarn("failed to remove compacted input {}: {}", t->path().string(),
              ec.message());
      ec.clear();
    }
  }
  level_tables->clear();
  if (Status s =
          SyncDirectory(db_path / "sstables" / fmt::format("L{}", level));
      !s.ok()) {
    return s;
  }

  LogInfo("compacted {} files at L{} -> {} ({} entries, {} tombstones dropped, "
          "{} kept)",
          last_stats_.input_files, level, out_path.string(),
          last_stats_.entries_written, last_stats_.tombstones_dropped,
          last_stats_.tombstones_kept);
  return opened.value();
}

} // namespace lsmdb
