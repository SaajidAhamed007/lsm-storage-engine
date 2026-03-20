#include "lsmdb/utils/version.h"

#include <fmt/format.h>

namespace lsmdb {

std::string VersionString() {
  return fmt::format("{}.{}.{}", kVersionMajor, kVersionMinor, kVersionPatch);
}

}  // namespace lsmdb
