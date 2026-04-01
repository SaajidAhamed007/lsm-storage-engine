#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsmdb {

inline void PutFixed32(std::string* dst, uint32_t v) {
  const char buf[4] = {
      static_cast<char>(v & 0xff),
      static_cast<char>((v >> 8) & 0xff),
      static_cast<char>((v >> 16) & 0xff),
      static_cast<char>((v >> 24) & 0xff),
  };
  dst->append(buf, 4);
}

inline void PutFixed64(std::string* dst, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    dst->push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

inline bool GetFixed32(std::string_view in, std::size_t* offset, uint32_t* out) {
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

inline bool GetFixed64(std::string_view in, std::size_t* offset, uint64_t* out) {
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

inline bool GetBytes(std::string_view in, std::size_t* offset, uint32_t n,
                     std::string* out) {
  if (*offset + n > in.size()) {
    return false;
  }
  out->assign(in.data() + *offset, n);
  *offset += n;
  return true;
}

}  // namespace lsmdb
