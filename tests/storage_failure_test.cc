#include "db/database.h"
#include "storage/buffer_pool.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace {
void Require(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}
template <class F> void Reject(F operation) {
  bool threw = false;
  try { operation(); } catch (const std::runtime_error&) { threw = true; }
  Require(threw, "Expected operation to fail");
}
struct Directory {
  std::filesystem::path path;
  Directory() {
    auto pattern = (std::filesystem::temp_directory_path() / "vl-failure-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    Require(mkdtemp(name.data()) != nullptr, "Cannot create temporary directory");
    path = name.data();
  }
  ~Directory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};
using Operation = DiskManager::IOOperation;
struct Fault {
  Operation operation = Operation::Write;
  int remaining = 0;
  int calls = 0;
  void operator()(Operation current) {
    ++calls;
    if (current == operation && remaining > 0 && --remaining == 0)
      throw std::runtime_error("Injected I/O failure");
  }
};
void EmptyFile(const std::filesystem::path& path) { std::ofstream file(path); }

void TestRejectedFetch(const std::filesystem::path& path) {
  EmptyFile(path);
  DiskManager disk(path);
  disk.RestoreMetadataState({}, 1);
  BufferPool pool(1, disk);
  Reject([&] { pool.FetchPage(77); });
  Require(!disk.HasFailed(), "Invalid ID poisoned disk");
  PageID id;
  Page* page = pool.NewPage(&id);
  Require(page != nullptr, "Rejected fetch lost free frame");
  page->GetData()[10] = std::byte{42};
  pool.UnpinPage(id, true);
  Reject([&] { pool.FetchPage(77); });
  page = pool.FetchPage(id);
  Require(page && page->GetData()[10] == std::byte{42}, "Rejected fetch lost victim");
  pool.UnpinPage(id, false);
  PageID next;
  Require(pool.NewPage(&next) != nullptr, "Rejected fetch lost LRU eligibility");
  pool.UnpinPage(next, false);
}

void TestAllocationFailure(const std::filesystem::path& path, bool reuse) {
  EmptyFile(path);
  Fault fault;
  DiskManager disk(path, [&](Operation op) { fault(op); });
  disk.RestoreMetadataState({}, 1);
  if (reuse) disk.DeletePage(disk.AllocatePage().GetPageID());
  const auto next = disk.GetNextPageID();
  const auto free = disk.GetReusablePageIDs();
  fault.remaining = 1;
  Reject([&] { disk.AllocatePage(); });
  Require(disk.GetNextPageID() == next && disk.GetReusablePageIDs() == free,
          "Failed write consumed allocator state");
  Require(disk.HasFailed(), "Write failure did not poison disk");
  const int calls = fault.calls;
  Reject([&] { disk.AllocatePage(); });
  Reject([&] { disk.Flush(); });
  Require(fault.calls == calls, "Failed disk attempted more I/O");
}

void TestPoolFailure(const std::filesystem::path& path, Operation operation) {
  EmptyFile(path);
  Fault fault;
  DiskManager disk(path, [&](Operation op) { fault(op); });
  disk.RestoreMetadataState({}, 1);
  auto target = disk.AllocatePage().GetPageID();
  int calls_after_failure;
  {
    BufferPool pool(1, disk);
    PageID id;
    Page* original = pool.NewPage(&id);
    original->GetData()[12] = std::byte{91};
    pool.UnpinPage(id, true);
    fault.operation = operation;
    fault.remaining = 1;
    Reject([&] { pool.FetchPage(target); });
    Require(original->GetPageID() == id && original->IsDirty() &&
                original->GetData()[12] == std::byte{91} && original->GetPinCount() == 0,
            "Failed eviction changed resident page");
    calls_after_failure = fault.calls;
    Reject([&] { pool.FetchPage(id); });
  }
  Require(fault.calls == calls_after_failure, "Destructor retried failed I/O");
}

void TestNewPageFailure(const std::filesystem::path& path, bool occupied) {
  EmptyFile(path);
  Fault fault;
  DiskManager disk(path, [&](Operation op) { fault(op); });
  disk.RestoreMetadataState({}, 1);
  BufferPool pool(1, disk);
  Page* original = nullptr;
  PageID original_id = INVALID_PAGE_ID;
  if (occupied) {
    original = pool.NewPage(&original_id);
    original->GetData()[9] = std::byte{17};
    pool.UnpinPage(original_id, true);
  }
  auto next = disk.GetNextPageID();
  fault.remaining = occupied ? 2 : 1; // Fail initialization after victim flush.
  PageID output = 123;
  Reject([&] { pool.NewPage(&output); });
  Require(output == 123 && disk.GetNextPageID() == next,
          "Failed NewPage changed output or allocator");
  if (occupied) Require(original->GetPageID() == original_id && original->IsDirty() &&
                            original->GetData()[9] == std::byte{17},
                        "Failed NewPage replaced victim");
}

void TestExhaustion(const std::filesystem::path& path) {
  EmptyFile(path);
  DiskManager disk(path);
  disk.RestoreMetadataState({}, INVALID_PAGE_ID - 1);
  BufferPool pool(1, disk);
  PageID output = 123;
  Reject([&] { pool.NewPage(&output); });
  Require(output == 123 && !disk.HasFailed(), "Exhaustion damaged healthy allocator");
  disk.RestoreMetadataState({}, 1);
  Require(pool.NewPage(&output) != nullptr && output == 1,
          "Exhaustion lost free frame");
  pool.UnpinPage(output, false);
}

void TestDatabasePageFailure(const std::filesystem::path& path, Operation operation) {
  Fault fault;
  int calls;
  {
    Database db(path, Database::Mode::Create, [&](Operation op) { fault(op); }, 1);
    auto id = db.AllocatePage().GetPageID();
    db.AllocatePage(); // Evict id so the injected read reaches disk.
    db.Checkpoint();
    fault.operation = operation;
    fault.remaining = 1;
    if (operation == Operation::Read) Reject([&] { db.ReadPage(id); });
    else Reject([&] { db.AllocatePage(); });
    calls = fault.calls;
    Reject([&] { db.AllocatePage(); });
    // Destruction must release without a checkpoint after a page I/O failure.
  }
  Require(fault.calls == calls, "Page failure triggered destructor checkpoint");
}

void TestDestructorFailure(const std::filesystem::path& path) {
  EmptyFile(path);
  Fault fault;
  DiskManager disk(path, [&](Operation op) { fault(op); });
  disk.RestoreMetadataState({}, 1);
  {
    BufferPool pool(1, disk);
    PageID id;
    pool.NewPage(&id);
    pool.UnpinPage(id, true);
    fault.remaining = 1;
  } // A flush exception here must not terminate the process.
  Require(disk.HasFailed(), "Destructor did not attempt flush");
}

void TestDatabaseFailure(const std::filesystem::path& path, Operation operation,
                         int fail_on, bool close) {
  Fault fault;
  int calls_after_failure;
  {
    Database db(path, Database::Mode::Create, [&](Operation op) { fault(op); });
    auto id = db.AllocatePage().GetPageID();
    db.SetRecordFreeSpace(id, 100);
    db.Checkpoint();
    db.SetRecordFreeSpace(id, 200);
    fault.operation = operation;
    fault.remaining = fail_on;
    if (close) Reject([&] { db.Close(); });
    else Reject([&] { db.Checkpoint(); });
    calls_after_failure = fault.calls;
    Reject([&] { db.ReadPage(id); });
    Reject([&] { db.SetRootPageID(id); });
    Reject([&] { db.Checkpoint(); });
    if (!close) Reject([&] { db.Close(); });
    db.Close(); // Release after failure is idempotent.
  }
  Require(fault.calls == calls_after_failure, "Failed database retried checkpoint");
}

void TestDatabaseDirtyFailure(const std::filesystem::path& path, bool eviction) {
  Fault fault;
  int calls;
  {
    Database db(path, Database::Mode::Create, [&](Operation op) { fault(op); }, 1);
    auto page = db.AllocatePage();
    db.SetRecordFreeSpace(page.GetPageID(), 100);
    db.Checkpoint();
    page.GetData()[20] = std::byte{42};
    db.WritePage(page);
    fault.remaining = 1;
    if (eviction) Reject([&] { db.AllocatePage(); });
    else Reject([&] { db.Checkpoint(); });
    calls = fault.calls;
    Reject([&] { db.ReadPage(page.GetPageID()); });
    Reject([&] { db.Close(); });
    db.Close();
  }
  Require(fault.calls == calls, "Dirty write failure retried I/O during close");
  // The hook failed before the data write: metadata must not have been published.
  Database reopened(path, Database::Mode::Open, {}, 1);
  Require(reopened.ReadPage(1).GetData()[20] == std::byte{0},
          "Failed dirty flush was retried");
  Require(reopened.AllocatePage().GetPageID() == 3,
          "Failed eviction published allocator changes");
  reopened.Close();
}

void TestCreationFailure(const std::filesystem::path& path) {
  Fault fault;
  fault.remaining = 1;
  Reject([&] { Database db(path, Database::Mode::Create, [&](Operation op) { fault(op); }); });
  Require(!std::filesystem::exists(path), "Failed create left unusable file");
  Database db(path, Database::Mode::Create);
  db.Close();
  const auto size = std::filesystem::file_size(path);
  Reject([&] { Database duplicate(path, Database::Mode::Create); });
  Require(std::filesystem::file_size(path) == size, "Duplicate create damaged existing file");
}

void TestRealShortRead(const std::filesystem::path& path) {
  EmptyFile(path);
  DiskManager disk(path);
  disk.RestoreMetadataState({}, 2);
  Reject([&] { disk.ReadPage(1); });
  Require(disk.HasFailed(), "Real short read did not poison disk");
  Reject([&] { disk.Flush(); });
}
} // namespace

