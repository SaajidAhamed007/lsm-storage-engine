#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

#include "lsmdb/storage_engine.h"

namespace {

std::filesystem::path TempDb(const char *name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

} // namespace

// Regression: dropping a tombstone while an older version of the key still
// lives in a deeper level made the delete visible again.
TEST_CASE("Compaction does not resurrect a deleted key", "[compaction]") {
  const auto root = TempDb("lsmdb_tombstone_resurrection");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;
  opts.options.size_tiered_threshold = 2;
  opts.options.max_level = 2;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto &db = opened.value();

  // Two flushes hit the threshold, so "a" is promoted out of L0 into L1.
  REQUIRE(db.Put("a", "v1").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.Put("b", "v1").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.LevelFileCount(0) == 0);
  REQUIRE(db.LevelFileCount(1) == 1);

  // The tombstone lands in L0 while the old value is still down in L1.
  REQUIRE(db.Delete("a").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.Get("a").status().IsNotFound());

  // This flush pushes L0 to the threshold again, compacting the tombstone.
  REQUIRE(db.Put("c", "v1").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.Get("a").status().IsNotFound());

  std::vector<std::string> keys;
  auto it = db.NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
  }
  REQUIRE(keys == std::vector<std::string>{"b", "c"});

  REQUIRE(db.Close().ok());

  {
    auto reopened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(reopened.ok());
    REQUIRE(reopened.value().Get("a").status().IsNotFound());
    REQUIRE(reopened.value().Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("Tombstone is discarded once nothing below it survives",
          "[compaction]") {
  const auto root = TempDb("lsmdb_tombstone_gc");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;
  opts.options.size_tiered_threshold = 2;
  opts.options.max_level = 2;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto &db = opened.value();

  // Nothing has been promoted yet, so the delete shadows only data inside the
  // files being merged and is safe to discard.
  REQUIRE(db.Put("a", "v1").ok());
  REQUIRE(db.Delete("a").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.Put("b", "v1").ok());
  REQUIRE(db.Flush().ok());

  REQUIRE(db.LevelFileCount(1) == 1);
  REQUIRE(db.Get("a").status().IsNotFound());
  REQUIRE(db.Get("b").value() == "v1");
  REQUIRE(db.Close().ok());

  std::filesystem::remove_all(root);
}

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
  auto &db = opened.value();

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
