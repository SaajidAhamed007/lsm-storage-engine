#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsmdb {

class BloomFilter {
 public:
  BloomFilter() = default;
  BloomFilter(std::size_t expected_keys, int bits_per_key);

  void Insert(std::string_view key);
  [[nodiscard]] bool MayContain(std::string_view key) const;

  [[nodiscard]] std::string Serialize() const;
  [[nodiscard]] static BloomFilter Deserialize(std::string_view data);

  [[nodiscard]] int bits_per_key() const { return bits_per_key_; }
  [[nodiscard]] int num_hashes() const { return num_hashes_; }
  [[nodiscard]] std::size_t bit_count() const { return bits_.size() * 8; }
  [[nodiscard]] bool empty() const { return bits_.empty(); }

 private:
  static void Hash(std::string_view key, uint64_t* h1, uint64_t* h2);
  void SetBit(std::size_t i);
  [[nodiscard]] bool GetBit(std::size_t i) const;

  int bits_per_key_{0};
  int num_hashes_{0};
  std::vector<uint8_t> bits_;
};

}  // namespace lsmdb
