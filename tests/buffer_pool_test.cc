#include "storage/buffer_pool.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace {

class TemporaryDatabase {
 public:
  TemporaryDatabase() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "vl-buffer-test-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    int descriptor = mkstemp(name.data());
    if (descriptor == -1) {
      throw std::runtime_error("Cannot create temporary database");
    }
    close(descriptor);
    path = name.data();
  }
  ~TemporaryDatabase() {
    std::error_code error;
    std::filesystem::remove(path, error);
  }
  std::filesystem::path path;
};

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void Fill(Page* page, std::byte value) {
  Require(page != nullptr, "Expected an available frame");
  std::fill(page->GetData(), page->GetData() + PAGE_SIZE, value);
}

void CheckBytes(const Page& page, std::byte value) {
  Require(std::all_of(page.GetData(), page.GetData() + PAGE_SIZE,
                      [value](std::byte byte) { return byte == value; }),
          "Page bytes changed or were not persisted");
}

void TestPinningAndPersistence() {
  TemporaryDatabase file;
  PageID first_id;
  PageID second_id;
  PageID next_id;
  {
    DiskManager disk(file.path);
    disk.RestoreMetadataState({}, 1);
    {
      BufferPool pool(1, disk);
      Page* first = pool.NewPage(&first_id);
      Fill(first, std::byte{0x11});
      Require(first->GetPinCount() == 1, "New page should have one pin");
      Require(pool.FetchPage(first_id) == first && first->GetPinCount() == 2,
              "Resident fetch should reuse the frame and add a pin");
      PageID unused = INVALID_PAGE_ID;
      const auto before_allocation = disk.GetNextPageID();
      Require(pool.NewPage(&unused) == nullptr,
              "Cannot evict a pinned page for allocation");
      Require(disk.GetNextPageID() == before_allocation,
              "Failed allocation should not consume a page ID");
      Require(!pool.DeletePage(first_id), "Cannot delete a pinned page");
      Require(pool.UnpinPage(first_id, true), "First unpin failed");
      Require(first->GetPinCount() == 1, "One pin should remain");
      Require(pool.NewPage(&unused) == nullptr,
              "A remaining pin should prevent eviction");
      Require(pool.UnpinPage(first_id, false), "Final unpin failed");
      Require(!pool.UnpinPage(first_id, false), "Cannot unpin below zero");
      Require(first->IsDirty(), "Unpin(false) should preserve dirty state");

      Page* second = pool.NewPage(&second_id);  // Flushes dirty first page.
      Fill(second, std::byte{0x22});
      Require(pool.FetchPage(first_id) == nullptr,
              "Fetch cannot evict the pinned second page");
      CheckBytes(disk.ReadPage(first_id), std::byte{0x11});
      Require(pool.UnpinPage(second_id, true), "Second page unpin failed");

      first = pool.FetchPage(first_id);  // Flushes second and reloads first.
      Require(first != nullptr && first->GetPinCount() == 1,
              "Reloaded page should be pinned");
      CheckBytes(*first, std::byte{0x11});
      Require(!first->IsDirty(), "Reloaded page should be clean");
      Fill(first, std::byte{0x33});
      Require(pool.UnpinPage(first_id, true), "Modified page unpin failed");
      Require(pool.FlushPage(first_id), "Explicit flush failed");
      Require(!first->IsDirty() && first->GetPinCount() == 0,
              "Flush should clear dirty state without changing pins");
      Require(!pool.FlushPage(second_id), "Nonresident flush should fail");
      Require(!pool.UnpinPage(second_id, false), "Nonresident unpin should fail");

      first = pool.FetchPage(first_id);
      Fill(first, std::byte{0x44});
      Require(pool.UnpinPage(first_id, true), "Final modification unpin failed");
      // Pool destruction must flush this last dirty modification.
    }
    next_id = disk.GetNextPageID();
  }
  {
    DiskManager disk(file.path);
    disk.RestoreMetadataState({}, next_id);
    CheckBytes(disk.ReadPage(first_id), std::byte{0x44});
    CheckBytes(disk.ReadPage(second_id), std::byte{0x22});
  }
}

void TestLRUEviction() {
  TemporaryDatabase file;
  DiskManager disk(file.path);
  disk.RestoreMetadataState({}, 1);
  BufferPool pool(2, disk);
  PageID first_id, second_id, third_id;
  Fill(pool.NewPage(&first_id), std::byte{1});
  Fill(pool.NewPage(&second_id), std::byte{2});
  Require(pool.UnpinPage(first_id, true), "First unpin failed");
  Require(pool.UnpinPage(second_id, true), "Second unpin failed");
  Require(pool.FetchPage(first_id) != nullptr, "Resident fetch failed");
  Require(pool.UnpinPage(first_id, false), "Refresh unpin failed");
  Fill(pool.NewPage(&third_id), std::byte{3});
  // Refreshing first makes second the least recently used eligible frame.
  Require(!pool.FlushPage(second_id), "LRU page should have been evicted");
  Require(pool.FlushPage(first_id), "Most recent page should remain resident");
  CheckBytes(disk.ReadPage(second_id), std::byte{2});
  Require(pool.UnpinPage(third_id, true), "Third unpin failed");
  pool.FlushAllPages();
  CheckBytes(disk.ReadPage(third_id), std::byte{3});
}

void TestDeletion() {
  TemporaryDatabase file;
  DiskManager disk(file.path);
  disk.RestoreMetadataState({}, 1);
  BufferPool pool(1, disk);
  PageID first_id, reused_id, other_id;
  Fill(pool.NewPage(&first_id), std::byte{0xAA});
  Require(!pool.DeletePage(first_id), "Pinned deletion should fail");
  Require(pool.UnpinPage(first_id, true), "Delete preparation unpin failed");
  Require(pool.DeletePage(first_id), "Unpinned resident deletion failed");
  Require(!pool.FlushPage(first_id), "Deleted page should leave the pool");
  bool rejected = false;
  try {
    disk.ReadPage(first_id);
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  Require(rejected, "Deleted page should not be readable");
  Page* reused = pool.NewPage(&reused_id);
  Require(reused != nullptr && reused_id == first_id,
          "Deleted frame and page ID should be reusable");
  CheckBytes(*reused, std::byte{0});
  Require(pool.UnpinPage(reused_id, true), "Reused page unpin failed");
  Require(pool.NewPage(&other_id) != nullptr, "Eviction allocation failed");
  Require(pool.DeletePage(reused_id), "Nonresident deletion failed");
  Require(pool.UnpinPage(other_id, false), "Other page unpin failed");
}

}  // namespace

int main() {
  try {
    TestPinningAndPersistence();
    TestLRUEviction();
    TestDeletion();
  } catch (const std::exception& error) {
    std::cerr << "Buffer pool test failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
