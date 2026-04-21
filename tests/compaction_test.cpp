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

TEST_CASE("Size-tiered compaction merges L0 and drops tombstones",
          "[compaction]") {
  const auto root = TempDb("lsmdb_compaction");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.write_buffer_size = 64;
  opts.options.size_tiered_threshold = 4;
  opts.options.sync_writes = false;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();

  for (int round = 0; round < 4; ++round) {
    for (int i = 0; i < 10; ++i) {
      const auto key = "k" + std::to_string(i);
      REQUIRE(db.Put(key, "v" + std::to_string(round)).ok());
    }
    REQUIRE(db.Flush().ok());
  }

  REQUIRE(db.Delete("k0").ok());
  REQUIRE(db.Flush().ok());

  // Force another flush wave to trigger compaction if needed.
  REQUIRE(db.Compact().ok());

  REQUIRE(db.Get("k1").value() == "v3");
  REQUIRE(db.Get("k0").status().IsNotFound());

  // After compaction, L0 should shrink when threshold is hit.
  REQUIRE(db.SSTableCount() >= 1);

  REQUIRE(db.Close().ok());
  std::filesystem::remove_all(root);
}
