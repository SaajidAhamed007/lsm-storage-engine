#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/options.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/compaction/compaction_manager.h"
#include "lsmdb/storage/memtable/memtable.h"
#include "lsmdb/storage/sstable/flush_manager.h"
#include "lsmdb/storage/sstable/sstable_reader.h"
#include "lsmdb/storage/wal/wal.h"

namespace lsmdb {

class Iterator {
 public:
  virtual ~Iterator() = default;

  [[nodiscard]] virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(std::string_view key) = 0;
  virtual void Next() = 0;

  [[nodiscard]] virtual std::string_view key() const = 0;
  [[nodiscard]] virtual std::string_view value() const = 0;
  [[nodiscard]] virtual Status status() const = 0;
};

class StorageEngine {
 public:
  StorageEngine() = default;
  StorageEngine(const StorageEngine&) = delete;
  StorageEngine& operator=(const StorageEngine&) = delete;
  StorageEngine(StorageEngine&&) noexcept;
  StorageEngine& operator=(StorageEngine&&) noexcept;
  ~StorageEngine();

  [[nodiscard]] static StatusOr<StorageEngine> Open(const DBOptions& options);

  [[nodiscard]] Status Put(std::string_view key, std::string_view value);
  [[nodiscard]] Status Delete(std::string_view key);
  [[nodiscard]] StatusOr<std::string> Get(std::string_view key) const;
  [[nodiscard]] Status Flush();
  [[nodiscard]] Status Compact();

  [[nodiscard]] std::unique_ptr<Iterator> NewIterator(
      std::string_view start = {}, std::string_view end = {}) const;

  [[nodiscard]] Status Close();
  [[nodiscard]] bool IsOpen() const { return open_; }

  [[nodiscard]] const DBOptions& options() const { return options_; }
  [[nodiscard]] SequenceNumber LastSequence() const { return last_sequence_; }
  [[nodiscard]] std::size_t SSTableCount() const;
  [[nodiscard]] std::size_t LevelFileCount(int level) const;
  [[nodiscard]] bool HasImmutableMemTable() const {
    return immutable_ != nullptr;
  }

 private:
  explicit StorageEngine(DBOptions options);

  [[nodiscard]] Status EnsureDirectoryLayout() const;
  [[nodiscard]] Status RecoverFromWal();
  [[nodiscard]] Status LoadSSTables();
  [[nodiscard]] Status OpenWalWriter();
  [[nodiscard]] Status RotateWal();
  [[nodiscard]] Status MaybeFlush();
  [[nodiscard]] Status FlushImmutable();
  [[nodiscard]] Status MaybeCompactLevels();
  [[nodiscard]] std::filesystem::path WalPath() const;
  [[nodiscard]] std::filesystem::path NextSSTablePath(int level);
  [[nodiscard]] std::optional<Entry> GetFromMemTables(
      std::string_view key) const;

  DBOptions options_;
  bool open_{false};
  SequenceNumber last_sequence_{0};
  uint64_t next_file_number_{1};
  std::unique_ptr<MemTable> memtable_;
  std::unique_ptr<MemTable> immutable_;
  std::unique_ptr<WalWriter> wal_;
  std::unique_ptr<FlushManager> flush_manager_;
  std::unique_ptr<CompactionManager> compaction_manager_;
  // levels_[i] newest-first within the level.
  std::vector<std::vector<std::shared_ptr<SSTableReader>>> levels_;
};

}  // namespace lsmdb
