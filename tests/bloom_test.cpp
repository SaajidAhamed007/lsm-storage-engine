#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "lsmdb/storage/bloom/bloom_filter.h"
#include "lsmdb/storage/sstable/sstable_reader.h"
#include "lsmdb/storage/sstable/sstable_writer.h"

TEST_CASE("Bloom filter no false negatives", "[bloom]") {
  lsmdb::BloomFilter bloom(1000, 10);
  for (int i = 0; i < 100; ++i) {
    bloom.Insert("key-" + std::to_string(i));
  }
  for (int i = 0; i < 100; ++i) {
    REQUIRE(bloom.MayContain("key-" + std::to_string(i)));
  }

  int false_positives = 0;
  for (int i = 1000; i < 2000; ++i) {
    if (bloom.MayContain("other-" + std::to_string(i))) {
      ++false_positives;
    }
  }
  // With 10 bits/key, FPR should be well under 5% for this sample.
  REQUIRE(false_positives < 50);
}

TEST_CASE("Bloom filter serialize roundtrip", "[bloom]") {
  lsmdb::BloomFilter bloom(10, 8);
  bloom.Insert("alpha");
  bloom.Insert("beta");
  const auto bytes = bloom.Serialize();
  auto restored = lsmdb::BloomFilter::Deserialize(bytes);
  REQUIRE(restored.MayContain("alpha"));
  REQUIRE(restored.MayContain("beta"));
  REQUIRE_FALSE(restored.MayContain("gamma"));
}

TEST_CASE("SSTable bloom rejects missing keys", "[bloom][sstable]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_bloom.sst";
  std::filesystem::remove(path);

  lsmdb::Options opts;
  opts.bloom_bits_per_key = 10;
  lsmdb::SSTableWriter writer(opts);
  for (int i = 0; i < 20; ++i) {
    writer.Add({.key = "k" + std::to_string(i),
                .value = "v",
                .sequence = static_cast<lsmdb::SequenceNumber>(i + 1),
                .type = lsmdb::ValueType::kPut});
  }
  REQUIRE(writer.Finish(path).ok());

  auto opened = lsmdb::SSTableReader::Open(path);
  REQUIRE(opened.ok());
  auto table = opened.value();
  REQUIRE(table->Get("k5").value().has_value());
  REQUIRE_FALSE(table->Get("missing-key-zzzz").value().has_value());
  REQUIRE(table->bloom_checks() >= 1);
  REQUIRE(table->bloom_rejections() >= 1);

  std::filesystem::remove(path);
}
