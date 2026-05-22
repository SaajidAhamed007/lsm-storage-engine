#include "lsmdb/storage/sstable/sstable_reader.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fmt/format.h>

#include "lsmdb/utils/coding.h"
#include "lsmdb/utils/crc32.h"

namespace lsmdb {

StatusOr<std::shared_ptr<SSTableReader>>
SSTableReader::Open(std::filesystem::path path) {
  auto reader = std::shared_ptr<SSTableReader>(new SSTableReader());
  reader->path_ = std::move(path);
  if (Status s = reader->Load(); !s.ok()) {
    return s;
  }
  return reader;
}

Status SSTableReader::Load() {
  const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Status::IOError(fmt::format("failed to open sstable {}: {}",
                                       path_.string(), std::strerror(errno)));
  }
  data_.clear();
  char buf[64 * 1024];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return Status::IOError(
          fmt::format("sstable read failed: {}", std::strerror(errno)));
    }
    if (n == 0) {
      break;
    }
    data_.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);

  if (data_.size() < kSstFooterSize) {
    return Status::Corruption("sstable too small");
  }
  if (Status s = ParseFooter(); !s.ok()) {
    return s;
  }
  if (footer_.bloom_size > 0) {
    if (footer_.bloom_offset + footer_.bloom_size >
        data_.size() - kSstFooterSize) {
      return Status::Corruption("sstable bloom out of range");
    }
    bloom_ = BloomFilter::Deserialize(std::string_view(
        data_.data() + footer_.bloom_offset, footer_.bloom_size));
  }
  return ParseIndex();
}

Status SSTableReader::ParseFooter() {
  const std::string_view footer_view(
      data_.data() + data_.size() - kSstFooterSize, kSstFooterSize);
  if (footer_view.substr(0, 4) != std::string_view(kSstMagic, 4)) {
    return Status::Corruption(
        fmt::format("bad sstable magic in {} (expected LSM1)", path_.string()));
  }
  std::string_view body = footer_view.substr(0, kSstFooterSize - 4);
  const uint32_t expected = Crc32(body);
  std::size_t off = 4;
  if (!GetFixed64(footer_view, &off, &footer_.index_offset) ||
      !GetFixed32(footer_view, &off, &footer_.index_size) ||
      !GetFixed64(footer_view, &off, &footer_.bloom_offset) ||
      !GetFixed32(footer_view, &off, &footer_.bloom_size) ||
      !GetFixed64(footer_view, &off, &footer_.entry_count) ||
      !GetFixed64(footer_view, &off, &footer_.max_sequence) ||
      !GetFixed32(footer_view, &off, &footer_.crc)) {
    return Status::Corruption(
        fmt::format("truncated sstable footer in {}", path_.string()));
  }
  if (footer_.crc != expected) {
    return Status::Corruption(fmt::format(
        "sstable footer crc mismatch in {} (stored={:#x} computed={:#x})",
        path_.string(), footer_.crc, expected));
  }
  if (footer_.index_offset + footer_.index_size >
      data_.size() - kSstFooterSize) {
    return Status::Corruption(
        fmt::format("sstable index out of range in {}", path_.string()));
  }
  if (footer_.bloom_size > 0 && footer_.bloom_offset + footer_.bloom_size >
                                    data_.size() - kSstFooterSize) {
    return Status::Corruption(
        fmt::format("sstable bloom out of range in {}", path_.string()));
  }
  return Status::OK();
}

Status SSTableReader::ParseIndex() {
  index_.clear();
  std::size_t off = static_cast<std::size_t>(footer_.index_offset);
  const std::size_t end = off + footer_.index_size;
  while (off < end) {
    uint32_t key_len = 0;
    if (!GetFixed32(data_, &off, &key_len)) {
      return Status::Corruption("bad index key length");
    }
    SstIndexEntry ie;
    if (!GetBytes(data_, &off, key_len, &ie.key)) {
      return Status::Corruption("bad index key");
    }
    if (!GetFixed64(data_, &off, &ie.offset)) {
      return Status::Corruption("bad index offset");
    }
    index_.push_back(std::move(ie));
  }
  return Status::OK();
}

