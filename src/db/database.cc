#include "database.h"
#include "../record/record_page.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <utility>
#include <unistd.h>

namespace {
constexpr char MAGIC[] = "VLTREEDB";
constexpr uint32_t VERSION = 1;
constexpr size_t MAGIC_OFFSET = 1;
constexpr size_t VERSION_OFFSET = 9;
constexpr size_t ROOT_OFFSET = 13;
constexpr size_t NEXT_OFFSET = 17;
constexpr size_t HEAD_OFFSET = 21;
constexpr size_t FREE_COUNT_OFFSET = 25;
constexpr size_t RECORD_COUNT_OFFSET = 29;
constexpr size_t CHAIN_NEXT_OFFSET = 1;
constexpr size_t CHAIN_COUNT_OFFSET = 5;
constexpr size_t CHAIN_DATA_OFFSET = 9;
constexpr size_t WORDS_PER_PAGE = (PAGE_SIZE - CHAIN_DATA_OFFSET) / 4;

// Explicit little-endian fields avoid struct padding and host byte order.
void Put(Page& page, size_t offset, uint32_t value) {
  for (size_t i = 0; i < 4; ++i) {
    page.GetData()[offset + i] = static_cast<std::byte>((value >> (8 * i)) & 255);
  }
}
uint32_t Get(const Page& page, size_t offset) {
  uint32_t value = 0;
  for (size_t i = 0; i < 4; ++i) {
    value |= std::to_integer<uint32_t>(page.GetData()[offset + i]) << (8 * i);
  }
  return value;
}
void Check(bool valid, const char* message) {
  if (!valid) throw std::runtime_error(message);
}
}  // namespace

Database::Database(const std::filesystem::path& path, Mode mode, DiskManager::IOHook hook,
                   size_t pool_size) {
  Check(pool_size >= 1 && pool_size <= UINT16_MAX, "Invalid buffer pool size");
  if (mode == Mode::Create) {
    Check(!std::filesystem::exists(path.string() + ".wal"), "Existing WAL must be recovered with its database");
    // Exclusive creation must never truncate an existing database.
    int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    Check(descriptor != -1, "Cannot create database: path exists or is inaccessible");
    ::close(descriptor);
    try {
      disk_ = std::make_unique<DiskManager>(path, std::move(hook), true);
      disk_->RestoreMetadataState({}, 1);
      pool_ = std::make_unique<BufferPool>(pool_size, *disk_, false);
      Checkpoint();
    } catch (...) {
      const bool owned_wal = disk_ != nullptr;
      ReleaseStorage();
      std::error_code ignored;
      if (owned_wal) std::filesystem::remove(path.string() + ".wal", ignored);
      std::filesystem::remove(path, ignored);
      throw;
    }
  } else {
    disk_ = std::make_unique<DiskManager>(path, std::move(hook), true);
    LoadMetadata(path);
    pool_ = std::make_unique<BufferPool>(pool_size, *disk_, false);
  }
}

Database::~Database() {
  try {
    Close();
  } catch (...) {
    // Explicit Close() is required when the caller needs error reporting.
  }
}

void Database::RequireOpen() const {
  Check(disk_ != nullptr, "Database is closed");
  Check(!failed_, "Database failed; close without saving");
  disk_->RequireHealthy();
}

void Database::RequireUserPage(PageID id) const {
  RequireOpen();
  const auto& free = disk_->GetReusablePageIDs();
  Check(id > 0 && id < disk_->GetNextPageID() &&
            std::find(free.begin(), free.end(), id) == free.end() &&
            std::find(metadata_pages_.begin(), metadata_pages_.end(), id) ==
                metadata_pages_.end(),
        "Not an allocated user page");
}

