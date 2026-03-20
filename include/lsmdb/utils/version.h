#pragma once

#include <string>

namespace lsmdb {

constexpr int kVersionMajor = 0;
constexpr int kVersionMinor = 1;
constexpr int kVersionPatch = 0;

[[nodiscard]] std::string VersionString();

}  // namespace lsmdb
