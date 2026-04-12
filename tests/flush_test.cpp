#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "lsmdb/storage_engine.h"

namespace {

std::filesystem::path TempDb(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

}  // namespace

TEST_CASE("Automatic flush on write buffer threshold", "[engine][flush]") {
  const auto root = TempDb("lsmdb_auto_flush");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.write_buffer_size = 256;
  opts.options.sync_writes = false;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();

  for (int i = 0; i < 50; ++i) {
    const auto key = "key-" + std::to_string(i);
    const auto value = std::string(32, 'v');
    REQUIRE(db.Put(key, value).ok());
  }

  REQUIRE(db.SSTableCount() >= 1);
  REQUIRE(db.Get("key-0").ok());
  REQUIRE(db.Get("key-49").value().size() == 32);
  REQUIRE(db.Close().ok());

  std::filesystem::remove_all(root);
}
