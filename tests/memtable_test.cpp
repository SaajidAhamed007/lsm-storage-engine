#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "lsmdb/storage/memtable/memtable.h"

TEST_CASE("MemTable put get delete", "[memtable]") {
  lsmdb::MemTable table;
  table.Put("b", "2", 1);
  table.Put("a", "1", 2);
  table.Put("c", "3", 3);

  auto a = table.GetValue("a");
  REQUIRE(a.ok());
  REQUIRE(a.value() == "1");
  REQUIRE(table.GetValue("missing").status().IsNotFound());

  table.Put("a", "1b", 4);
  REQUIRE(table.GetValue("a").value() == "1b");

  table.Delete("a", 5);
  REQUIRE(table.GetValue("a").status().IsNotFound());
  auto tomb = table.Get("a");
  REQUIRE(tomb.has_value());
  REQUIRE(tomb->IsTombstone());
}

TEST_CASE("MemTable ordered iteration", "[memtable]") {
  lsmdb::MemTable table;
  table.Put("c", "3", 1);
  table.Put("a", "1", 2);
  table.Put("b", "2", 3);
  table.Put("a", "1x", 4);

  auto it = table.NewIterator();
  it.SeekToFirst();
  REQUIRE(it.Valid());
  REQUIRE(it.key() == "a");
  REQUIRE(it.sequence() == 4);
  it.Next();
  REQUIRE(it.key() == "a");
  REQUIRE(it.sequence() == 2);
  it.Next();
  REQUIRE(it.key() == "b");
  it.Next();
  REQUIRE(it.key() == "c");
  it.Next();
  REQUIRE_FALSE(it.Valid());
}

TEST_CASE("MemTable seek", "[memtable]") {
  lsmdb::MemTable table;
  table.Put("a", "1", 1);
  table.Put("c", "3", 2);
  table.Put("e", "5", 3);

  auto it = table.NewIterator();
  it.Seek("b");
  REQUIRE(it.Valid());
  REQUIRE(it.key() == "c");
}
