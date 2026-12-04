#ifndef DATABASE_H_
#define DATABASE_H_

#include "../storage/buffer_pool.h"
#include "../record/record_manager.h"
#include "../record/record.h"

#include <memory>

// Single-owner, single-threaded page-level database. Call Close() explicitly
// to observe save errors; destruction makes a best-effort save. Clean shutdown
// uses a physical undo WAL: Open recovers the last committed checkpoint.
// Database holds an exclusive advisory file lock. Do not bypass it with raw I/O.
class Database {
 public:
  enum class Mode { Create, Open };
  Database(const std::filesystem::path& path, Mode mode, DiskManager::IOHook hook = {},
           size_t pool_size = 64);
  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  // Detached page values: WritePage copies edits into the cache.
  Page AllocatePage();
  Page ReadPage(PageID id);
  void WritePage(const Page& page);
  void DeletePage(PageID id);

  // Nonempty byte records; mutations update the free-space directory.
  RecordID InsertRecord(const std::vector<std::byte>& bytes);
  std::vector<std::byte> ReadRecord(RecordID id);
  void DeleteRecord(RecordID id); // Rejects a missing/deleted slot.
  void UpdateRecord(RecordID id, const std::vector<std::byte>& bytes);

  PageID GetRootPageID() const;
  void SetRootPageID(PageID id);
  void SetRecordFreeSpace(PageID id, uint32_t bytes);
  PageID GetFitPageID(size_t bytes) const;

  StorageStats GetStats() const;
  void ResetStats(); // Counters only; does not clear or warm the cache.

  void Checkpoint();
  // Releases the file even when saving fails. After a previous failure, releases
  // without checkpointing and throws. Subsequent Close calls are no-ops.
  void Close();

 private:
  // Multi-page tree mutations must disable saving if an operation fails midway.
  friend class BPlusTree;
  friend class KeyValueStore;
  void RequireOpen() const;
  void RequireUserPage(PageID id) const;
  Page ReadRecordPage(PageID id);
  void SaveRecordPage(Page& page);
  void Unpin(PageID id, bool dirty);
  void ReleaseStorage() noexcept;
  void LoadMetadata(const std::filesystem::path& path);

  bool failed_ = false;
  std::unique_ptr<DiskManager> disk_;
  // Declared after disk so automatic destruction also respects its lifetime.
  std::unique_ptr<BufferPool> pool_;
  RecordManager records_;
  PageID root_ = INVALID_PAGE_ID;
  std::vector<PageID> metadata_pages_;
};

#endif  // DATABASE_H_
