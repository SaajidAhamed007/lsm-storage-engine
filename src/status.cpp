#include "lsmdb/status.h"

#include <fmt/format.h>

namespace lsmdb {

std::string Status::ToString() const {
  if (ok()) {
    return "OK";
  }
  const char* name = "Unknown";
  switch (code_) {
    case ErrorCode::kOk:
      name = "OK";
      break;
    case ErrorCode::kNotFound:
      name = "NotFound";
      break;
    case ErrorCode::kCorruption:
      name = "Corruption";
      break;
    case ErrorCode::kIOError:
      name = "IOError";
      break;
    case ErrorCode::kInvalidArgument:
      name = "InvalidArgument";
      break;
    case ErrorCode::kNotSupported:
      name = "NotSupported";
      break;
    case ErrorCode::kBusy:
      name = "Busy";
      break;
  }
  if (message_.empty()) {
    return name;
  }
  return fmt::format("{}: {}", name, message_);
}

}  // namespace lsmdb
