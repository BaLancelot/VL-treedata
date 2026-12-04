#include "write_ahead_log.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr size_t HEADER_SIZE = 44;
constexpr size_t RECORD_SIZE = 4 + PAGE_SIZE + 4;
constexpr char MAGIC[] = "VLUNDO01";
using Operation = DiskManager::IOOperation;
void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void Put(std::byte* data, uint64_t value, size_t size) {
  for (size_t i = 0; i < size; ++i) data[i] = static_cast<std::byte>((value >> (8 * i)) & 255);
}
uint64_t Get(const std::byte* data, size_t size) {
  uint64_t value = 0;
  for (size_t i = 0; i < size; ++i) value |= std::to_integer<uint64_t>(data[i]) << (8 * i);
  return value;
}
uint32_t CRC(const std::byte* data, size_t size) {
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < size; ++i) {
    crc ^= std::to_integer<uint32_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
  }
  return ~crc;
}
void Read(int fd, std::byte* data, size_t size, uint64_t offset) {
  while (size) {
    auto n = pread(fd, data, size, static_cast<off_t>(offset));
    if (n < 0 && errno == EINTR) continue;
    Check(n > 0, "Cannot read WAL or database before-image");
    data += n; size -= n; offset += n;
  }
}
void Write(int fd, const std::byte* data, size_t size, uint64_t offset) {
  while (size) {
    auto n = pwrite(fd, data, size, static_cast<off_t>(offset));
    if (n < 0 && errno == EINTR) continue;
    Check(n > 0, "Cannot write WAL or recovery page");
    data += n; size -= n; offset += n;
  }
}
uint64_t Size(int fd) {
  struct stat status{};
  Check(fstat(fd, &status) == 0 && status.st_size >= 0, "Cannot stat WAL/database");
  return static_cast<uint64_t>(status.st_size);
}
void Close(int& fd) { if (fd >= 0) ::close(fd); fd = -1; }
}

