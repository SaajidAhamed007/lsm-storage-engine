#pragma once

#include <filesystem>

#include "lsmdb/status.h"

namespace lsmdb {

// Suffix used while a file is still being written. Recovery ignores these and
// deletes any left behind by a crash.
constexpr const char *kSstTempSuffix = ".tmp";

// Flushes a directory entry so that creations, renames, and removals inside it
// survive a power loss. Without this, fsync-ing a file is not enough: the file
// may be durable while its name is not.
[[nodiscard]] Status SyncDirectory(const std::filesystem::path &dir);

} // namespace lsmdb
