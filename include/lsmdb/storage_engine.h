#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "lsmdb/options.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/memtable/memtable.h"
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

  [[nodiscard]] std::unique_ptr<Iterator> NewIterator(
      std::string_view start = {}, std::string_view end = {}) const;

  [[nodiscard]] Status Close();
  [[nodiscard]] bool IsOpen() const { return open_; }

  [[nodiscard]] const DBOptions& options() const { return options_; }
  [[nodiscard]] SequenceNumber LastSequence() const { return last_sequence_; }

 private:
  explicit StorageEngine(DBOptions options);

  [[nodiscard]] Status EnsureDirectoryLayout() const;
  [[nodiscard]] Status RecoverFromWal();
  [[nodiscard]] Status OpenWalWriter();
  [[nodiscard]] std::filesystem::path WalPath() const;

  DBOptions options_;
  bool open_{false};
  SequenceNumber last_sequence_{0};
  std::unique_ptr<MemTable> memtable_;
  std::unique_ptr<WalWriter> wal_;
};

}  // namespace lsmdb
