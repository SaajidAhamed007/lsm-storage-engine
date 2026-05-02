#pragma once

#include <filesystem>
#include <functional>

#include "lsmdb/entry.h"
#include "lsmdb/status.h"
#include "lsmdb/storage/memtable/memtable.h"
#include "lsmdb/storage/wal/wal.h"

namespace lsmdb {

class Recovery {
 public:
  using ApplyFn = std::function<Status(const WalRecord&)>;

  // Replay WAL into memtable and update last_sequence.
  [[nodiscard]] static Status ReplayWal(const std::filesystem::path& wal_path,
                                        MemTable* memtable,
                                        SequenceNumber* last_sequence);

  // Apply WAL records via callback (for custom recovery paths / tests).
  [[nodiscard]] static Status ReplayWalWith(const std::filesystem::path& wal_path,
                                            const ApplyFn& apply);
};

}  // namespace lsmdb
