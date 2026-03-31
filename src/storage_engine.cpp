#include "lsmdb/storage_engine.h"

#include <utility>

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

class MemTableIteratorAdapter final : public Iterator {
 public:
  explicit MemTableIteratorAdapter(MemTable::Iterator it,
                                   std::string start,
                                   std::string end)
      : it_(it), start_(std::move(start)), end_(std::move(end)) {
    if (!start_.empty()) {
      it_.Seek(start_);
    } else {
      it_.SeekToFirst();
    }
    SkipInvisible();
  }

  [[nodiscard]] bool Valid() const override {
    return it_.Valid() && status_.ok() && InRange();
  }

  void SeekToFirst() override {
    if (!start_.empty()) {
      it_.Seek(start_);
    } else {
      it_.SeekToFirst();
    }
    SkipInvisible();
  }

  void Seek(std::string_view key) override {
    std::string target(key);
    if (!start_.empty() && target < start_) {
      target = start_;
    }
    it_.Seek(target);
    SkipInvisible();
  }

  void Next() override {
    if (!it_.Valid()) {
      return;
    }
    const std::string cur(it_.key());
    it_.Next();
    while (it_.Valid() && it_.key() == cur) {
      it_.Next();
    }
    SkipInvisible();
  }

  [[nodiscard]] std::string_view key() const override { return it_.key(); }
  [[nodiscard]] std::string_view value() const override { return it_.value(); }
  [[nodiscard]] Status status() const override { return status_; }

 private:
  [[nodiscard]] bool InRange() const {
    if (!it_.Valid()) {
      return false;
    }
    if (!end_.empty() && it_.key() >= end_) {
      return false;
    }
    return true;
  }

  void SkipInvisible() {
    while (it_.Valid() && InRange()) {
      if (it_.type() == ValueType::kDelete) {
        const std::string cur(it_.key());
        it_.Next();
        while (it_.Valid() && it_.key() == cur) {
          it_.Next();
        }
        continue;
      }
      // Skip older versions of the same key.
      // Iterator already yields newest first; peek not needed — Next() skips.
      break;
    }
  }

  MemTable::Iterator it_;
  std::string start_;
  std::string end_;
  Status status_;
};

}  // namespace

StorageEngine::StorageEngine(DBOptions options)
    : options_(std::move(options)),
      memtable_(std::make_unique<MemTable>()) {}

StorageEngine::StorageEngine(StorageEngine&& other) noexcept
    : options_(std::move(other.options_)),
      open_(other.open_),
      last_sequence_(other.last_sequence_),
      memtable_(std::move(other.memtable_)),
      wal_(std::move(other.wal_)) {
  other.open_ = false;
}

StorageEngine& StorageEngine::operator=(StorageEngine&& other) noexcept {
  if (this != &other) {
    if (open_) {
      (void)Close();
    }
    options_ = std::move(other.options_);
    open_ = other.open_;
    last_sequence_ = other.last_sequence_;
    memtable_ = std::move(other.memtable_);
    wal_ = std::move(other.wal_);
    other.open_ = false;
  }
  return *this;
}

StorageEngine::~StorageEngine() {
  if (open_) {
    (void)Close();
  }
}

std::filesystem::path StorageEngine::WalPath() const {
  return options_.db_path / "wal" / "000001.wal";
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

Status StorageEngine::RecoverFromWal() {
  return WalReader::Replay(
      WalPath().string(), [&](const WalRecord& record) -> Status {
        if (record.sequence > last_sequence_) {
          last_sequence_ = record.sequence;
        }
        if (record.type == WalRecordType::kPut) {
          memtable_->Put(record.key, record.value, record.sequence);
        } else if (record.type == WalRecordType::kDelete) {
          memtable_->Delete(record.key, record.sequence);
        } else {
          return Status::Corruption("unknown wal record during recovery");
        }
        return Status::OK();
      });
}

Status StorageEngine::OpenWalWriter() {
  auto writer =
      WalWriter::Open(WalPath().string(), options_.options.sync_writes);
  if (!writer.ok()) {
    return writer.status();
  }
  wal_ = std::make_unique<WalWriter>(std::move(writer.value()));
  return Status::OK();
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
  if (Status s = engine.RecoverFromWal(); !s.ok()) {
    return s;
  }
  if (Status s = engine.OpenWalWriter(); !s.ok()) {
    return s;
  }

  engine.open_ = true;
  LogInfo("opened database at {} (seq={})", options.db_path.string(),
          engine.last_sequence_);
  return engine;
}

Status StorageEngine::Put(std::string_view key, std::string_view value) {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  if (key.empty()) {
    return Status::InvalidArgument("key must not be empty");
  }

  const SequenceNumber seq = last_sequence_ + 1;
  WalRecord record;
  record.type = WalRecordType::kPut;
  record.sequence = seq;
  record.key = std::string(key);
  record.value = std::string(value);

  if (Status s = wal_->Append(record); !s.ok()) {
    return s;
  }
  memtable_->Put(key, value, seq);
  last_sequence_ = seq;
  return Status::OK();
}

Status StorageEngine::Delete(std::string_view key) {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  if (key.empty()) {
    return Status::InvalidArgument("key must not be empty");
  }

  const SequenceNumber seq = last_sequence_ + 1;
  WalRecord record;
  record.type = WalRecordType::kDelete;
  record.sequence = seq;
  record.key = std::string(key);

  if (Status s = wal_->Append(record); !s.ok()) {
    return s;
  }
  memtable_->Delete(key, seq);
  last_sequence_ = seq;
  return Status::OK();
}

StatusOr<std::string> StorageEngine::Get(std::string_view key) const {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  return memtable_->GetValue(key);
}

std::unique_ptr<Iterator> StorageEngine::NewIterator(
    std::string_view start, std::string_view end) const {
  if (!open_ || !memtable_) {
    return std::make_unique<EmptyIterator>();
  }
  return std::make_unique<MemTableIteratorAdapter>(
      memtable_->NewIterator(), std::string(start), std::string(end));
}

Status StorageEngine::Close() {
  if (!open_) {
    return Status::OK();
  }
  if (wal_) {
    if (Status s = wal_->Close(); !s.ok()) {
      return s;
    }
    wal_.reset();
  }
  open_ = false;
  LogInfo("closed database at {}", options_.db_path.string());
  return Status::OK();
}

}  // namespace lsmdb
