#include "lsmdb/storage/bloom/bloom_filter.h"

#include <algorithm>

#include "lsmdb/utils/coding.h"

namespace lsmdb {

BloomFilter::BloomFilter(std::size_t expected_keys, int bits_per_key)
    : bits_per_key_(std::max(1, bits_per_key)) {
  // k = ln(2) * bits_per_key ≈ 0.69 * bits_per_key
  num_hashes_ = std::max(1, static_cast<int>(0.69 * bits_per_key_));
  const std::size_t bit_count =
      std::max<std::size_t>(64, expected_keys * static_cast<std::size_t>(bits_per_key_));
  bits_.assign((bit_count + 7) / 8, 0);
}

void BloomFilter::Hash(std::string_view key, uint64_t* h1, uint64_t* h2) {
  uint64_t a = 14695981039346656037ull;
  for (unsigned char c : key) {
    a ^= c;
    a *= 1099511628211ull;
  }
  uint64_t b = 0xcbf29ce484222325ull;
  for (unsigned char c : key) {
    b ^= static_cast<uint64_t>(c) * 0x100000001b3ull;
    b ^= (b >> 17);
  }
  *h1 = a;
  *h2 = b | 1ull;  // ensure odd for full period
}

void BloomFilter::SetBit(std::size_t i) {
  bits_[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
}

bool BloomFilter::GetBit(std::size_t i) const {
  return (bits_[i / 8] & static_cast<uint8_t>(1u << (i % 8))) != 0;
}

void BloomFilter::Insert(std::string_view key) {
  if (bits_.empty()) {
    return;
  }
  uint64_t h1 = 0;
  uint64_t h2 = 0;
  Hash(key, &h1, &h2);
  const std::size_t nbits = bits_.size() * 8;
  for (int i = 0; i < num_hashes_; ++i) {
    const std::size_t bit = static_cast<std::size_t>((h1 + i * h2) % nbits);
    SetBit(bit);
  }
}

bool BloomFilter::MayContain(std::string_view key) const {
  if (bits_.empty()) {
    return true;
  }
  uint64_t h1 = 0;
  uint64_t h2 = 0;
  Hash(key, &h1, &h2);
  const std::size_t nbits = bits_.size() * 8;
  for (int i = 0; i < num_hashes_; ++i) {
    const std::size_t bit = static_cast<std::size_t>((h1 + i * h2) % nbits);
    if (!GetBit(bit)) {
      return false;
    }
  }
  return true;
}

std::string BloomFilter::Serialize() const {
  std::string out;
  PutFixed32(&out, static_cast<uint32_t>(bits_per_key_));
  PutFixed32(&out, static_cast<uint32_t>(num_hashes_));
  PutFixed32(&out, static_cast<uint32_t>(bits_.size()));
  out.append(reinterpret_cast<const char*>(bits_.data()), bits_.size());
  return out;
}

BloomFilter BloomFilter::Deserialize(std::string_view data) {
  BloomFilter f;
  if (data.empty()) {
    return f;
  }
  std::size_t off = 0;
  uint32_t bpk = 0;
  uint32_t hashes = 0;
  uint32_t nbytes = 0;
  if (!GetFixed32(data, &off, &bpk) || !GetFixed32(data, &off, &hashes) ||
      !GetFixed32(data, &off, &nbytes) || off + nbytes > data.size()) {
    return f;
  }
  f.bits_per_key_ = static_cast<int>(bpk);
  f.num_hashes_ = static_cast<int>(hashes);
  f.bits_.assign(data.begin() + static_cast<std::ptrdiff_t>(off),
                 data.begin() + static_cast<std::ptrdiff_t>(off + nbytes));
  return f;
}

}  // namespace lsmdb
