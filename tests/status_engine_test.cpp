#include <catch2/catch_test_macros.hpp>

#include <filesystem>

#include "lsmdb/status.h"
#include "lsmdb/storage_engine.h"

TEST_CASE("Status OK and error factories", "[status]") {
  REQUIRE(lsmdb::Status::OK().ok());
  REQUIRE(lsmdb::Status::OK().ToString() == "OK");

  const auto missing = lsmdb::Status::NotFound("key");
  REQUIRE_FALSE(missing.ok());
  REQUIRE(missing.IsNotFound());
  REQUIRE(missing.ToString() == "NotFound: key");

  const auto io = lsmdb::Status::IOError("disk full");
  REQUIRE(io.IsIOError());
}

TEST_CASE("StatusOr carries value or status", "[status]") {
  lsmdb::StatusOr<int> ok_value = 42;
  REQUIRE(ok_value.ok());
  REQUIRE(ok_value.value() == 42);

  lsmdb::StatusOr<int> err = lsmdb::Status::NotFound("x");
  REQUIRE_FALSE(err.ok());
  REQUIRE(err.status().IsNotFound());
  REQUIRE(err.value_or(7) == 7);
}

TEST_CASE("StorageEngine Open creates directory layout", "[engine]") {
  const auto root =
      std::filesystem::temp_directory_path() / "lsmdb_commit2_open";
  std::filesystem::remove_all(root);

  lsmdb::DBOptions opts;
  opts.db_path = root;
  opts.create_if_missing = true;

  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE(opened.ok());
  auto& db = opened.value();
  REQUIRE(db.IsOpen());

  REQUIRE(std::filesystem::is_directory(root / "wal"));
  REQUIRE(std::filesystem::is_directory(root / "sstables" / "L0"));
  REQUIRE(std::filesystem::is_directory(root / "sstables" / "L1"));
  REQUIRE(std::filesystem::is_directory(root / "sstables" / "L2"));
  REQUIRE(std::filesystem::is_directory(root / "metadata"));
  REQUIRE(std::filesystem::is_directory(root / "logs"));

  const auto put = db.Put("a", "b");
  REQUIRE_FALSE(put.ok());
  REQUIRE(put.code() == lsmdb::ErrorCode::kNotSupported);
  REQUIRE(db.Close().ok());
  REQUIRE_FALSE(db.IsOpen());

  std::filesystem::remove_all(root);
}

TEST_CASE("StorageEngine rejects empty path", "[engine]") {
  lsmdb::DBOptions opts;
  opts.db_path.clear();
  auto opened = lsmdb::StorageEngine::Open(opts);
  REQUIRE_FALSE(opened.ok());
  REQUIRE(opened.status().code() == lsmdb::ErrorCode::kInvalidArgument);
}
