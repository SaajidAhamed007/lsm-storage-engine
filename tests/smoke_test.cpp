#include <catch2/catch_test_macros.hpp>

#include "lsmdb/utils/version.h"

TEST_CASE("version string is non-empty", "[smoke]") {
  const auto version = lsmdb::VersionString();
  REQUIRE_FALSE(version.empty());
  REQUIRE(version == "0.1.0");
}
