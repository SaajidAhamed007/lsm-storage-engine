#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/entry.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/bloom/bloom_filter.h"
#include "lsmdb/storage/sstable/sstable_writer.h"

namespace lsmdb {

class SSTableReader {
public:
  SSTableReader() = default;

  [[nodiscard]] static StatusOr<std::shared_ptr<SSTableReader>>
  Open(std::filesystem::path path);

  [[nodiscard]] StatusOr<std::optional<Entry>> Get(std::string_view key) const;

  [[nodiscard]] const std::filesystem::path &path() const { return path_; }
  [[nodiscard]] uint64_t entry_count() const { return footer_.entry_count; }
  [[nodiscard]] SequenceNumber max_sequence() const {
    return footer_.max_sequence;
  }
  [[nodiscard]] const SstFooter &footer() const { return footer_; }
  [[nodiscard]] const std::vector<SstIndexEntry> &index() const {
    return index_;
  }
  [[nodiscard]] uint64_t bloom_rejections() const { return bloom_rejections_; }
  [[nodiscard]] uint64_t bloom_checks() const { return bloom_checks_; }

  class Iterator {
  public:
    Iterator() = default;
    [[nodiscard]] bool Valid() const;
    void SeekToFirst();
    void Seek(std::string_view key);
    void Next();
    [[nodiscard]] Entry entry() const;
    [[nodiscard]] std::string_view key() const;
    [[nodiscard]] std::string_view value() const;
    [[nodiscard]] Status status() const { return status_; }

  private:
    friend class SSTableReader;
    explicit Iterator(const SSTableReader *table);

    void DecodeCurrent();

    const SSTableReader *table_{nullptr};
    std::size_t offset_{0};
    Entry current_;
    bool valid_{false};
    Status status_;
  };

  [[nodiscard]] Iterator NewIterator() const { return Iterator(this); }

private:
  Status Load();
  [[nodiscard]] Status ParseFooter();
  [[nodiscard]] Status ParseIndex();
  [[nodiscard]] Status DecodeEntryAt(std::size_t offset, Entry *out,
                                     std::size_t *next_offset) const;

  std::filesystem::path path_;
  std::string data_;
  SstFooter footer_;
  std::vector<SstIndexEntry> index_;
  BloomFilter bloom_;
  mutable uint64_t bloom_checks_{0};
  mutable uint64_t bloom_rejections_{0};
};

} // namespace lsmdb
