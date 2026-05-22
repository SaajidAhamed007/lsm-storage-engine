#include "lsmdb/utils/file_util.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <fmt/format.h>

namespace lsmdb {

Status SyncDirectory(const std::filesystem::path &dir) {
  const auto target = dir.empty() ? std::filesystem::path(".") : dir;
  const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return Status::IOError(fmt::format("failed to open directory {}: {}",
                                       target.string(), std::strerror(errno)));
  }
  if (::fsync(fd) != 0) {
    const int err = errno;
    ::close(fd);
    return Status::IOError(fmt::format("directory fsync failed for {}: {}",
                                       target.string(), std::strerror(err)));
  }
  if (::close(fd) != 0) {
    return Status::IOError(fmt::format("directory close failed for {}: {}",
                                       target.string(), std::strerror(errno)));
  }
  return Status::OK();
}

} // namespace lsmdb
