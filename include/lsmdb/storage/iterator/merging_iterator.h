#pragma once

#include <memory>
#include <queue>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/entry.h"
#include "lsmdb/iterator.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/memtable/memtable.h"
#include "lsmdb/storage/sstable/sstable_reader.h"

namespace lsmdb {

// Internal source iterator abstraction for merging.
class InternalIterator {
 public:
  virtual ~InternalIterator() = default;
  [[nodiscard]] virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(std::string_view key) = 0;
  virtual void Next() = 0;
  [[nodiscard]] virtual Entry entry() const = 0;
  [[nodiscard]] virtual Status status() const = 0;
};

class MemTableInternalIterator final : public InternalIterator {
 public:
  explicit MemTableInternalIterator(MemTable::Iterator it) : it_(it) {}

  [[nodiscard]] bool Valid() const override { return it_.Valid(); }
  void SeekToFirst() override { it_.SeekToFirst(); }
  void Seek(std::string_view key) override { it_.Seek(key); }
  void Next() override { it_.Next(); }
  [[nodiscard]] Entry entry() const override { return it_.entry(); }
  [[nodiscard]] Status status() const override { return Status::OK(); }

 private:
  MemTable::Iterator it_;
};

class SSTableInternalIterator final : public InternalIterator {
 public:
  explicit SSTableInternalIterator(SSTableReader::Iterator it) : it_(it) {}

  [[nodiscard]] bool Valid() const override { return it_.Valid(); }
  void SeekToFirst() override { it_.SeekToFirst(); }
  void Seek(std::string_view key) override { it_.Seek(key); }
  void Next() override { it_.Next(); }
  [[nodiscard]] Entry entry() const override { return it_.entry(); }
  [[nodiscard]] Status status() const override { return it_.status(); }

 private:
  SSTableReader::Iterator it_;
};

class MergingIterator final : public Iterator {
 public:
  MergingIterator(std::vector<std::unique_ptr<InternalIterator>> children,
                  std::string start, std::string end);

  [[nodiscard]] bool Valid() const override;
  void SeekToFirst() override;
  void Seek(std::string_view key) override;
  void Next() override;
  [[nodiscard]] std::string_view key() const override;
  [[nodiscard]] std::string_view value() const override;
  [[nodiscard]] Status status() const override;

 private:
  struct HeapNode {
    Entry entry;
    std::size_t child_index;
  };

  struct HeapOrder {
    bool operator()(const HeapNode& a, const HeapNode& b) const {
      if (a.entry.key != b.entry.key) {
        return a.entry.key > b.entry.key;
      }
      if (a.entry.sequence != b.entry.sequence) {
        return a.entry.sequence < b.entry.sequence;
      }
      return a.child_index > b.child_index;
    }
  };

  void RebuildHeap(std::string_view target);
  void AdvancePastCurrentKey();
  void FindNextVisible();
  [[nodiscard]] bool InRange() const;

  std::vector<std::unique_ptr<InternalIterator>> children_;
  std::priority_queue<HeapNode, std::vector<HeapNode>, HeapOrder> heap_;
  std::string start_;
  std::string end_;
  Entry current_;
  bool valid_{false};
  Status status_;
};

}  // namespace lsmdb
