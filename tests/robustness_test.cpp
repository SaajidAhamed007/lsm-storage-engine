#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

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

TEST_CASE("Corrupt SSTable magic is rejected", "[robustness]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_corrupt_magic.sst";
  std::filesystem::remove(path);

  lsmdb::SSTableWriter writer(lsmdb::Options{});
  writer.Add({.key = "a", .value = "1", .sequence = 1,
              .type = lsmdb::ValueType::kPut});
  REQUIRE(writer.Finish(path).ok());

  {
    std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(-static_cast<std::streamoff>(lsmdb::kSstFooterSize),
            std::ios::end);
    f.write("BAD!", 4);
  }

  auto opened = lsmdb::SSTableReader::Open(path);
  REQUIRE_FALSE(opened.ok());
  REQUIRE(opened.status().IsCorruption());

  std::filesystem::remove(path);
}

TEST_CASE("Corrupt SSTable footer CRC is rejected", "[robustness]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_corrupt_crc.sst";
  std::filesystem::remove(path);

  lsmdb::SSTableWriter writer(lsmdb::Options{});
  writer.Add({.key = "a", .value = "1", .sequence = 1,
              .type = lsmdb::ValueType::kPut});
  REQUIRE(writer.Finish(path).ok());

  {
    std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(-4, std::ios::end);
    char bad[4] = {0x11, 0x22, 0x33, 0x44};
    f.write(bad, 4);
  }

  auto opened = lsmdb::SSTableReader::Open(path);
  REQUIRE_FALSE(opened.ok());
  REQUIRE(opened.status().IsCorruption());

  std::filesystem::remove(path);
}

TEST_CASE("Engine Open fails on corrupt SSTable in data dir", "[robustness]") {
  const auto root = TempDb("lsmdb_open_corrupt");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    REQUIRE(opened.value().Put("k", "v").ok());
    REQUIRE(opened.value().Flush().ok());
    REQUIRE(opened.value().Close().ok());
  }

  // Corrupt the only SSTable.
  std::filesystem::path sst;
  for (const auto& e :
       std::filesystem::directory_iterator(root / "sstables" / "L0")) {
    if (e.path().extension() == ".sst") {
      sst = e.path();
    }
  }
  REQUIRE_FALSE(sst.empty());
  {
    std::fstream f(sst, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(-static_cast<std::streamoff>(lsmdb::kSstFooterSize),
            std::ios::end);
    f.write("XXXX", 4);
  }

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE_FALSE(opened.ok());
  REQUIRE(opened.status().IsCorruption());

  std::filesystem::remove_all(root);
}

TEST_CASE("Empty key Put rejected with clear error", "[robustness]") {
  const auto root = TempDb("lsmdb_empty_key");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  const auto s = opened.value().Put("", "v");
  REQUIRE_FALSE(s.ok());
  REQUIRE(s.code() == lsmdb::ErrorCode::kInvalidArgument);
  REQUIRE(opened.value().Close().ok());
  std::filesystem::remove_all(root);
}
