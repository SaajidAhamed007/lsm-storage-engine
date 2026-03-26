#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/entry.h"
#include "lsmdb/status.h"

namespace lsmdb {

enum class WalRecordType : uint8_t {
  kPut = 1,
  kDelete = 2,
};

struct WalRecord {
  WalRecordType type{WalRecordType::kPut};
  SequenceNumber sequence{0};
  std::string key;
  std::string value;
};

// Encode/decode helpers for the on-disk WAL record payload (excluding CRC).
[[nodiscard]] std::string EncodeWalPayload(const WalRecord& record);
[[nodiscard]] Status DecodeWalPayload(std::string_view payload, WalRecord* out);

// Full physical record: crc32(u32 LE) | length(u32 LE) | payload
[[nodiscard]] std::string EncodeWalPhysical(const WalRecord& record);

class WalWriter {
 public:
  WalWriter() = default;
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;
  WalWriter(WalWriter&&) noexcept;
  WalWriter& operator=(WalWriter&&) noexcept;
  ~WalWriter();

  [[nodiscard]] static StatusOr<WalWriter> Open(std::string path,
                                                bool sync_writes);

  [[nodiscard]] Status Append(const WalRecord& record);
  [[nodiscard]] Status Sync();
  [[nodiscard]] Status Close();

  [[nodiscard]] const std::string& path() const { return path_; }
  [[nodiscard]] std::uint64_t bytes_written() const { return bytes_written_; }

 private:
  WalWriter(std::string path, int fd, bool sync_writes);

  std::string path_;
  int fd_{-1};
  bool sync_writes_{true};
  std::uint64_t bytes_written_{0};
  int unsynced_{0};
};

class WalReader {
 public:
  using Visitor = std::function<Status(const WalRecord&)>;

  [[nodiscard]] static Status Replay(const std::string& path,
                                     const Visitor& visitor);
};

}  // namespace lsmdb