WriteAheadLog::WriteAheadLog(const std::filesystem::path& file, DiskManager::IOHook hook)
    : hook_(std::move(hook)) {
  auto canonical = std::filesystem::canonical(file);
  path_ = canonical.string() + ".wal";
  try {
    database_ = ::open(canonical.c_str(), O_RDWR | O_CLOEXEC);
    Check(database_ >= 0, "Cannot open database for WAL");
    Check(flock(database_, LOCK_EX | LOCK_NB) == 0, "Database is already open by another owner");
    struct stat status{};
    Check(fstat(database_, &status) == 0, "Cannot identify database");
    device_ = status.st_dev; inode_ = status.st_ino;
    directory_ = ::open(canonical.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    Check(directory_ >= 0, "Cannot open database directory");
    Recover();
  } catch (...) {
    Close(log_); Close(directory_); Close(database_);
    throw;
  }
}
WriteAheadLog::~WriteAheadLog() {
  // Never commit or remove an active journal during exception cleanup.
  Close(log_); Close(directory_); Close(database_);
}
void WriteAheadLog::Event(Operation operation) { if (hook_) hook_(operation); }
void WriteAheadLog::Sync(int fd, Operation operation) {
  Event(operation);
  int result;
  do { result = fsync(fd); } while (result < 0 && errno == EINTR);
  Check(result == 0, "Cannot sync WAL/database/directory");
#ifdef __APPLE__
  // macOS fsync alone need not flush a drive's volatile write cache.
  if (operation != Operation::DirectorySync) {
    do { result = fcntl(fd, F_FULLFSYNC); } while (result < 0 && errno == EINTR);
    Check(result == 0, "Cannot fully sync WAL/database");
  }
#endif
}
void WriteAheadLog::Remove() {
  Event(Operation::WalRemove);
  Check(::unlink(path_.c_str()) == 0, "Cannot retire WAL");
  Sync(directory_, Operation::DirectorySync);
  Close(log_);
  logged_.clear();
}
void WriteAheadLog::Begin() {
  original_size_ = Size(database_);
  Check(original_size_ % PAGE_SIZE == 0, "Database length is not page aligned");
  log_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  Check(log_ >= 0, "Cannot create WAL; preserve any existing sidecar for recovery");
  std::array<std::byte, HEADER_SIZE> header{};
  std::memcpy(header.data(), MAGIC, 8);
  Put(header.data() + 8, 1, 4);
  Put(header.data() + 12, PAGE_SIZE, 4);
  Put(header.data() + 16, device_, 8);
  Put(header.data() + 24, inode_, 8);
  Put(header.data() + 32, original_size_, 8);
  Put(header.data() + 40, CRC(header.data(), 40), 4);
  Event(Operation::WalAppend);
  Write(log_, header.data(), header.size(), 0);
  Sync(log_, Operation::WalSync);
  // Makes the WAL directory entry (and a newly created database) durable.
  Sync(directory_, Operation::DirectorySync);
  log_size_ = HEADER_SIZE;
}
void WriteAheadLog::BeforeWrite(PageID id) {
  if (log_ < 0) Begin();
  const uint64_t offset = static_cast<uint64_t>(id) * PAGE_SIZE;
  if (offset >= original_size_ || logged_.count(id)) return;
  std::array<std::byte, RECORD_SIZE> record{};
  Put(record.data(), id, 4);
  Read(database_, record.data() + 4, PAGE_SIZE, offset);
  Put(record.data() + 4 + PAGE_SIZE, CRC(record.data(), 4 + PAGE_SIZE), 4);
  Event(Operation::WalAppend);
  Write(log_, record.data(), record.size(), log_size_);
  Sync(log_, Operation::WalSync);
  log_size_ += record.size();
  logged_.insert(id);
}
void WriteAheadLog::Commit() {
  Sync(database_, Operation::DatabaseSync);
  if (log_ >= 0) Remove();
}
void WriteAheadLog::Recover() {
  log_ = ::open(path_.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (log_ < 0) {
    Check(errno == ENOENT, "Cannot open existing WAL");
    return;
  }
  auto size = Size(log_);
  // No data writes are allowed until a complete header is synced.
  if (size < HEADER_SIZE) { Remove(); return; }
  std::array<std::byte, HEADER_SIZE> header{};
  Read(log_, header.data(), header.size(), 0);
  Check(std::memcmp(header.data(), MAGIC, 8) == 0 && Get(header.data() + 8, 4) == 1 &&
        Get(header.data() + 12, 4) == PAGE_SIZE &&
        Get(header.data() + 40, 4) == CRC(header.data(), 40), "Invalid WAL header/checksum");
  Check(Get(header.data() + 16, 8) == device_ && Get(header.data() + 24, 8) == inode_,
        "WAL belongs to a different database file");
  original_size_ = Get(header.data() + 32, 8);
  Check(original_size_ % PAGE_SIZE == 0 && original_size_ <= Size(database_), "Invalid WAL original size");
  const auto count = (size - HEADER_SIZE) / RECORD_SIZE;
  std::array<std::byte, RECORD_SIZE> record{};
  // Validate every complete record before changing the file. An incomplete
  // final record cannot have authorized its database overwrite and is ignored.
  for (uint64_t i = 0; i < count; ++i) {
    Read(log_, record.data(), record.size(), HEADER_SIZE + i * RECORD_SIZE);
    auto id = static_cast<PageID>(Get(record.data(), 4));
    Check(static_cast<uint64_t>(id) * PAGE_SIZE < original_size_ &&
          Get(record.data() + 4 + PAGE_SIZE, 4) == CRC(record.data(), 4 + PAGE_SIZE) &&
          logged_.insert(id).second, "Invalid WAL page/checksum");
  }
  for (uint64_t i = 0; i < count; ++i) {
    Read(log_, record.data(), record.size(), HEADER_SIZE + i * RECORD_SIZE);
    Event(Operation::RecoveryWrite);
    Write(database_, record.data() + 4, PAGE_SIZE, Get(record.data(), 4) * PAGE_SIZE);
  }
  Event(Operation::RecoveryTruncate);
  Check(ftruncate(database_, static_cast<off_t>(original_size_)) == 0, "Cannot restore database length");
  Sync(database_, Operation::DatabaseSync);
  Remove();
}
