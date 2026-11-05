#include "db/database.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace {
void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}
template <typename Operation>
void Reject(Operation operation, const char* message) {
  bool rejected = false;
  try { operation(); } catch (const std::runtime_error&) { rejected = true; }
  Require(rejected, message);
}

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() / "vl-db-test-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    Require(mkdtemp(name.data()) != nullptr, "Cannot create test directory");
    path = name.data();
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
  std::filesystem::path path;
};

void TestLifecycle(const std::filesystem::path& path) {
  PageID saved_id, deleted_id;
  {
    Database db(path, Database::Mode::Create);
    Require(db.GetRootPageID() == INVALID_PAGE_ID, "New tree should be empty");
    Page saved = db.AllocatePage();
    saved_id = saved.GetPageID();
    Require(saved_id == 1, "Page zero should be reserved");
    for (size_t i = 0; i < PAGE_SIZE; ++i) {
      saved.GetData()[i] = static_cast<std::byte>(i % 256);
    }
    db.WritePage(saved);
    db.SetRootPageID(saved_id);
    db.SetRecordFreeSpace(saved_id, 123);
    deleted_id = db.AllocatePage().GetPageID();
    db.SetRecordFreeSpace(deleted_id, 456);
    db.DeletePage(deleted_id);
    Require(db.GetFitPageID(124) == INVALID_PAGE_ID, "Deletion should remove record metadata");
    Reject([&] { db.ReadPage(0); }, "Header must be protected");
    Reject([&] { db.DeletePage(saved_id); }, "Root deletion must be rejected");
    db.Close();
    db.Close();
    Reject([&] { db.AllocatePage(); }, "Closed database should reject operations");
  }
  const auto file_size = std::filesystem::file_size(path);
  Reject([&] { Database duplicate(path, Database::Mode::Create); },
         "Create must not overwrite an existing file");
  Require(std::filesystem::file_size(path) == file_size, "Create truncated existing file");
  {
    Database db(path, Database::Mode::Open);
    Require(db.GetRootPageID() == saved_id, "Root was not restored");
    Require(db.GetFitPageID(123) == saved_id, "Record metadata was not restored");
    Page saved = db.ReadPage(saved_id);
    for (size_t i = 0; i < PAGE_SIZE; ++i) {
      Require(saved.GetData()[i] == static_cast<std::byte>(i % 256), "Data did not survive reopening");
    }
    Reject([&] { db.ReadPage(deleted_id); }, "Deleted page should stay deleted");
    Page reused = db.AllocatePage();
    Require(reused.GetPageID() == deleted_id, "Reusable IDs were not restored");
    Require(std::all_of(reused.GetData(), reused.GetData() + PAGE_SIZE,
                        [](std::byte value) { return value == std::byte{0}; }),
            "Reused page should be zeroed");
    db.SetRootPageID(INVALID_PAGE_ID);
    db.DeletePage(saved_id);
    // Destructor should save normal shutdown state too.
  }
  {
    Database db(path, Database::Mode::Open);
    Require(db.GetRootPageID() == INVALID_PAGE_ID, "Destructor did not save root");
    Require(db.GetFitPageID(1) == INVALID_PAGE_ID, "Deleted record metadata survived");
    Require(db.AllocatePage().GetPageID() == saved_id, "Destructor did not save allocator");
    db.Close();
  }
}

