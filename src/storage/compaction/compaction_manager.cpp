#include "lsmdb/storage/compaction/compaction_manager.h"

#include <algorithm>
#include <queue>

#include <fmt/format.h>

#include "lsmdb/storage/sstable/sstable_writer.h"
#include "lsmdb/utils/logger.h"

namespace lsmdb {
namespace {

struct HeapItem {
  Entry entry;
  std::size_t table_index;
  SSTableReader::Iterator* it;
};

struct HeapCompare {
  bool operator()(const HeapItem& a, const HeapItem& b) const {
    if (a.entry.key != b.entry.key) {
      return a.entry.key > b.entry.key;  // min-heap by key
    }
    // Higher sequence first (prefer newer).
    if (a.entry.sequence != b.entry.sequence) {
      return a.entry.sequence < b.entry.sequence;
    }
    return a.table_index > b.table_index;
  }
};

}  // namespace

StatusOr<std::shared_ptr<SSTableReader>> CompactionManager::MaybeCompact(
    int level,
    std::vector<std::shared_ptr<SSTableReader>>* level_tables,
    const std::filesystem::path& db_path,
    uint64_t* next_file_number) {
  last_stats_ = {};
  if (level_tables == nullptr ||
      static_cast<int>(level_tables->size()) < options_.size_tiered_threshold) {
    return std::shared_ptr<SSTableReader>{};
  }

  auto inputs = *level_tables;
  // Merge oldest→newest so newer tables win via sequence; tables_ are newest
  // first, so reverse for stable heap seeding.
  std::reverse(inputs.begin(), inputs.end());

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
      // Emit newest version of this key (first time we see it).
      if (top.entry.type == ValueType::kPut) {
        writer.Add(top.entry);
        ++last_stats_.entries_written;
      }
      // Tombstones are dropped during compaction (size-tiered full merge of
      // selected set — safe because all overlapping files for these keys in
      // this level are inputs).
      last_key = top.entry.key;
      have_last = true;
    }

    top.it->Next();
    if (top.it->Valid()) {
      heap.push(HeapItem{top.it->entry(), top.table_index, top.it});
    }
  }

  const int out_level = std::min(level + 1, options_.max_level);
  const auto out_dir =
      db_path / "sstables" / fmt::format("L{}", out_level);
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

  // Delete input files and clear level vector.
  for (const auto& t : *level_tables) {
    std::filesystem::remove(t->path(), ec);
  }
  last_stats_.input_files = static_cast<int>(level_tables->size());
  last_stats_.output_files = 1;
  level_tables->clear();

  LogInfo("compacted {} files at L{} -> {}", last_stats_.input_files, level,
          out_path.string());
  return opened.value();
}

}  // namespace lsmdb
