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

TEST_CASE("Range scan merges MemTable and SSTables", "[iterator]") {
  const auto root = TempDb("lsmdb_range_scan");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();

  REQUIRE(db.Put("a", "1").ok());
  REQUIRE(db.Put("c", "3").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.Put("b", "2").ok());
  REQUIRE(db.Put("d", "4").ok());
  REQUIRE(db.Delete("c").ok());

  auto it = db.NewIterator();
  std::vector<std::string> keys;
  std::vector<std::string> values;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
    values.emplace_back(it->value());
  }
  REQUIRE(keys == std::vector<std::string>{"a", "b", "d"});
  REQUIRE(values == std::vector<std::string>{"1", "2", "4"});

  auto ranged = db.NewIterator("b", "d");
  keys.clear();
  for (ranged->SeekToFirst(); ranged->Valid(); ranged->Next()) {
    keys.emplace_back(ranged->key());
  }
  REQUIRE(keys == std::vector<std::string>{"b"});

  REQUIRE(db.Close().ok());
  std::filesystem::remove_all(root);
}
