#include <catch2/catch_test_macros.hpp>

#include <filesystem>

#include "lsmdb/storage/sstable/sstable_reader.h"
#include "lsmdb/storage/sstable/sstable_writer.h"
#include "lsmdb/storage_engine.h"

namespace {

std::filesystem::path TempDb(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

}  // namespace

TEST_CASE("SSTable reader point lookup", "[sstable]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_sst_reader.sst";
  std::filesystem::remove(path);

  lsmdb::Options opts;
  opts.sparse_index_interval = 2;
  lsmdb::SSTableWriter writer(opts);
  writer.Add({.key = "a", .value = "1", .sequence = 1,
              .type = lsmdb::ValueType::kPut});
  writer.Add({.key = "b", .value = "2", .sequence = 2,
              .type = lsmdb::ValueType::kPut});
  writer.Add({.key = "c", .value = "3", .sequence = 3,
              .type = lsmdb::ValueType::kPut});
  writer.Add({.key = "b", .value = "", .sequence = 4,
              .type = lsmdb::ValueType::kDelete});
  REQUIRE(writer.Finish(path).ok());

  auto opened = lsmdb::SSTableReader::Open(path);
  REQUIRE(opened.ok());
  auto table = opened.value();

  auto a = table->Get("a");
  REQUIRE(a.ok());
  REQUIRE(a.value().has_value());
  REQUIRE(a.value()->value == "1");

  auto b = table->Get("b");
  REQUIRE(b.ok());
  REQUIRE(b.value().has_value());
  REQUIRE(b.value()->IsTombstone());

  auto missing = table->Get("zzz");
  REQUIRE(missing.ok());
  REQUIRE_FALSE(missing.value().has_value());

  std::filesystem::remove(path);
}

TEST_CASE("Engine flush then point read from SSTable", "[engine][sstable]") {
  const auto root = TempDb("lsmdb_flush_get");
  lsmdb::DBOptions opts;
  opts.db_path = root;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();
  REQUIRE(db.Put("x", "1").ok());
  REQUIRE(db.Put("y", "2").ok());
  REQUIRE(db.Flush().ok());
  REQUIRE(db.SSTableCount() == 1);
  REQUIRE(db.Get("x").value() == "1");
  REQUIRE(db.Get("y").value() == "2");
  REQUIRE(db.Get("missing").status().IsNotFound());

  // Overwrite after flush should prefer MemTable.
  REQUIRE(db.Put("x", "1b").ok());
  REQUIRE(db.Get("x").value() == "1b");
  REQUIRE(db.Close().ok());

  std::filesystem::remove_all(root);
}
