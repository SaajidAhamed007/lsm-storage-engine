#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/entry.h"
#include "lsmdb/status.h"

namespace lsmdb {

class MemTable {
 public:
  static constexpr int kMaxHeight = 12;

  MemTable();
  ~MemTable();

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  void Put(std::string_view key, std::string_view value, SequenceNumber seq);
  void Delete(std::string_view key, SequenceNumber seq);

  [[nodiscard]] std::optional<Entry> Get(std::string_view key) const;
  [[nodiscard]] StatusOr<std::string> GetValue(std::string_view key) const;

  [[nodiscard]] std::size_t ApproximateMemoryUsage() const {
    return approx_bytes_;
  }
  [[nodiscard]] std::size_t size() const { return entry_count_; }
  [[nodiscard]] bool empty() const { return entry_count_ == 0; }

 private:
  struct Node {
    Entry entry;
    int height{1};
    std::vector<Node*> next;

    explicit Node(Entry e, int h)
        : entry(std::move(e)),
          height(h),
          next(static_cast<std::size_t>(h), nullptr) {}
  };

 public:
  class Iterator {
   public:
    Iterator() = default;

    [[nodiscard]] bool Valid() const;
    void SeekToFirst();
    void Seek(std::string_view key);
    void Next();

    [[nodiscard]] std::string_view key() const;
    [[nodiscard]] std::string_view value() const;
    [[nodiscard]] SequenceNumber sequence() const;
    [[nodiscard]] ValueType type() const;
    [[nodiscard]] Entry entry() const;

   private:
    friend class MemTable;
    explicit Iterator(const MemTable* table);

    const MemTable* table_{nullptr};
    Node* node_{nullptr};
  };

  [[nodiscard]] Iterator NewIterator() const { return Iterator(this); }

 private:
  [[nodiscard]] static int DeterministicHeight(std::string_view key);
  [[nodiscard]] static uint64_t HashKey(std::string_view key);

  Node* FindGreaterOrEqual(std::string_view key,
                           std::vector<Node*>* prev) const;

  Node* head_;
  int current_height_{1};
  std::size_t entry_count_{0};
  std::size_t approx_bytes_{0};
  std::vector<std::unique_ptr<Node>> nodes_;
};

}  // namespace lsmdb
