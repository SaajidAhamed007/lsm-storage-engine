#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <vector>

#include "lsmdb/storage/wal/wal.h"

namespace {

std::filesystem::path TempWalPath(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove(path);
  return path;
}

}  // namespace

TEST_CASE("WAL append and replay roundtrip", "[wal]") {
  const auto path = TempWalPath("lsmdb_wal_roundtrip.wal");

  {
    auto writer = lsmdb::WalWriter::Open(path.string(), true);
    REQUIRE(writer.ok());
    lsmdb::WalRecord put;
    put.type = lsmdb::WalRecordType::kPut;
    put.sequence = 1;
    put.key = "alpha";
    put.value = "one";
    REQUIRE(writer.value().Append(put).ok());

    lsmdb::WalRecord del;
    del.type = lsmdb::WalRecordType::kDelete;
    del.sequence = 2;
    del.key = "alpha";
    REQUIRE(writer.value().Append(del).ok());
    REQUIRE(writer.value().Close().ok());
  }

  std::vector<lsmdb::WalRecord> records;
  REQUIRE(lsmdb::WalReader::Replay(
              path.string(),
              [&](const lsmdb::WalRecord& r) {
                records.push_back(r);
                return lsmdb::Status::OK();
              })
              .ok());

  REQUIRE(records.size() == 2);
  REQUIRE(records[0].type == lsmdb::WalRecordType::kPut);
  REQUIRE(records[0].key == "alpha");
  REQUIRE(records[0].value == "one");
  REQUIRE(records[0].sequence == 1);
  REQUIRE(records[1].type == lsmdb::WalRecordType::kDelete);
  REQUIRE(records[1].key == "alpha");

  std::filesystem::remove(path);
}

TEST_CASE("WAL stops replay on CRC mismatch", "[wal]") {
  const auto path = TempWalPath("lsmdb_wal_corrupt.wal");

  {
    auto writer = lsmdb::WalWriter::Open(path.string(), true);
    REQUIRE(writer.ok());
    lsmdb::WalRecord put;
    put.type = lsmdb::WalRecordType::kPut;
    put.sequence = 1;
    put.key = "good";
    put.value = "yes";
    REQUIRE(writer.value().Append(put).ok());
    REQUIRE(writer.value().Close().ok());
  }

  {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    // Corrupt trailer that looks like a header with bad CRC.
    const char junk[] = {'\x01', '\x02', '\x03', '\x04', '\x05',
                         '\x00', '\x00', '\x00', 'x',    'y'};
    out.write(junk, sizeof(junk));
  }

  std::vector<lsmdb::WalRecord> records;
  REQUIRE(lsmdb::WalReader::Replay(
              path.string(),
              [&](const lsmdb::WalRecord& r) {
                records.push_back(r);
                return lsmdb::Status::OK();
              })
              .ok());
  REQUIRE(records.size() == 1);
  REQUIRE(records[0].key == "good");

  std::filesystem::remove(path);
}

TEST_CASE("WAL encode/decode payload", "[wal]") {
  lsmdb::WalRecord in;
  in.type = lsmdb::WalRecordType::kPut;
  in.sequence = 99;
  in.key = "k";
  in.value = "v";
  const auto payload = lsmdb::EncodeWalPayload(in);
  lsmdb::WalRecord out;
  REQUIRE(lsmdb::DecodeWalPayload(payload, &out).ok());
  REQUIRE(out.sequence == 99);
  REQUIRE(out.key == "k");
  REQUIRE(out.value == "v");
}