Status SSTableReader::DecodeEntryAt(std::size_t offset, Entry *out,
                                    std::size_t *next_offset) const {
  std::size_t off = offset;
  uint32_t key_len = 0;
  if (!GetFixed32(data_, &off, &key_len)) {
    return Status::Corruption("truncated entry key length");
  }
  if (!GetBytes(data_, &off, key_len, &out->key)) {
    return Status::Corruption("truncated entry key");
  }
  if (off >= data_.size()) {
    return Status::Corruption("truncated entry type");
  }
  out->type = static_cast<ValueType>(static_cast<uint8_t>(data_[off]));
  ++off;
  if (!GetFixed64(data_, &off, &out->sequence)) {
    return Status::Corruption("truncated entry sequence");
  }
  uint32_t value_len = 0;
  if (!GetFixed32(data_, &off, &value_len)) {
    return Status::Corruption("truncated entry value length");
  }
  if (!GetBytes(data_, &off, value_len, &out->value)) {
    return Status::Corruption("truncated entry value");
  }
  *next_offset = off;
  return Status::OK();
}

StatusOr<std::optional<Entry>> SSTableReader::Get(std::string_view key) const {
  if (!bloom_.empty()) {
    ++bloom_checks_;
    if (!bloom_.MayContain(key)) {
      ++bloom_rejections_;
      return std::optional<Entry>(std::nullopt);
    }
  }

  std::size_t start = 0;
  if (!index_.empty()) {
    auto it = std::upper_bound(
        index_.begin(), index_.end(), key,
        [](std::string_view k, const SstIndexEntry &e) { return k < e.key; });
    if (it != index_.begin()) {
      --it;
    }
    start = static_cast<std::size_t>(it->offset);
  }

  const std::size_t data_end = static_cast<std::size_t>(footer_.index_offset);
  std::size_t off = start;
  while (off < data_end) {
    Entry e;
    std::size_t next = 0;
    if (Status s = DecodeEntryAt(off, &e, &next); !s.ok()) {
      return s;
    }
    if (e.key == key) {
      return std::optional<Entry>(std::move(e));
    }
    if (e.key > key) {
      return std::optional<Entry>(std::nullopt);
    }
    off = next;
  }
  return std::optional<Entry>(std::nullopt);
}

SSTableReader::Iterator::Iterator(const SSTableReader *table) : table_(table) {}

bool SSTableReader::Iterator::Valid() const { return valid_; }

void SSTableReader::Iterator::SeekToFirst() {
  offset_ = 0;
  DecodeCurrent();
}

void SSTableReader::Iterator::Seek(std::string_view key) {
  std::size_t start = 0;
  if (!table_->index_.empty()) {
    auto it = std::upper_bound(
        table_->index_.begin(), table_->index_.end(), key,
        [](std::string_view k, const SstIndexEntry &e) { return k < e.key; });
    if (it != table_->index_.begin()) {
      --it;
    }
    start = static_cast<std::size_t>(it->offset);
  }
  offset_ = start;
  const std::size_t data_end =
      static_cast<std::size_t>(table_->footer_.index_offset);
  valid_ = false;
  while (offset_ < data_end) {
    std::size_t next = 0;
    status_ = table_->DecodeEntryAt(offset_, &current_, &next);
    if (!status_.ok()) {
      valid_ = false;
      return;
    }
    if (current_.key >= key) {
      valid_ = true;
      offset_ = next;
      return;
    }
    offset_ = next;
  }
  valid_ = false;
}

void SSTableReader::Iterator::Next() {
  if (!valid_) {
    return;
  }
  DecodeCurrent();
}

void SSTableReader::Iterator::DecodeCurrent() {
  const std::size_t data_end =
      static_cast<std::size_t>(table_->footer_.index_offset);
  if (offset_ >= data_end) {
    valid_ = false;
    return;
  }
  std::size_t next = 0;
  status_ = table_->DecodeEntryAt(offset_, &current_, &next);
  if (!status_.ok()) {
    valid_ = false;
    return;
  }
  offset_ = next;
  valid_ = true;
}

Entry SSTableReader::Iterator::entry() const { return current_; }
std::string_view SSTableReader::Iterator::key() const { return current_.key; }
std::string_view SSTableReader::Iterator::value() const {
  return current_.value;
}

} // namespace lsmdb