int main() {
  try {
    Directory dir;
    TestRejectedFetch(dir.path / "rejected");
    TestAllocationFailure(dir.path / "fresh", false);
    TestAllocationFailure(dir.path / "reuse", true);
    TestPoolFailure(dir.path / "read", Operation::Read);
    TestPoolFailure(dir.path / "write", Operation::Write);
    TestNewPageFailure(dir.path / "new-free", false);
    TestNewPageFailure(dir.path / "new-victim", true);
    TestExhaustion(dir.path / "exhaustion");
    TestDatabasePageFailure(dir.path / "db-read", Operation::Read);
    TestDatabasePageFailure(dir.path / "db-allocate", Operation::Write);
    TestDestructorFailure(dir.path / "destructor");
    TestDatabaseFailure(dir.path / "overflow", Operation::Write, 1, false);
    TestDatabaseFailure(dir.path / "header", Operation::Write, 2, false);
    TestDatabaseFailure(dir.path / "flush", Operation::Flush, 2, false);
    TestDatabaseFailure(dir.path / "close", Operation::Flush, 3, true);
    TestDatabaseDirtyFailure(dir.path / "dirty-checkpoint", false);
    TestDatabaseDirtyFailure(dir.path / "dirty-eviction", true);
    TestCreationFailure(dir.path / "create");
    TestRealShortRead(dir.path / "short");
  } catch (const std::exception& error) {
    std::cerr << "Storage failure test failed: " << error.what() << '\n';
    return 1;
  }
}
