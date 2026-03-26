#include "lsmdb/storage/wal/wal.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include <fmt/format.h>

#include "lsmdb/utils/crc32.h"

namespace lsmdb {
namespace {

void AppendFixed32(std::string* dst, uint32_t v) {
  const char buf[4] = {
      static_cast<char>(v & 0xff),
      static_cast<char>((v >> 8) & 0xff),
      static_cast<char>((v >> 16) & 0xff),
      static_cast<char>((v >> 24) & 0xff),
  };
  dst->append(buf, 4);
}

void AppendFixed64(std::string* dst, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    dst->push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

bool ReadFixed32(std::string_view in, std::size_t* offset, uint32_t* out) {
  if (*offset + 4 > in.size()) {
    return false;
  }
  const auto* p = reinterpret_cast<const uint8_t*>(in.data() + *offset);
  *out = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
  *offset += 4;
  return true;
}

bool ReadFixed64(std::string_view in, std::size_t* offset, uint64_t* out) {
  if (*offset + 8 > in.size()) {
    return false;
  }
  uint64_t v = 0;
  const auto* p = reinterpret_cast<const uint8_t*>(in.data() + *offset);
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(p[i]) << (8 * i);
  }
  *out = v;
  *offset += 8;
  return true;
}

Status WriteAll(int fd, const char* data, std::size_t n) {
  std::size_t written = 0;
  while (written < n) {
    const ssize_t rc = ::write(fd, data + written, n - written);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::IOError(
          fmt::format("wal write failed: {}", std::strerror(errno)));
    }
    written += static_cast<std::size_t>(rc);
  }
  return Status::OK();
}

}  // namespace

std::string EncodeWalPayload(const WalRecord& record) {
  std::string out;
  out.push_back(static_cast<char>(record.type));
  AppendFixed64(&out, record.sequence);
  AppendFixed32(&out, static_cast<uint32_t>(record.key.size()));
  out.append(record.key);
  AppendFixed32(&out, static_cast<uint32_t>(record.value.size()));
  out.append(record.value);
  return out;
}

Status DecodeWalPayload(std::string_view payload, WalRecord* out) {
  if (payload.empty()) {
    return Status::Corruption("empty wal payload");
  }
  std::size_t offset = 0;
  out->type = static_cast<WalRecordType>(static_cast<uint8_t>(payload[offset]));
  ++offset;
  if (out->type != WalRecordType::kPut && out->type != WalRecordType::kDelete) {
    return Status::Corruption("unknown wal record type");
  }

  uint64_t seq = 0;
  if (!ReadFixed64(payload, &offset, &seq)) {
    return Status::Corruption("truncated wal sequence");
  }
  out->sequence = seq;

  uint32_t key_len = 0;
  if (!ReadFixed32(payload, &offset, &key_len)) {
    return Status::Corruption("truncated wal key length");
  }
  if (offset + key_len > payload.size()) {
    return Status::Corruption("truncated wal key");
  }
  out->key.assign(payload.data() + offset, key_len);
  offset += key_len;

  uint32_t value_len = 0;
  if (!ReadFixed32(payload, &offset, &value_len)) {
    return Status::Corruption("truncated wal value length");
  }
  if (offset + value_len != payload.size()) {
    return Status::Corruption("wal payload length mismatch");
  }
  out->value.assign(payload.data() + offset, value_len);
  return Status::OK();
}

std::string EncodeWalPhysical(const WalRecord& record) {
  const std::string payload = EncodeWalPayload(record);
  std::string out;
  out.reserve(8 + payload.size());
  AppendFixed32(&out, 0);  // placeholder CRC
  AppendFixed32(&out, static_cast<uint32_t>(payload.size()));
  out.append(payload);
  const uint32_t crc = Crc32(std::string_view(out).substr(4));
  out[0] = static_cast<char>(crc & 0xff);
  out[1] = static_cast<char>((crc >> 8) & 0xff);
  out[2] = static_cast<char>((crc >> 16) & 0xff);
  out[3] = static_cast<char>((crc >> 24) & 0xff);
  return out;
}

