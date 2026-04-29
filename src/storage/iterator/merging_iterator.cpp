#include "lsmdb/storage/iterator/merging_iterator.h"

namespace lsmdb {

MergingIterator::MergingIterator(
    std::vector<std::unique_ptr<InternalIterator>> children, std::string start,
    std::string end)
    : children_(std::move(children)),
      start_(std::move(start)),
      end_(std::move(end)) {
  SeekToFirst();
}

bool MergingIterator::Valid() const { return valid_ && status_.ok(); }

bool MergingIterator::InRange() const {
  if (!valid_) {
    return false;
  }
  if (!end_.empty() && current_.key >= end_) {
    return false;
  }
  return true;
}

void MergingIterator::RebuildHeap(std::string_view target) {
  while (!heap_.empty()) {
    heap_.pop();
  }
  for (std::size_t i = 0; i < children_.size(); ++i) {
    auto& child = children_[i];
    if (target.empty()) {
      child->SeekToFirst();
    } else {
      child->Seek(target);
    }
    if (!child->status().ok()) {
      status_ = child->status();
      valid_ = false;
      return;
    }
    if (child->Valid()) {
      heap_.push(HeapNode{child->entry(), i});
    }
  }
}

void MergingIterator::SeekToFirst() {
  status_ = Status::OK();
  if (!start_.empty()) {
    RebuildHeap(start_);
  } else {
    RebuildHeap({});
  }
  FindNextVisible();
}

void MergingIterator::Seek(std::string_view key) {
  status_ = Status::OK();
  std::string target(key);
  if (!start_.empty() && target < start_) {
    target = start_;
  }
  RebuildHeap(target);
  FindNextVisible();
}

void MergingIterator::AdvancePastCurrentKey() {
  const std::string key = current_.key;
  while (!heap_.empty() && heap_.top().entry.key == key) {
    const auto node = heap_.top();
    heap_.pop();
    auto& child = children_[node.child_index];
    child->Next();
    if (!child->status().ok()) {
      status_ = child->status();
      valid_ = false;
      return;
    }
    if (child->Valid()) {
      heap_.push(HeapNode{child->entry(), node.child_index});
    }
  }
}

void MergingIterator::FindNextVisible() {
  valid_ = false;
  while (!heap_.empty()) {
    current_ = heap_.top().entry;
    if (!end_.empty() && current_.key >= end_) {
      valid_ = false;
      return;
    }
    if (current_.type == ValueType::kDelete) {
      AdvancePastCurrentKey();
      if (!status_.ok()) {
        return;
      }
      continue;
    }
    valid_ = true;
    return;
  }
}

void MergingIterator::Next() {
  if (!valid_) {
    return;
  }
  AdvancePastCurrentKey();
  if (!status_.ok()) {
    valid_ = false;
    return;
  }
  FindNextVisible();
}

std::string_view MergingIterator::key() const { return current_.key; }
std::string_view MergingIterator::value() const { return current_.value; }
Status MergingIterator::status() const { return status_; }

}  // namespace lsmdb
