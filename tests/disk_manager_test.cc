#include "storage/disk_manager.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace {

// An exclusive temporary file keeps runs isolated and is removed on failure too.
class TemporaryDatabase {
 public:
  TemporaryDatabase() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "vl-treedata-test-XXXXXX").string();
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
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void CheckPage(const Page& actual, const Page& expected) {
  Require(actual.GetPageID() == expected.GetPageID(), "Page ID changed");
  Require(std::equal(expected.GetData(), expected.GetData() + PAGE_SIZE,
                     actual.GetData()), "Persisted page bytes do not match");
}

void RequireDeletedReadRejected(DiskManager& disk, PageID id) {
  bool rejected = false;
  try {
    disk.ReadPage(id);
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  Require(rejected, "Reading a deleted page should throw");
}

}  // namespace

int main() {
  try {
    TemporaryDatabase file;
    Page first;
    Page second;
    Page replacement;
    PageID next_id;
    std::vector<PageID> reusable_ids;

    {
      DiskManager disk(file.path);
      disk.RestoreMetadataState({}, 1);  // Page 0 is reserved for metadata.
      first = Page(disk.AllocatePageID());
      second = Page(disk.AllocatePageID());
      Require(first.GetPageID() != second.GetPageID(),
              "New allocations should have distinct IDs");
      for (size_t i = 0; i < PAGE_SIZE; ++i) {
        first.GetData()[i] = static_cast<std::byte>(i % 256);
        second.GetData()[i] = static_cast<std::byte>((i * 7 + 19) % 256);
      }
      disk.WritePage(first);
      disk.WritePage(second);
      next_id = disk.GetNextPageID();
    }  // Close the stream before reopening to verify persisted bytes.

    {
      DiskManager disk(file.path);
      // Allocator metadata persistence belongs to the future database layer;
      // this test explicitly restores the state saved by the caller.
      disk.RestoreMetadataState({}, next_id);
      CheckPage(disk.ReadPage(first.GetPageID()), first);
      CheckPage(disk.ReadPage(second.GetPageID()), second);
      disk.DeletePage(first.GetPageID());
      RequireDeletedReadRejected(disk, first.GetPageID());
      reusable_ids = disk.GetReusablePageIDs();
      next_id = disk.GetNextPageID();
    }

    {
      DiskManager disk(file.path);
      disk.RestoreMetadataState(reusable_ids, next_id);
      RequireDeletedReadRejected(disk, first.GetPageID());
      replacement = Page(disk.AllocatePageID());
      Require(replacement.GetPageID() == first.GetPageID(),
              "Deleted page ID was not reused");
      Require(disk.GetNextPageID() == next_id,
              "Reusing an ID should not advance the allocator");
      Require(disk.GetReusablePageIDs().empty(),
              "Reallocated ID should leave the reusable list");
      std::fill(replacement.GetData(), replacement.GetData() + PAGE_SIZE,
                std::byte{0xAB});
      disk.WritePage(replacement);
    }

    {
      DiskManager disk(file.path);
      disk.RestoreMetadataState({}, next_id);
      CheckPage(disk.ReadPage(replacement.GetPageID()), replacement);
      CheckPage(disk.ReadPage(second.GetPageID()), second);
    }
  } catch (const std::exception& error) {
    std::cerr << "Disk persistence test failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