WalWriter::WalWriter(std::string path, int fd, bool sync_writes)
    : path_(std::move(path)), fd_(fd), sync_writes_(sync_writes) {}

WalWriter::WalWriter(WalWriter&& other) noexcept
    : path_(std::move(other.path_)),
      fd_(other.fd_),
      sync_writes_(other.sync_writes_),
      bytes_written_(other.bytes_written_),
      unsynced_(other.unsynced_) {
  other.fd_ = -1;
}

WalWriter& WalWriter::operator=(WalWriter&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    path_ = std::move(other.path_);
    fd_ = other.fd_;
    sync_writes_ = other.sync_writes_;
    bytes_written_ = other.bytes_written_;
    unsynced_ = other.unsynced_;
    other.fd_ = -1;
  }
  return *this;
}

WalWriter::~WalWriter() {
  if (fd_ >= 0) {
    (void)Close();
  }
}

StatusOr<WalWriter> WalWriter::Open(std::string path, bool sync_writes) {
  const int fd =
      ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Status::IOError(
        fmt::format("failed to open wal {}: {}", path, std::strerror(errno)));
  }
  return WalWriter(std::move(path), fd, sync_writes);
}

Status WalWriter::Append(const WalRecord& record) {
  if (fd_ < 0) {
    return Status::InvalidArgument("wal writer is closed");
  }
  const std::string physical = EncodeWalPhysical(record);
  if (Status s = WriteAll(fd_, physical.data(), physical.size()); !s.ok()) {
    return s;
  }
  bytes_written_ += physical.size();
  ++unsynced_;
  if (sync_writes_) {
    return Sync();
  }
  return Status::OK();
}

Status WalWriter::Sync() {
  if (fd_ < 0) {
    return Status::InvalidArgument("wal writer is closed");
  }
  if (::fsync(fd_) != 0) {
    return Status::IOError(
        fmt::format("wal fsync failed: {}", std::strerror(errno)));
  }
  unsynced_ = 0;
  return Status::OK();
}

Status WalWriter::Close() {
  if (fd_ < 0) {
    return Status::OK();
  }
  if (unsynced_ > 0) {
    if (Status s = Sync(); !s.ok()) {
      ::close(fd_);
      fd_ = -1;
      return s;
    }
  }
  if (::close(fd_) != 0) {
    fd_ = -1;
    return Status::IOError(
        fmt::format("wal close failed: {}", std::strerror(errno)));
  }
  fd_ = -1;
  return Status::OK();
}

Status WalReader::Replay(const std::string& path, const Visitor& visitor) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) {
      return Status::OK();
    }
    return Status::IOError(
        fmt::format("failed to open wal {}: {}", path, std::strerror(errno)));
  }

  std::string buffer;
  char chunk[64 * 1024];
  for (;;) {
    const ssize_t n = ::read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return Status::IOError(
          fmt::format("wal read failed: {}", std::strerror(errno)));
    }
    if (n == 0) {
      break;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
  }
  ::close(fd);

  std::size_t offset = 0;
  while (offset + 8 <= buffer.size()) {
    uint32_t crc = 0;
    uint32_t length = 0;
    std::size_t header_off = offset;
    if (!ReadFixed32(buffer, &header_off, &crc) ||
        !ReadFixed32(buffer, &header_off, &length)) {
      break;
    }
    if (header_off + length > buffer.size()) {
      // Incomplete trailing record — treat as clean crash truncation.
      break;
    }
    const std::string_view length_and_payload(buffer.data() + offset + 4,
                                              4 + length);
    const uint32_t actual = Crc32(length_and_payload);
    if (actual != crc) {
      // Corrupt / torn record — stop replay at this point.
      break;
    }
    WalRecord record;
    const std::string_view payload(buffer.data() + header_off, length);
    if (Status s = DecodeWalPayload(payload, &record); !s.ok()) {
      return s;
    }
    if (Status s = visitor(record); !s.ok()) {
      return s;
    }
    offset = header_off + length;
  }
  return Status::OK();
}

}  // namespace lsmdb