Page Database::AllocatePage() {
  RequireOpen();
  // Leave INVALID_PAGE_ID available as a sentinel in persisted metadata.
  Check(!disk_->GetReusablePageIDs().empty() ||
            disk_->GetNextPageID() < INVALID_PAGE_ID - 1,
        "Page ID space exhausted");
  PageID id;
  Page* resident = pool_->NewPage(&id);
  Check(resident != nullptr, "No available buffer frame");
  Page result(id);
  std::memcpy(result.GetData(), resident->GetData(), PAGE_SIZE);
  Unpin(id, false);
  return result;
}

Page Database::ReadPage(PageID id) {
  RequireUserPage(id);
  Page* resident = pool_->FetchPage(id);
  Check(resident != nullptr, "No available buffer frame");
  Page result(id);
  std::memcpy(result.GetData(), resident->GetData(), PAGE_SIZE);
  Unpin(id, false);
  return result;
}

void Database::WritePage(const Page& page) {
  RequireUserPage(page.GetPageID());
  Page* resident = pool_->FetchPage(page.GetPageID());
  Check(resident != nullptr, "No available buffer frame");
  // Copy only bytes: caller values must never overwrite cache pin/dirty state.
  std::memcpy(resident->GetData(), page.GetData(), PAGE_SIZE);
  Unpin(page.GetPageID(), true);
}

void Database::DeletePage(PageID id) {
  RequireUserPage(id);
  Check(id != root_, "Cannot delete the current tree root");
  Check(pool_->DeletePage(id), "Cannot delete a pinned page");
  if (records_.GetMetadataState().count(id)) records_.DeletePageFreeSpaceInfo(id);
}

PageID Database::GetRootPageID() const {
  RequireOpen();
  return root_;
}

void Database::SetRootPageID(PageID id) {
  RequireOpen();
  if (id != INVALID_PAGE_ID) RequireUserPage(id);
  root_ = id;
}

void Database::SetRecordFreeSpace(PageID id, uint32_t bytes) {
  RequireUserPage(id);
  Check(bytes <= PAGE_SIZE, "Invalid record free-space value");
  records_.SetPageFreeSpaceInfo(id, bytes);
}

PageID Database::GetFitPageID(size_t bytes) const {
  RequireOpen();
  return records_.GetFitPageID(bytes);
}

void Database::Checkpoint() {
  RequireOpen();
  try {
    // Metadata never enters the cache. Publish it only after cached data flushes.
    pool_->FlushAllPages();
    disk_->Flush();
    const auto& records = records_.GetMetadataState();
    Check(records.size() <= UINT32_MAX && disk_->GetReusablePageIDs().size() <= UINT32_MAX,
          "Metadata count exceeds file format limits");
    // Keep overflow pages reserved across checkpoints, appending when needed.
    while (metadata_pages_.size() * WORDS_PER_PAGE <
           disk_->GetReusablePageIDs().size() + 2 * records.size()) {
      Check(disk_->GetNextPageID() < INVALID_PAGE_ID - 1,
            "Page ID space exhausted");
      metadata_pages_.reserve(metadata_pages_.size() + 1);
      metadata_pages_.push_back(disk_->AllocatePageID(false));
    }
    std::vector<uint32_t> words(disk_->GetReusablePageIDs().begin(),
                                disk_->GetReusablePageIDs().end());
    for (const auto& [id, space] : records) {
      words.push_back(id);
      words.push_back(space);
    }
    size_t position = 0;
    for (size_t i = 0; i < metadata_pages_.size(); ++i) {
      Page page(metadata_pages_[i]);
      page.SetPageType(PageType::METADATA);
      Put(page, CHAIN_NEXT_OFFSET,
          i + 1 < metadata_pages_.size() ? metadata_pages_[i + 1] : INVALID_PAGE_ID);
      auto count = std::min(WORDS_PER_PAGE, words.size() - position);
      Put(page, CHAIN_COUNT_OFFSET, static_cast<uint32_t>(count));
      for (size_t j = 0; j < count; ++j) {
        Put(page, CHAIN_DATA_OFFSET + j * 4, words[position++]);
      }
      disk_->WritePage(page);
    }
    disk_->Flush();
    Page header(0);
    header.SetPageType(PageType::METADATA);
    std::memcpy(header.GetData() + MAGIC_OFFSET, MAGIC, 8);
    Put(header, VERSION_OFFSET, VERSION);
    Put(header, ROOT_OFFSET, root_);
    Put(header, NEXT_OFFSET, disk_->GetNextPageID());
    Put(header, HEAD_OFFSET, metadata_pages_.empty() ? INVALID_PAGE_ID : metadata_pages_[0]);
    Put(header, FREE_COUNT_OFFSET, static_cast<uint32_t>(disk_->GetReusablePageIDs().size()));
    Put(header, RECORD_COUNT_OFFSET, static_cast<uint32_t>(records.size()));
    disk_->WritePage(header);
    disk_->Flush();
    disk_->Commit();
  } catch (...) {
    failed_ = true;
    throw;
  }
}

