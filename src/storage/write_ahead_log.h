#ifndef WRITE_AHEAD_LOG_H_
#define WRITE_AHEAD_LOG_H_

#include "disk_manager.h"
#include <set>

// Physical undo WAL. One epoch spans two Database checkpoints. Before-images
// reach stable storage before any corresponding database overwrite is allowed.
class WriteAheadLog {
 public:
  WriteAheadLog(const std::filesystem::path& path, DiskManager::IOHook hook);
  ~WriteAheadLog();
  WriteAheadLog(const WriteAheadLog&) = delete;
  WriteAheadLog& operator=(const WriteAheadLog&) = delete;
  void BeforeWrite(PageID id);
  // Caller must first flush its database stream. Sync data, then retire WAL.
  void Commit();
 private:
  void Recover();
  void Begin();
  void Remove();
  void Sync(int fd, DiskManager::IOOperation operation);
  void Event(DiskManager::IOOperation operation);
  int database_ = -1, directory_ = -1, log_ = -1;
  uint64_t original_size_ = 0, device_ = 0, inode_ = 0, log_size_ = 0;
  std::filesystem::path path_;
  DiskManager::IOHook hook_;
  std::set<PageID> logged_;
};
#endif
