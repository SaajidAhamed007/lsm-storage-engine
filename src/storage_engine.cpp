#include "lsmdb/storage_engine.h"

#include <system_error>

#include "lsmdb/utils/logger.h"

namespace lsmdb {
namespace {

class EmptyIterator final : public Iterator {
 public:
  [[nodiscard]] bool Valid() const override { return false; }
  void SeekToFirst() override {}
  void Seek(std::string_view /*key*/) override {}
  void Next() override {}
  [[nodiscard]] std::string_view key() const override { return {}; }
  [[nodiscard]] std::string_view value() const override { return {}; }
  [[nodiscard]] Status status() const override { return Status::OK(); }
};

}  // namespace

StorageEngine::StorageEngine(DBOptions options)
    : options_(std::move(options)) {}

StorageEngine::~StorageEngine() {
  if (open_) {
    (void)Close();
  }
}

StatusOr<StorageEngine> StorageEngine::Open(const DBOptions& options) {
  if (options.db_path.empty()) {
    return Status::InvalidArgument("db_path must not be empty");
  }

  const bool exists = std::filesystem::exists(options.db_path);
  if (!exists && !options.create_if_missing) {
    return Status::InvalidArgument(
        fmt::format("database path does not exist: {}",
                    options.db_path.string()));
  }
  if (exists && options.error_if_exists) {
    return Status::InvalidArgument(
        fmt::format("database path already exists: {}",
                    options.db_path.string()));
  }

  StorageEngine engine(options);
  if (Status s = engine.EnsureDirectoryLayout(); !s.ok()) {
    return s;
  }

  engine.open_ = true;
  LogInfo("opened database at {}", options.db_path.string());
  return engine;
}

Status StorageEngine::EnsureDirectoryLayout() const {
  const auto& root = options_.db_path;
  const std::filesystem::path dirs[] = {
      root,
      root / "wal",
      root / "sstables",
      root / "sstables" / "L0",
      root / "sstables" / "L1",
      root / "sstables" / "L2",
      root / "metadata",
      root / "logs",
  };

  std::error_code ec;
  for (const auto& dir : dirs) {
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      return Status::IOError(
          fmt::format("failed to create directory {}: {}", dir.string(),
                      ec.message()));
    }
  }
  return Status::OK();
}

Status StorageEngine::Put(std::string_view /*key*/,
                          std::string_view /*value*/) {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  return Status::NotSupported("Put not implemented yet");
}

Status StorageEngine::Delete(std::string_view /*key*/) {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  return Status::NotSupported("Delete not implemented yet");
}

StatusOr<std::string> StorageEngine::Get(std::string_view /*key*/) const {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  return Status::NotSupported("Get not implemented yet");
}

std::unique_ptr<Iterator> StorageEngine::NewIterator(
    std::string_view /*start*/, std::string_view /*end*/) const {
  return std::make_unique<EmptyIterator>();
}

Status StorageEngine::Close() {
  if (!open_) {
    return Status::OK();
  }
  open_ = false;
  LogInfo("closed database at {}", options_.db_path.string());
  return Status::OK();
}

}  // namespace lsmdb
