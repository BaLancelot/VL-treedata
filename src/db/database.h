#ifndef DATABASE_H_
#define DATABASE_H_

#include "../storage/disk_manager.h"
#include "../record/record_manager.h"

#include <memory>

// Single-owner, single-threaded page-level database. Call Close() explicitly
// to observe save errors; destruction makes a best-effort save. Clean shutdown
// is supported, but checkpoints are not crash-atomic. Do not open the same file
// concurrently through another Database, DiskManager, or BufferPool.
class Database {
 public:
  enum class Mode { Create, Open };
  Database(const std::filesystem::path& path, Mode mode, DiskManager::IOHook hook = {});
  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  Page AllocatePage();
  Page ReadPage(PageID id);
  void WritePage(const Page& page);
  void DeletePage(PageID id);

  PageID GetRootPageID() const;
  void SetRootPageID(PageID id);
  void SetRecordFreeSpace(PageID id, uint32_t bytes);
  PageID GetFitPageID(size_t bytes) const;

  void Checkpoint();
  // Releases the file even when saving fails. After a previous failure, releases
  // without checkpointing and throws. Subsequent Close calls are no-ops.
  void Close();

 private:
  void RequireOpen() const;
  void RequireUserPage(PageID id) const;
  void LoadMetadata(const std::filesystem::path& path);

  bool failed_ = false;
  std::unique_ptr<DiskManager> disk_;
  RecordManager records_;
  PageID root_ = INVALID_PAGE_ID;
  std::vector<PageID> metadata_pages_;
};

#endif  // DATABASE_H_
