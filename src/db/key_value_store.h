#ifndef KEY_VALUE_STORE_H_
#define KEY_VALUE_STORE_H_

#include "database.h"
#include "../index/bplus_tree.h"
#include <string>
#include <utility>

// Owns a database whose index records are exclusively owned string values.
// Do not mix this API with raw Database/BPlusTree modifications to the same file.
// Each successful mutation commits via Database::Checkpoint. After a storage
// failure, close and reopen for WAL recovery; a commit error may have committed.
class KeyValueStore {
 public:
  KeyValueStore(const std::filesystem::path& path, Database::Mode mode,
                DiskManager::IOHook hook = {}, size_t pool_size = 64)
      : db_(path, mode, std::move(hook), pool_size), tree_(db_) {}
  bool Insert(Key key, const std::string& value);
  std::optional<std::string> Get(Key key);
  // Preserves RecordID; growth requires enough space on the existing page.
  bool Update(Key key, const std::string& value);
  bool Delete(Key key);
  std::vector<std::pair<Key, std::string>> Scan(Key lower, Key upper, size_t limit);
  void Checkpoint() { db_.Checkpoint(); }
  void Close() { db_.Close(); }
  StorageStats GetStats() const { return db_.GetStats(); }
 private:
  Database db_;
  BPlusTree tree_;
};
#endif
