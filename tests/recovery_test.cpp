#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

#include "lsmdb/storage/recovery/recovery.h"
#include "lsmdb/storage_engine.h"
#include "lsmdb/utils/file_util.h"

namespace {

std::filesystem::path TempDb(const char *name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  return path;
}

} // namespace

TEST_CASE("Crash recovery restores MemTable from WAL", "[recovery]") {
  const auto root = TempDb("lsmdb_crash_recovery");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = true;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.Put("durable", "yes").ok());
    REQUIRE(db.Put("keep", "1").ok());
    REQUIRE(db.Delete("keep").ok());
    // Simulate crash: destroy engine without Close (WAL already fsynced).
    // Move-assign to temporary that we leak intentionally via abandon.
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.Get("durable").value() == "yes");
    REQUIRE(db.Get("keep").status().IsNotFound());
    REQUIRE(db.LastSequence() == 3);
    REQUIRE(db.Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("Recovery after flush uses SSTables and empty WAL", "[recovery]") {
  const auto root = TempDb("lsmdb_recovery_flush");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.Put("flushed", "value").ok());
    REQUIRE(db.Flush().ok());
    REQUIRE(db.Put("pending", "mem").ok());
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.Get("flushed").value() == "value");
    REQUIRE(db.Get("pending").value() == "mem");
    REQUIRE(db.SSTableCount() >= 1);
    REQUIRE(db.Close().ok());
  }

  std::filesystem::remove_all(root);
}

// Regression: the sequence counter used to be rebuilt from the WAL alone, so a
// flush (which deletes the WAL) let a reopen hand out sequences already on
// disk.
TEST_CASE("Sequence numbers survive a flush and reopen", "[recovery]") {
  const auto root = TempDb("lsmdb_sequence_recovery");
  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.options.sync_writes = false;
  opts.options.size_tiered_threshold = 2;

  lsmdb::SequenceNumber before = 0;
  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.Put("a", "v1").ok());
    REQUIRE(db.Flush().ok());
    before = db.LastSequence();
    REQUIRE(before >= 1);
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    auto &db = opened.value();
    REQUIRE(db.LastSequence() == before);

    // Without recovered sequencing this overwrite ties with the on-disk version
    // and loses the subsequent compaction.
    REQUIRE(db.Put("a", "v2").ok());
    REQUIRE(db.Flush().ok());
    REQUIRE(db.Get("a").value() == "v2");
    REQUIRE(db.Compact().ok());
    REQUIRE(db.Get("a").value() == "v2");
    REQUIRE(db.Close().ok());
  }

  {
    auto opened = lsmdb::StorageEngine::Open(opts);
    REQUIRE(opened.ok());
    REQUIRE(opened.value().Get("a").value() == "v2");
    REQUIRE(opened.value().Close().ok());
  }

  std::filesystem::remove_all(root);
}

TEST_CASE("Partial SSTable from an interrupted flush is ignored",
          "[recovery]") {
  const auto root = TempDb("lsmdb_partial_sstable");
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

  // Simulate a crash midway through writing the next file.
  const auto partial = root / "sstables" / "L0" /
                       ("000002.sst" + std::string(lsmdb::kSstTempSuffix));
  {
    std::ofstream out(partial, std::ios::binary);
    out << "truncated garbage";
  }

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  REQUIRE(opened.value().Get("k").value() == "v");
  REQUIRE_FALSE(std::filesystem::exists(partial));
  REQUIRE(opened.value().Close().ok());

  std::filesystem::remove_all(root);
}

TEST_CASE("Recovery module replays WAL into MemTable", "[recovery]") {
  const auto root = TempDb("lsmdb_recovery_module");
  std::filesystem::create_directories(root);
  const auto wal = root / "test.wal";

  {
    auto writer = lsmdb::WalWriter::Open(wal.string(), true);
    REQUIRE(writer.ok());
    lsmdb::WalRecord r;
    r.type = lsmdb::WalRecordType::kPut;
    r.sequence = 7;
    r.key = "x";
    r.value = "y";
    REQUIRE(writer.value().Append(r).ok());
    REQUIRE(writer.value().Close().ok());
  }

  lsmdb::MemTable table;
  lsmdb::SequenceNumber seq = 0;
  REQUIRE(lsmdb::Recovery::ReplayWal(wal, &table, &seq).ok());
  REQUIRE(seq == 7);
  REQUIRE(table.GetValue("x").value() == "y");

  std::filesystem::remove_all(root);
}
