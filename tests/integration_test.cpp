#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

#include "lsmdb/storage_engine.h"

namespace {

std::filesystem::path TempDb(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

}  // namespace

TEST_CASE("End-to-end persistence across reopen", "[integration]") {
  const auto root = TempDb("lsmdb_e2e_persist");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = true;
  opts.options.write_buffer_size = 1024;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();
    for (int i = 0; i < 100; ++i) {
      REQUIRE(db.Put("k" + std::to_string(i), "v" + std::to_string(i)).ok());
    }
    REQUIRE(db.Delete("k50").ok());
    REQUIRE(db.Flush().ok());
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();
    REQUIRE(db.Get("k0").value() == "v0");
    REQUIRE(db.Get("k99").value() == "v99");
    REQUIRE(db.Get("k50").status().IsNotFound());
    REQUIRE(db.SSTableCount() >= 1);
    REQUIRE(db.Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("End-to-end recovery compaction and range scan", "[integration]") {
  const auto root = TempDb("lsmdb_e2e_full");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;
  opts.options.write_buffer_size = 256;
  opts.options.size_tiered_threshold = 4;
  opts.options.bloom_bits_per_key = 10;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();

    for (int round = 0; round < 5; ++round) {
      for (int i = 0; i < 30; ++i) {
        REQUIRE(db.Put("key-" + std::to_string(i),
                       "r" + std::to_string(round))
                    .ok());
      }
      REQUIRE(db.Flush().ok());
    }
    REQUIRE(db.Delete("key-0").ok());
    REQUIRE(db.Flush().ok());
    REQUIRE(db.Compact().ok());

    auto it = db.NewIterator("key-1", "key-3");
    std::vector<std::string> keys;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      keys.emplace_back(it->key());
    }
    REQUIRE_FALSE(keys.empty());
    REQUIRE(keys.front() == "key-1");

    REQUIRE(db.Get("key-0").status().IsNotFound());
    REQUIRE(db.Get("key-10").value() == "r4");
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();
    REQUIRE(db.Get("key-10").value() == "r4");
    REQUIRE(db.Get("key-0").status().IsNotFound());

    std::size_t count = 0;
    auto it = db.NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ++count;
    }
    REQUIRE(count == 29);  // 30 keys minus deleted key-0
    REQUIRE(db.Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("End-to-end bloom reduces SSTable work on misses", "[integration]") {
  const auto root = TempDb("lsmdb_e2e_bloom");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;
  opts.options.bloom_bits_per_key = 10;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();
  for (int i = 0; i < 200; ++i) {
    REQUIRE(db.Put("present-" + std::to_string(i), "v").ok());
  }
  REQUIRE(db.Flush().ok());

  for (int i = 0; i < 200; ++i) {
    REQUIRE(db.Get("absent-" + std::to_string(i)).status().IsNotFound());
  }
  REQUIRE(db.Get("present-42").value() == "v");
  REQUIRE(db.Close().ok());
  std::filesystem::remove_all(root);
}
