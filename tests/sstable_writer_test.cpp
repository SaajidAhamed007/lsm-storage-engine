#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <vector>

#include "lsmdb/storage/memtable/memtable.h"
#include "lsmdb/storage/sstable/sstable_reader.h"
#include "lsmdb/storage/sstable/sstable_writer.h"
#include "lsmdb/utils/coding.h"
#include "lsmdb/utils/file_util.h"

TEST_CASE("SSTable writer produces magic footer and entries", "[sstable]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_sst_writer.sst";
  std::filesystem::remove(path);

  lsmdb::Options opts;
  opts.sparse_index_interval = 2;
  lsmdb::SSTableWriter writer(opts);

  lsmdb::Entry a{
      .key = "a", .value = "1", .sequence = 1, .type = lsmdb::ValueType::kPut};
  lsmdb::Entry b{
      .key = "b", .value = "2", .sequence = 7, .type = lsmdb::ValueType::kPut};
  lsmdb::Entry c{
      .key = "c", .value = "3", .sequence = 3, .type = lsmdb::ValueType::kPut};
  writer.Add(a);
  writer.Add(b);
  writer.Add(c);
  REQUIRE(writer.Finish(path).ok());

  REQUIRE(std::filesystem::file_size(path) > lsmdb::kSstFooterSize);

  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  in.seekg(-static_cast<std::streamoff>(lsmdb::kSstFooterSize), std::ios::end);
  char magic[4];
  in.read(magic, 4);
  REQUIRE(std::string(magic, 4) == "LSM2");

  std::string footer_rest(lsmdb::kSstFooterSize - 4, '\0');
  in.read(footer_rest.data(), static_cast<std::streamsize>(footer_rest.size()));
  std::size_t off = 0;
  uint64_t index_offset = 0;
  uint32_t index_size = 0;
  uint64_t bloom_offset = 0;
  uint32_t bloom_size = 0;
  uint64_t entry_count = 0;
  uint64_t max_sequence = 0;
  uint32_t crc = 0;
  REQUIRE(lsmdb::GetFixed64(footer_rest, &off, &index_offset));
  REQUIRE(lsmdb::GetFixed32(footer_rest, &off, &index_size));
  REQUIRE(lsmdb::GetFixed64(footer_rest, &off, &bloom_offset));
  REQUIRE(lsmdb::GetFixed32(footer_rest, &off, &bloom_size));
  REQUIRE(lsmdb::GetFixed64(footer_rest, &off, &entry_count));
  REQUIRE(lsmdb::GetFixed64(footer_rest, &off, &max_sequence));
  REQUIRE(lsmdb::GetFixed32(footer_rest, &off, &crc));
  REQUIRE(entry_count == 3);
  REQUIRE(max_sequence == 7);
  REQUIRE(index_size > 0);

  std::filesystem::remove(path);
}

TEST_CASE("SSTable reader exposes the max sequence", "[sstable]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_sst_maxseq.sst";
  std::filesystem::remove(path);

  lsmdb::SSTableWriter writer(lsmdb::Options{});
  writer.Add({.key = "a",
              .value = "1",
              .sequence = 4,
              .type = lsmdb::ValueType::kPut});
  writer.Add({.key = "b",
              .value = "2",
              .sequence = 11,
              .type = lsmdb::ValueType::kPut});
  REQUIRE(writer.Finish(path).ok());

  auto opened = lsmdb::SSTableReader::Open(path);
  REQUIRE(opened.ok());
  REQUIRE(opened.value()->max_sequence() == 11);

  std::filesystem::remove(path);
}

TEST_CASE("SSTable install leaves no temp file behind", "[sstable]") {
  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_sst_atomic.sst";
  auto temp = path;
  temp += lsmdb::kSstTempSuffix;
  std::filesystem::remove(path);
  std::filesystem::remove(temp);

  lsmdb::SSTableWriter writer(lsmdb::Options{});
  writer.Add({.key = "a",
              .value = "1",
              .sequence = 1,
              .type = lsmdb::ValueType::kPut});
  REQUIRE(writer.Finish(path).ok());

  REQUIRE(std::filesystem::exists(path));
  REQUIRE_FALSE(std::filesystem::exists(temp));

  std::filesystem::remove(path);
}

TEST_CASE("SSTable writer flushes MemTable iterator order", "[sstable]") {
  lsmdb::MemTable table;
  table.Put("m", "1", 1);
  table.Put("a", "2", 2);
  table.Put("z", "3", 3);

  lsmdb::SSTableWriter writer(lsmdb::Options{});
  for (auto it = table.NewIterator();;) {
    // Emit only newest per key.
    if (!it.Valid() && writer.entry_count() == 0) {
      it.SeekToFirst();
    }
    break;
  }
  auto it = table.NewIterator();
  it.SeekToFirst();
  while (it.Valid()) {
    writer.Add(it.entry());
    const std::string key(it.key());
    it.Next();
    while (it.Valid() && it.key() == key) {
      it.Next();
    }
  }

  const auto path =
      std::filesystem::temp_directory_path() / "lsmdb_sst_memflush.sst";
  std::filesystem::remove(path);
  REQUIRE(writer.Finish(path).ok());
  REQUIRE(writer.entry_count() == 3);
  std::filesystem::remove(path);
}
