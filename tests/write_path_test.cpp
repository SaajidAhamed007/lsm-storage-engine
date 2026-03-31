#include <catch2/catch_test_macros.hpp>

#include <filesystem>

#include "lsmdb/storage_engine.h"

namespace {

std::filesystem::path TempDb(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

}  // namespace

TEST_CASE("Put Get Delete via WAL and MemTable", "[engine][writepath]") {
  const auto root = TempDb("lsmdb_writepath");
  lsmdb::DBOptions opts;
  opts.db_path = root;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();
    REQUIRE(db.Put("k1", "v1").ok());
    REQUIRE(db.Put("k2", "v2").ok());
    REQUIRE(db.Get("k1").value() == "v1");
    REQUIRE(db.Delete("k1").ok());
    REQUIRE(db.Get("k1").status().IsNotFound());
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto& db = opened.value();
    REQUIRE(db.Get("k1").status().IsNotFound());
    REQUIRE(db.Get("k2").value() == "v2");
    REQUIRE(db.LastSequence() == 3);
    REQUIRE(db.Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("WAL file grows after puts", "[engine][writepath]") {
  const auto root = TempDb("lsmdb_wal_grows");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  REQUIRE(opened.value().Put("a", "b").ok());
  REQUIRE(opened.value().Close().ok());

  const auto wal = root / "wal" / "000001.wal";
  REQUIRE(std::filesystem::exists(wal));
  REQUIRE(std::filesystem::file_size(wal) > 0);

  std::filesystem::remove_all(root);
}
