#include "lsmdb/storage_engine.h"

#include <algorithm>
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
  explicit MemTableIteratorAdapter(MemTable::Iterator it, std::string start,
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
      memtable_(std::make_unique<MemTable>()),
      flush_manager_(std::make_unique<FlushManager>(options_.options)) {}

StorageEngine::StorageEngine(StorageEngine&& other) noexcept
    : options_(std::move(other.options_)),
      open_(other.open_),
      last_sequence_(other.last_sequence_),
      next_file_number_(other.next_file_number_),
      memtable_(std::move(other.memtable_)),
      immutable_(std::move(other.immutable_)),
      wal_(std::move(other.wal_)),
      flush_manager_(std::move(other.flush_manager_)),
      tables_(std::move(other.tables_)) {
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
    next_file_number_ = other.next_file_number_;
    memtable_ = std::move(other.memtable_);
    immutable_ = std::move(other.immutable_);
    wal_ = std::move(other.wal_);
    flush_manager_ = std::move(other.flush_manager_);
    tables_ = std::move(other.tables_);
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

std::filesystem::path StorageEngine::NextSSTablePath() {
  const auto name = fmt::format("{:06}.sst", next_file_number_++);
  return options_.db_path / "sstables" / "L0" / name;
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

Status StorageEngine::LoadSSTables() {
  tables_.clear();
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  for (int level = 0; level <= options_.options.max_level; ++level) {
    const auto dir =
        options_.db_path / "sstables" / fmt::format("L{}", level);
    if (!std::filesystem::exists(dir)) {
      continue;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (ec) {
        return Status::IOError(ec.message());
      }
      if (entry.path().extension() == ".sst") {
        files.push_back(entry.path());
      }
    }
  }
  std::sort(files.begin(), files.end());
  for (auto it = files.rbegin(); it != files.rend(); ++it) {
    auto opened = SSTableReader::Open(*it);
    if (!opened.ok()) {
      return opened.status();
    }
    const auto& name = it->stem().string();
    try {
      const uint64_t num = std::stoull(name);
      if (num >= next_file_number_) {
        next_file_number_ = num + 1;
      }
    } catch (...) {
    }
    tables_.push_back(std::move(opened.value()));
  }
  return Status::OK();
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

Status StorageEngine::RotateWal() {
  if (wal_) {
    if (Status s = wal_->Close(); !s.ok()) {
      return s;
    }
    wal_.reset();
  }
  std::error_code ec;
  std::filesystem::remove(WalPath(), ec);
  if (ec) {
    return Status::IOError(
        fmt::format("failed to remove wal: {}", ec.message()));
  }
  return OpenWalWriter();
}

StatusOr<StorageEngine> StorageEngine::Open(const DBOptions& options) {
  if (options.db_path.empty()) {
    return Status::InvalidArgument("db_path must not be empty");
  }

  const bool exists = std::filesystem::exists(options.db_path);
  if (!exists && !options.create_if_missing) {
    return Status::InvalidArgument(fmt::format(
        "database path does not exist: {}", options.db_path.string()));
  }
  if (exists && options.error_if_exists) {
    return Status::InvalidArgument(fmt::format(
        "database path already exists: {}", options.db_path.string()));
  }

  StorageEngine engine(options);
  if (Status s = engine.EnsureDirectoryLayout(); !s.ok()) {
    return s;
  }
  if (Status s = engine.LoadSSTables(); !s.ok()) {
    return s;
  }
  if (Status s = engine.RecoverFromWal(); !s.ok()) {
    return s;
  }
  if (Status s = engine.OpenWalWriter(); !s.ok()) {
    return s;
  }

  engine.open_ = true;
  LogInfo("opened database at {} (seq={}, sstables={})",
          options.db_path.string(), engine.last_sequence_,
          engine.tables_.size());
  return engine;
}

Status StorageEngine::MaybeFlush() {
  if (memtable_->ApproximateMemoryUsage() <
      options_.options.write_buffer_size) {
    return Status::OK();
  }
  if (immutable_ != nullptr) {
    if (Status s = FlushImmutable(); !s.ok()) {
      return s;
    }
  }
  immutable_ = std::move(memtable_);
  memtable_ = std::make_unique<MemTable>();
  return FlushImmutable();
}

Status StorageEngine::FlushImmutable() {
  if (immutable_ == nullptr || immutable_->empty()) {
    immutable_.reset();
    return Status::OK();
  }
  const auto path = NextSSTablePath();
  auto flushed = flush_manager_->FlushToFile(*immutable_, path);
  if (!flushed.ok()) {
    return flushed.status();
  }
  tables_.insert(tables_.begin(), std::move(flushed.value()));
  immutable_.reset();
  if (Status s = RotateWal(); !s.ok()) {
    return s;
  }
  LogInfo("flushed immutable memtable to {}", path.string());
  return Status::OK();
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
  return MaybeFlush();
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
  return MaybeFlush();
}

std::optional<Entry> StorageEngine::GetFromMemTables(
    std::string_view key) const {
  if (auto mem = memtable_->Get(key); mem.has_value()) {
    return mem;
  }
  if (immutable_ != nullptr) {
    return immutable_->Get(key);
  }
  return std::nullopt;
}

StatusOr<std::string> StorageEngine::Get(std::string_view key) const {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }

  if (auto mem = GetFromMemTables(key); mem.has_value()) {
    if (mem->IsTombstone()) {
      return Status::NotFound("key deleted");
    }
    return mem->value;
  }

  for (const auto& table : tables_) {
    auto found = table->Get(key);
    if (!found.ok()) {
      return found.status();
    }
    if (found.value().has_value()) {
      if (found.value()->IsTombstone()) {
        return Status::NotFound("key deleted");
      }
      return found.value()->value;
    }
  }
  return Status::NotFound("key not found");
}

Status StorageEngine::Flush() {
  if (!open_) {
    return Status::InvalidArgument("database is not open");
  }
  if (immutable_ != nullptr) {
    if (Status s = FlushImmutable(); !s.ok()) {
      return s;
    }
  }
  if (memtable_->empty()) {
    return Status::OK();
  }
  immutable_ = std::move(memtable_);
  memtable_ = std::make_unique<MemTable>();
  return FlushImmutable();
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