void Database::LoadMetadata(const std::filesystem::path& path) {
  Page header = disk_->ReadPage(0);
  Check(header.GetPageType() == PageType::METADATA &&
            std::memcmp(header.GetData() + MAGIC_OFFSET, MAGIC, 8) == 0,
        "Not a VL-treedata database");
  Check(Get(header, VERSION_OFFSET) == VERSION, "Unsupported database format version");
  auto next = Get(header, NEXT_OFFSET);
  Check(next >= 1 && next != INVALID_PAGE_ID &&
            std::filesystem::file_size(path) >= static_cast<uint64_t>(next) * PAGE_SIZE,
        "Invalid allocator state or truncated database");
  disk_->RestoreMetadataState({}, next);  // Bootstrap reading the metadata chain.
  const uint64_t free_count = Get(header, FREE_COUNT_OFFSET);
  const uint64_t record_count = Get(header, RECORD_COUNT_OFFSET);
  const uint64_t expected = free_count + 2 * record_count;
  Check(expected <= static_cast<uint64_t>(next - 1) * WORDS_PER_PAGE,
        "Invalid metadata counts");
  std::set<PageID> reserved;
  std::vector<uint32_t> words;
  auto id = Get(header, HEAD_OFFSET);
  while (id != INVALID_PAGE_ID) {
    Check(id > 0 && id < next && reserved.insert(id).second,
          "Invalid or cyclic metadata chain");
    metadata_pages_.push_back(id);
    auto page = disk_->ReadPage(id);
    auto count = Get(page, CHAIN_COUNT_OFFSET);
    Check(page.GetPageType() == PageType::METADATA && count <= WORDS_PER_PAGE &&
              words.size() + count <= expected,
          "Invalid metadata overflow page");
    for (size_t i = 0; i < count; ++i) words.push_back(Get(page, CHAIN_DATA_OFFSET + i * 4));
    id = Get(page, CHAIN_NEXT_OFFSET);
  }
  Check(words.size() == expected, "Incomplete metadata chain");
  std::vector<PageID> free;
  for (size_t i = 0; i < free_count; ++i) {
    auto free_id = words[i];
    Check(free_id > 0 && free_id < next && reserved.insert(free_id).second,
          "Invalid, duplicate, or reserved reusable page ID");
    free.push_back(free_id);
  }
  std::map<PageID, uint32_t> record_space;
  for (size_t i = static_cast<size_t>(free_count); i < words.size(); i += 2) {
    Check(words[i] > 0 && words[i] < next && !reserved.count(words[i]) &&
              words[i + 1] <= PAGE_SIZE && record_space.emplace(words[i], words[i + 1]).second,
          "Invalid record free-space metadata");
  }
  root_ = Get(header, ROOT_OFFSET);
  Check(root_ == INVALID_PAGE_ID || (root_ > 0 && root_ < next && !reserved.count(root_)),
        "Invalid tree root page ID");
  disk_->RestoreMetadataState(free, next);
  records_.RestoreMetadataState(record_space);
}

