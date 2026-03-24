#pragma once

#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace lsmdb {

enum class ErrorCode {
  kOk = 0,
  kNotFound,
  kCorruption,
  kIOError,
  kInvalidArgument,
  kNotSupported,
  kBusy,
};

class Status {
 public:
  Status() = default;

  static Status OK() { return Status(); }

  static Status NotFound(std::string message = "not found") {
    return Status(ErrorCode::kNotFound, std::move(message));
  }

  static Status Corruption(std::string message) {
    return Status(ErrorCode::kCorruption, std::move(message));
  }

  static Status IOError(std::string message) {
    return Status(ErrorCode::kIOError, std::move(message));
  }

  static Status InvalidArgument(std::string message) {
    return Status(ErrorCode::kInvalidArgument, std::move(message));
  }

  static Status NotSupported(std::string message) {
    return Status(ErrorCode::kNotSupported, std::move(message));
  }

  static Status Busy(std::string message) {
    return Status(ErrorCode::kBusy, std::move(message));
  }

  [[nodiscard]] bool ok() const { return code_ == ErrorCode::kOk; }
  [[nodiscard]] bool IsNotFound() const {
    return code_ == ErrorCode::kNotFound;
  }
  [[nodiscard]] bool IsCorruption() const {
    return code_ == ErrorCode::kCorruption;
  }
  [[nodiscard]] bool IsIOError() const { return code_ == ErrorCode::kIOError; }

  [[nodiscard]] ErrorCode code() const { return code_; }
  [[nodiscard]] const std::string& message() const { return message_; }

  [[nodiscard]] std::string ToString() const;

 private:
  Status(ErrorCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
};

template <typename T>
class StatusOr {
 public:
  StatusOr(Status status) : data_(std::move(status)) {}  // NOLINT
  StatusOr(T value) : data_(std::move(value)) {}          // NOLINT

  [[nodiscard]] bool ok() const {
    return std::holds_alternative<T>(data_);
  }

  [[nodiscard]] const Status& status() const {
    if (ok()) {
      static const Status kOk = Status::OK();
      return kOk;
    }
    return std::get<Status>(data_);
  }

  [[nodiscard]] T& value() & { return std::get<T>(data_); }
  [[nodiscard]] const T& value() const& { return std::get<T>(data_); }
  [[nodiscard]] T&& value() && { return std::get<T>(std::move(data_)); }

  [[nodiscard]] T value_or(T fallback) const {
    if (ok()) {
      return std::get<T>(data_);
    }
    return fallback;
  }

 private:
  std::variant<Status, T> data_;
};

}  // namespace lsmdb
