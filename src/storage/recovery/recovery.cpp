#include "lsmdb/storage/recovery/recovery.h"

#include "lsmdb/utils/logger.h"

namespace lsmdb {

Status Recovery::ReplayWalWith(const std::filesystem::path& wal_path,
                               const ApplyFn& apply) {
  return WalReader::Replay(wal_path.string(), apply);
}

Status Recovery::ReplayWal(const std::filesystem::path& wal_path,
                           MemTable* memtable,
                           SequenceNumber* last_sequence) {
  if (memtable == nullptr || last_sequence == nullptr) {
    return Status::InvalidArgument("recovery requires memtable and sequence");
  }

  std::size_t count = 0;
  Status s = ReplayWalWith(wal_path, [&](const WalRecord& record) -> Status {
    if (record.sequence > *last_sequence) {
      *last_sequence = record.sequence;
    }
    if (record.type == WalRecordType::kPut) {
      memtable->Put(record.key, record.value, record.sequence);
    } else if (record.type == WalRecordType::kDelete) {
      memtable->Delete(record.key, record.sequence);
    } else {
      return Status::Corruption("unknown wal record during recovery");
    }
    ++count;
    return Status::OK();
  });
  if (s.ok() && count > 0) {
    LogInfo("recovered {} wal records (seq={})", count, *last_sequence);
  }
  return s;
}

}  // namespace lsmdb
