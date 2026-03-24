#pragma once

#include <cstdint>
#include <string>

namespace lsmdb {

enum class ValueType : uint8_t {
  kPut = 1,
  kDelete = 2,
};

using SequenceNumber = uint64_t;

struct Entry {
  std::string key;
  std::string value;
  SequenceNumber sequence{0};
  ValueType type{ValueType::kPut};

  [[nodiscard]] bool IsTombstone() const {
    return type == ValueType::kDelete;
  }
};

}  // namespace lsmdb
