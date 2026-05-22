#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "lsmdb/entry.h"
#include "lsmdb/options.h"
#include "lsmdb/status.h"

namespace lsmdb {

// LSM2 added max_sequence to the footer; LSM1 files are not readable.
constexpr char kSstMagic[4] = {'L', 'S', 'M', '2'};
constexpr std::size_t kSstFooterSize =
    4 + 8 + 4 + 8 + 4 + 8 + 8 + 4; // magic + index + bloom + count + seq + crc

struct SstIndexEntry {
  std::string key;
  uint64_t offset{0};
};

struct SstFooter {
  uint64_t index_offset{0};
  uint32_t index_size{0};
  uint64_t bloom_offset{0};
  uint32_t bloom_size{0};
  uint64_t entry_count{0};
  // Largest sequence number stored in this file. Recovered at startup so the
  // engine never reissues a sequence that already exists on disk.
  SequenceNumber max_sequence{0};
  uint32_t crc{0};
};

class SSTableWriter {
public:
  explicit SSTableWriter(Options options);

  void Add(const Entry &entry);
  [[nodiscard]] Status Finish(const std::filesystem::path &path);

  [[nodiscard]] uint64_t entry_count() const { return entries_.size(); }

private:
  Options options_;
  std::vector<Entry> entries_;
};

} // namespace lsmdb