void Database::Close() {
  if (!disk_) return;
  if (failed_ || disk_->HasFailed()) {
    ReleaseStorage();
    throw std::runtime_error("Database closed after failure; changes were not checkpointed");
  }
  try {
    Checkpoint();
  } catch (...) {
    ReleaseStorage();
    throw;
  }
  ReleaseStorage();
}

void Database::Unpin(PageID id, bool dirty) {
  try {
    Check(pool_->UnpinPage(id, dirty), "Cannot release internal page pin");
  } catch (...) {
    // LRU insertion can allocate. Do not continue with an unreleased pin.
    failed_ = true;
    throw;
  }
}

void Database::ReleaseStorage() noexcept {
  // Database owns persistence; this pool never flushes during destruction.
  pool_.reset();
  disk_.reset();
}

namespace {
void ValidateRecordSize(const std::vector<std::byte>& bytes) {
  Page empty;
  RecordPage records(empty);
  records.Initialize();
  Check(!bytes.empty() && bytes.size() <= records.GetMaximumRecordSizeFit(),
        "Record must be nonempty and fit in one page");
}
} // namespace

Page Database::ReadRecordPage(PageID id) {
  Page page = ReadPage(id);
  RecordPage(page).Validate();
  return page;
}

void Database::SaveRecordPage(Page& page) {
  const auto fit = RecordPage(page).GetMaximumRecordSizeFit();
  try {
    WritePage(page);
    records_.SetPageFreeSpaceInfo(page.GetPageID(), fit);
  } catch (...) {
    // A cache write may have succeeded before directory allocation failed.
    // Do not checkpoint potentially inconsistent page/directory state.
    failed_ = true;
    throw;
  }
}

RecordID Database::InsertRecord(const std::vector<std::byte>& bytes) {
  RequireOpen();
  ValidateRecordSize(bytes); // Reject before allocating or changing any page.
  PageID id;
  while ((id = records_.GetFitPageID(bytes.size())) != INVALID_PAGE_ID) {
    Page page = ReadRecordPage(id);
    RecordPage records(page);
    if (!records.CanFit(bytes.size())) {
      // Raw page callers may have supplied an overestimate. Refresh and retry.
      records_.SetPageFreeSpaceInfo(id, records.GetMaximumRecordSizeFit());
      continue;
    }
    const auto slot = records.Insert(bytes);
    SaveRecordPage(page);
    return {id, slot};
  }
  Page page = AllocatePage();
  try {
    RecordPage records(page);
    records.Initialize();
    const auto slot = records.Insert(bytes);
    SaveRecordPage(page);
    return {page.GetPageID(), slot};
  } catch (...) {
    failed_ = true; // A new ID was already consumed; do not save partial work.
    throw;
  }
}

std::vector<std::byte> Database::ReadRecord(RecordID id) {
  Page page = ReadRecordPage(id.page_id);
  return RecordPage(page).GetRecordData(id.slot);
}

void Database::DeleteRecord(RecordID id) {
  Page page = ReadRecordPage(id.page_id);
  RecordPage records(page);
  records.GetRecordData(id.slot); // Enforce live-slot semantics for deletion.
  records.Delete(id.slot);
  SaveRecordPage(page); // Keep empty pages registered for future slot reuse.
}

void Database::UpdateRecord(RecordID id, const std::vector<std::byte>& bytes) {
  RequireOpen();
  ValidateRecordSize(bytes);
  Page page = ReadRecordPage(id.page_id);
  RecordPage records(page);
  records.Update(id.slot, bytes); // Work on a detached copy; rejection changes nothing.
  SaveRecordPage(page);
}

StorageStats Database::GetStats() const {
  RequireOpen();
  return {disk_->GetStats(), pool_->GetStats()};
}

void Database::ResetStats() {
  RequireOpen();
  disk_->ResetStats();
  pool_->ResetStats();
}