void TestOverflow(const std::filesystem::path& path) {
  std::vector<PageID> live;
  std::vector<PageID> deleted;
  {
    Database db(path, Database::Mode::Create);
    for (size_t i = 0; i < 1200; ++i) {
      auto id = db.AllocatePage().GetPageID();
      if (i % 2 == 0) {
        live.push_back(id);
        db.SetRecordFreeSpace(id, 100);
      } else {
        deleted.push_back(id);
      }
    }
    for (auto id : deleted) db.DeletePage(id);
    db.SetRootPageID(live.front());
    db.Checkpoint();  // 600 free IDs + 600 pairs exceed one overflow page.
    const auto size = std::filesystem::file_size(path);
    db.Checkpoint();
    Require(std::filesystem::file_size(path) == size, "Checkpoint leaked metadata pages");
    db.Close();
  }
  {
    Database db(path, Database::Mode::Open);
    Require(db.GetRootPageID() == live.front(), "Overflow root was not restored");
    for (auto id : live) {
      Require(db.GetFitPageID(100) == id, "Overflow record metadata was lost");
      db.SetRecordFreeSpace(id, 0);
    }
    // Overflow pages are appended and must not be exposed as user pages.
    for (size_t i = 0; i < 2; ++i) {
      Reject([&] { db.ReadPage(static_cast<PageID>(1201 + i)); },
             "Overflow pages must be protected");
    }
    for (auto it = deleted.rbegin(); it != deleted.rend(); ++it) {
      Require(db.AllocatePage().GetPageID() == *it, "Overflow reusable IDs were lost");
    }
    // Shrink metadata; retained overflow pages must still decode correctly.
    db.SetRootPageID(INVALID_PAGE_ID);
    for (auto id : live) db.DeletePage(id);
    db.Close();
  }
  {
    Database db(path, Database::Mode::Open);
    Require(db.GetFitPageID(1) == INVALID_PAGE_ID, "Shrunk metadata did not reload");
    Require(db.AllocatePage().GetPageID() == live.back(), "Shrunk free list did not reload");
    db.Close();
  }
}

void CorruptByte(const std::filesystem::path& path, size_t offset, char value) {
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  stream.seekp(offset);
  stream.put(value);
  stream.close();
  Require(!stream.fail(), "Test could not corrupt fixture");
}

void TestInvalidFiles(const std::filesystem::path& directory) {
  auto original = directory / "valid.db";
  {
    Database db(original, Database::Mode::Create);
    auto id = db.AllocatePage().GetPageID();
    db.SetRecordFreeSpace(id, 100);  // Creates an overflow page at ID 2.
    db.Close();
  }
  auto invalid = directory / "invalid.db";
  auto reset = [&] {
    std::filesystem::copy_file(original, invalid, std::filesystem::copy_options::overwrite_existing);
  };
  reset();
  CorruptByte(invalid, 1, 'X');
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Bad magic should fail");
  reset();
  CorruptByte(invalid, 9, 2);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Unknown version should fail");
  reset();
  for (size_t i = 0; i < 4; ++i) CorruptByte(invalid, 13 + i, i == 0 ? 2 : 0);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Root cannot reference metadata");
  reset();
  CorruptByte(invalid, 29, 2);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Incomplete payload should fail");
  reset();
  // Replace the record entry's page ID with the reserved metadata page ID.
  for (size_t i = 0; i < 4; ++i) CorruptByte(invalid, 2 * PAGE_SIZE + 9 + i, i == 0 ? 2 : 0);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Record directory cannot reference metadata");
  reset();
  std::filesystem::resize_file(invalid, PAGE_SIZE - 1);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Truncated header should fail");
  reset();
  std::filesystem::resize_file(invalid, 2 * PAGE_SIZE);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Truncated overflow should fail");
  reset();
  // Change the overflow page's next pointer from INVALID_PAGE_ID to itself.
  for (size_t i = 0; i < 4; ++i) CorruptByte(invalid, 2 * PAGE_SIZE + 1 + i, i == 0 ? 2 : 0);
  Reject([&] { Database db(invalid, Database::Mode::Open); }, "Metadata cycle should fail");
  auto missing = directory / "missing.db";
  Reject([&] { Database db(missing, Database::Mode::Open); }, "Open should not create missing files");
  Require(!std::filesystem::exists(missing), "Open created a missing file");
}
}  // namespace

int main() {
  try {
    TemporaryDirectory directory;
    TestLifecycle(directory.path / "lifecycle.db");
    TestOverflow(directory.path / "overflow.db");
    TestInvalidFiles(directory.path);
  } catch (const std::exception& error) {
    std::cerr << "Database test failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
