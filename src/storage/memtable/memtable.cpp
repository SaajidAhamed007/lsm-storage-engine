#include "lsmdb/storage/memtable/memtable.h"

#include <cassert>

namespace lsmdb {
namespace {

// True if `a` should appear before `b` in MemTable order:
// user_key ascending, then sequence descending.
bool AheadOf(const Entry& a, const Entry& b) {
  if (a.key != b.key) {
    return a.key < b.key;
  }
  return a.sequence > b.sequence;
}

}  // namespace

MemTable::MemTable() {
  Entry head_entry;
  head_ = new Node(std::move(head_entry), kMaxHeight);
  nodes_.emplace_back(head_);
}

MemTable::~MemTable() = default;

uint64_t MemTable::HashKey(std::string_view key) {
  uint64_t hash = 14695981039346656037ull;
  for (unsigned char c : key) {
    hash ^= static_cast<uint64_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

int MemTable::DeterministicHeight(std::string_view key) {
  uint64_t h = HashKey(key);
  int height = 1;
  while (height < kMaxHeight && (h & 0x3u) == 0u) {
    ++height;
    h >>= 2;
  }
  return height;
}

MemTable::Node* MemTable::FindGreaterOrEqual(std::string_view key,
                                             std::vector<Node*>* prev) const {
  Node* x = head_;
  for (int level = current_height_ - 1; level >= 0; --level) {
    while (true) {
      Node* next = x->next[static_cast<std::size_t>(level)];
      if (next != nullptr && next->entry.key < key) {
        x = next;
        continue;
      }
      break;
    }
    if (prev != nullptr) {
      (*prev)[static_cast<std::size_t>(level)] = x;
    }
  }
  return x->next[0];
}

void MemTable::Put(std::string_view key, std::string_view value,
                   SequenceNumber seq) {
  Entry e;
  e.key = std::string(key);
  e.value = std::string(value);
  e.sequence = seq;
  e.type = ValueType::kPut;

  const int height = DeterministicHeight(key);
  std::vector<Node*> prev(static_cast<std::size_t>(kMaxHeight), nullptr);

  Node* x = head_;
  for (int level = current_height_ - 1; level >= 0; --level) {
    while (true) {
      Node* next = x->next[static_cast<std::size_t>(level)];
      if (next != nullptr && AheadOf(next->entry, e)) {
        x = next;
        continue;
      }
      break;
    }
    prev[static_cast<std::size_t>(level)] = x;
  }
  if (height > current_height_) {
    for (int i = current_height_; i < height; ++i) {
      prev[static_cast<std::size_t>(i)] = head_;
    }
    current_height_ = height;
  }

  auto node = std::make_unique<Node>(std::move(e), height);
  Node* n = node.get();
  for (int i = 0; i < height; ++i) {
    n->next[static_cast<std::size_t>(i)] =
        prev[static_cast<std::size_t>(i)]->next[static_cast<std::size_t>(i)];
    prev[static_cast<std::size_t>(i)]->next[static_cast<std::size_t>(i)] = n;
  }
  approx_bytes_ += key.size() + value.size() + 32;
  ++entry_count_;
  nodes_.push_back(std::move(node));
}

void MemTable::Delete(std::string_view key, SequenceNumber seq) {
  Entry e;
  e.key = std::string(key);
  e.sequence = seq;
  e.type = ValueType::kDelete;

  const int height = DeterministicHeight(key);
  std::vector<Node*> prev(static_cast<std::size_t>(kMaxHeight), nullptr);

  Node* x = head_;
  for (int level = current_height_ - 1; level >= 0; --level) {
    while (true) {
      Node* next = x->next[static_cast<std::size_t>(level)];
      if (next != nullptr && AheadOf(next->entry, e)) {
        x = next;
        continue;
      }
      break;
    }
    prev[static_cast<std::size_t>(level)] = x;
  }
  if (height > current_height_) {
    for (int i = current_height_; i < height; ++i) {
      prev[static_cast<std::size_t>(i)] = head_;
    }
    current_height_ = height;
  }

  auto node = std::make_unique<Node>(std::move(e), height);
  Node* n = node.get();
  for (int i = 0; i < height; ++i) {
    n->next[static_cast<std::size_t>(i)] =
        prev[static_cast<std::size_t>(i)]->next[static_cast<std::size_t>(i)];
    prev[static_cast<std::size_t>(i)]->next[static_cast<std::size_t>(i)] = n;
  }
  approx_bytes_ += key.size() + 32;
  ++entry_count_;
  nodes_.push_back(std::move(node));
}

std::optional<Entry> MemTable::Get(std::string_view key) const {
  Node* x = FindGreaterOrEqual(key, nullptr);
  if (x == nullptr || x->entry.key != key) {
    return std::nullopt;
  }
  return x->entry;
}

StatusOr<std::string> MemTable::GetValue(std::string_view key) const {
  auto entry = Get(key);
  if (!entry.has_value()) {
    return Status::NotFound("key not found");
  }
  if (entry->IsTombstone()) {
    return Status::NotFound("key deleted");
  }
  return entry->value;
}

MemTable::Iterator::Iterator(const MemTable* table) : table_(table) {}

bool MemTable::Iterator::Valid() const { return node_ != nullptr; }

void MemTable::Iterator::SeekToFirst() {
  node_ = table_->head_->next[0];
}

void MemTable::Iterator::Seek(std::string_view key) {
  node_ = table_->FindGreaterOrEqual(key, nullptr);
}

void MemTable::Iterator::Next() {
  assert(Valid());
  node_ = node_->next[0];
}

std::string_view MemTable::Iterator::key() const {
  assert(Valid());
  return node_->entry.key;
}

std::string_view MemTable::Iterator::value() const {
  assert(Valid());
  return node_->entry.value;
}

SequenceNumber MemTable::Iterator::sequence() const {
  assert(Valid());
  return node_->entry.sequence;
}

ValueType MemTable::Iterator::type() const {
  assert(Valid());
  return node_->entry.type;
}

Entry MemTable::Iterator::entry() const {
  assert(Valid());
  return node_->entry;
}

}  // namespace lsmdb
