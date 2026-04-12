#include "lsmdb/storage/sstable/flush_manager.h"

namespace lsmdb {

StatusOr<std::shared_ptr<SSTableReader>> FlushManager::FlushToFile(
    MemTable& table, const std::filesystem::path& path) const {
  SSTableWriter writer(options_);
  auto it = table.NewIterator();
  it.SeekToFirst();
  while (it.Valid()) {
    writer.Add(it.entry());
    const std::string key(it.key());
    it.Next();
    while (it.Valid() && it.key() == key) {
      it.Next();
    }
  }
  if (Status s = writer.Finish(path); !s.ok()) {
    return s;
  }
  return SSTableReader::Open(path);
}

}  // namespace lsmdb
