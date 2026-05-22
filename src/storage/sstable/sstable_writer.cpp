#include "lsmdb/storage/sstable/sstable_writer.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fmt/format.h>

#include "lsmdb/storage/bloom/bloom_filter.h"
#include "lsmdb/utils/coding.h"
#include "lsmdb/utils/crc32.h"
#include "lsmdb/utils/file_util.h"

namespace lsmdb {
namespace {

Status WriteRaw(const std::filesystem::path &path, const std::string &data) {
  const int fd =
      ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Status::IOError(fmt::format("failed to create sstable {}: {}",
                                       path.string(), std::strerror(errno)));
  }
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return Status::IOError(
          fmt::format("sstable write failed: {}", std::strerror(errno)));
    }
    written += static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    ::close(fd);
    return Status::IOError(
        fmt::format("sstable fsync failed: {}", std::strerror(errno)));
  }
  if (::close(fd) != 0) {
    return Status::IOError(
        fmt::format("sstable close failed: {}", std::strerror(errno)));
  }
  return Status::OK();
}

// Installs the file atomically: a crash can leave a stale `.tmp` behind, but
// never a half-written `.sst` at a name that recovery will try to open.
Status WriteFile(const std::filesystem::path &path, const std::string &data) {
  auto temp = path;
  temp += kSstTempSuffix;

  if (Status s = WriteRaw(temp, data); !s.ok()) {
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    return s;
  }

  std::error_code ec;
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    return Status::IOError(fmt::format("failed to install sstable {}: {}",
                                       path.string(), ec.message()));
  }

  // Without this the rename itself may not survive a power loss.
  return SyncDirectory(path.parent_path());
}

void EncodeEntry(std::string *dst, const Entry &e) {
  PutFixed32(dst, static_cast<uint32_t>(e.key.size()));
  dst->append(e.key);
  dst->push_back(static_cast<char>(e.type));
  PutFixed64(dst, e.sequence);
  PutFixed32(dst, static_cast<uint32_t>(e.value.size()));
  dst->append(e.value);
}

} // namespace

SSTableWriter::SSTableWriter(Options options) : options_(std::move(options)) {}

void SSTableWriter::Add(const Entry &entry) { entries_.push_back(entry); }

Status SSTableWriter::Finish(const std::filesystem::path &path) {
  // Keep newest version per key for the flushed table view, preserving order.
  std::sort(entries_.begin(), entries_.end(),
            [](const Entry &a, const Entry &b) {
              if (a.key != b.key) {
                return a.key < b.key;
              }
              return a.sequence > b.sequence;
            });

  std::vector<Entry> collapsed;
  collapsed.reserve(entries_.size());
  for (const auto &e : entries_) {
    if (!collapsed.empty() && collapsed.back().key == e.key) {
      continue;
    }
    collapsed.push_back(e);
  }
  entries_ = std::move(collapsed);

  std::string file;
  std::vector<SstIndexEntry> index;
  const int interval = std::max(1, options_.sparse_index_interval);

  for (std::size_t i = 0; i < entries_.size(); ++i) {
    if (i % static_cast<std::size_t>(interval) == 0) {
      SstIndexEntry ie;
      ie.key = entries_[i].key;
      ie.offset = file.size();
      index.push_back(std::move(ie));
    }
    EncodeEntry(&file, entries_[i]);
  }

  const uint64_t index_offset = file.size();
  for (const auto &ie : index) {
    PutFixed32(&file, static_cast<uint32_t>(ie.key.size()));
    file.append(ie.key);
    PutFixed64(&file, ie.offset);
  }
  const uint32_t index_size = static_cast<uint32_t>(file.size() - index_offset);

  const uint64_t bloom_offset = file.size();
  uint32_t bloom_size = 0;
  if (options_.bloom_bits_per_key > 0 && !entries_.empty()) {
    BloomFilter bloom(entries_.size(), options_.bloom_bits_per_key);
    for (const auto &e : entries_) {
      bloom.Insert(e.key);
    }
    const std::string bloom_bytes = bloom.Serialize();
    file.append(bloom_bytes);
    bloom_size = static_cast<uint32_t>(bloom_bytes.size());
  }

  SequenceNumber max_sequence = 0;
  for (const auto &e : entries_) {
    max_sequence = std::max(max_sequence, e.sequence);
  }

  std::string footer;
  footer.append(kSstMagic, 4);
  PutFixed64(&footer, index_offset);
  PutFixed32(&footer, index_size);
  PutFixed64(&footer, bloom_offset);
  PutFixed32(&footer, bloom_size);
  PutFixed64(&footer, entries_.size());
  PutFixed64(&footer, max_sequence);
  const uint32_t crc = Crc32(footer);
  PutFixed32(&footer, crc);
  file.append(footer);

  return WriteFile(path, file);
}

} // namespace lsmdb
