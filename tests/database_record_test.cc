#include "db/database.h"
#include "record/record_page.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
template<class F> void Reject(F operation) {
  bool rejected = false;
  try { operation(); } catch (const std::exception&) { rejected = true; }
  Require(rejected, "Operation should have been rejected");
}
struct Directory {
  std::filesystem::path path;
  Directory() {
    auto pattern = (std::filesystem::temp_directory_path() / "vl-record-db-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    Require(mkdtemp(name.data()) != nullptr, "Cannot create fixture");
    path = name.data();
  }
  ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
std::vector<std::byte> Bytes(size_t size, unsigned char value) {
  return std::vector<std::byte>(size, static_cast<std::byte>(value));
}
void CheckDirectory(Database& db, PageID id) {
  auto page = db.ReadPage(id);
  RecordPage records(page);
  records.Validate();
  const auto fit = records.GetMaximumRecordSizeFit();
  // Used in fixtures with only one registered record page.
  Require(db.GetFitPageID(fit) == id, "Directory understates available space");
  Require(db.GetFitPageID(static_cast<size_t>(fit) + 1) == INVALID_PAGE_ID,
          "Directory overstates available space");
}
void TestMutations(const std::filesystem::path& path) {
  RecordID left, middle, right, reused;
  {
    Database db(path, Database::Mode::Create, {}, 1);
    Reject([&] { db.InsertRecord({}); });
    Reject([&] { db.InsertRecord(Bytes(PAGE_SIZE, 1)); });
    left = db.InsertRecord(Bytes(700, 1));
    Require(left.page_id == 1, "Rejected inserts consumed IDs");
    CheckDirectory(db, left.page_id);
    middle = db.InsertRecord(Bytes(700, 2));
    right = db.InsertRecord(Bytes(700, 3));
    Require(left.page_id == middle.page_id && middle.page_id == right.page_id,
            "Insertion did not reuse free space");
    CheckDirectory(db, left.page_id);
    db.UpdateRecord(middle, Bytes(1200, 4));
    CheckDirectory(db, left.page_id);
    Require(db.ReadRecord(left) == Bytes(700, 1) && db.ReadRecord(right) == Bytes(700, 3),
            "Growth changed neighbors");
    db.UpdateRecord(middle, Bytes(100, 5));
    CheckDirectory(db, left.page_id);
    db.UpdateRecord(middle, Bytes(100, 6));
    const auto before = db.ReadPage(left.page_id);
    Reject([&] { db.UpdateRecord(middle, Bytes(4000, 7)); });
    Reject([&] { db.UpdateRecord(middle, {}); });
    Reject([&] { db.UpdateRecord(middle, Bytes(PAGE_SIZE, 7)); });
    auto after = db.ReadPage(left.page_id);
    Require(std::equal(before.GetData(), before.GetData() + PAGE_SIZE, after.GetData()),
            "Rejected update changed page bytes");
    CheckDirectory(db, left.page_id);
    db.DeleteRecord(middle);
    CheckDirectory(db, left.page_id);
    Reject([&] { db.ReadRecord(middle); });
    Reject([&] { db.UpdateRecord(middle, Bytes(10, 8)); });
    Reject([&] { db.DeleteRecord(middle); });
    Reject([&] { db.ReadRecord({left.page_id, UINT16_MAX}); });
    Require(db.ReadRecord(right) == Bytes(700, 3), "Compaction changed neighbor identity");
    reused = db.InsertRecord(Bytes(500, 9));
    Require(reused.page_id == middle.page_id && reused.slot == middle.slot,
            "Deleted slot was not reused");
    CheckDirectory(db, left.page_id);
    db.Close();
    Reject([&] { db.ReadRecord(left); });
    Reject([&] { db.InsertRecord(Bytes(1, 1)); });
  }
  {
    Database db(path, Database::Mode::Open, {}, 1);
    Require(db.ReadRecord(left) == Bytes(700, 1) && db.ReadRecord(right) == Bytes(700, 3) &&
                db.ReadRecord(reused) == Bytes(500, 9), "Records did not survive reopening");
    CheckDirectory(db, left.page_id);
    db.DeleteRecord(left);
    db.DeleteRecord(right);
    db.DeleteRecord(reused);
    CheckDirectory(db, left.page_id);
    auto replacement = db.InsertRecord(Bytes(1000, 10));
    Require(replacement.page_id == left.page_id, "Empty record page was not reused");
    // Destructor checkpoint persists this insertion.
  }
  Database db(path, Database::Mode::Open, {}, 1);
  Require(db.ReadRecord({left.page_id, 0}) == Bytes(1000, 10), "Destructor lost record");
}
void TestManyPages(const std::filesystem::path& path) {
  std::vector<RecordID> ids;
  {
    Database db(path, Database::Mode::Create, {}, 1);
    for (int i = 0; i < 12; ++i) ids.push_back(db.InsertRecord(Bytes(3000, i + 1)));
    for (int i = 11; i >= 0; --i)
      Require(db.ReadRecord(ids[i]) == Bytes(3000, i + 1), "Eviction lost record");
    db.UpdateRecord(ids[5], Bytes(1000, 77));
    auto extra = db.InsertRecord(Bytes(2000, 88));
    Require(extra.page_id == ids[5].page_id, "Shrink did not update directory");
    ids.push_back(extra);
    db.Close();
  }
  Database db(path, Database::Mode::Open, {}, 1);
  for (int i = 0; i < 12; ++i)
    Require(db.ReadRecord(ids[i]) == Bytes(i == 5 ? 1000 : 3000, i == 5 ? 77 : i + 1),
            "Multi-page record did not persist");
  Require(db.ReadRecord(ids.back()) == Bytes(2000, 88), "Extra record missing");
  db.DeleteRecord(ids[0]);
  auto replacement = db.InsertRecord(Bytes(3000, 99));
  Require(replacement.page_id == ids[0].page_id && replacement.slot == ids[0].slot,
          "Restored directory failed to reuse deleted record space");
}
void TestInvalidPages(const std::filesystem::path& path) {
  Database db(path, Database::Mode::Create, {}, 1);
  auto raw = db.AllocatePage();
  Reject([&] { db.ReadRecord({raw.GetPageID(), 0}); });
  Reject([&] { db.ReadRecord({0, 0}); });
  Reject([&] { db.ReadRecord({INVALID_PAGE_ID, 0}); });
  RecordPage(raw).Initialize();
  RecordPage(raw).Insert(Bytes(100, 1));
  db.WritePage(raw);
  // Corrupt first slot offset (header is 7 bytes); validate before copying data.
  uint16_t offset = PAGE_SIZE - 1;
  std::memcpy(raw.GetData() + 7, &offset, sizeof(offset));
  db.WritePage(raw);
  Reject([&] { db.ReadRecord({raw.GetPageID(), 0}); });
  Reject([&] { db.DeleteRecord({raw.GetPageID(), 0}); });
  Reject([&] { db.UpdateRecord({raw.GetPageID(), 0}, Bytes(20, 2)); });
  db.DeletePage(raw.GetPageID());
  auto id = db.InsertRecord(Bytes(3000, 3));
  db.SetRecordFreeSpace(id.page_id, PAGE_SIZE); // Deliberately stale overestimate.
  auto other = db.InsertRecord(Bytes(3000, 4));
  Require(other.page_id != id.page_id && db.ReadRecord(id) == Bytes(3000, 3),
          "Stale directory overwrote a record");
}
void TestBoundaries(const std::filesystem::path& path) {
  Database db(path, Database::Mode::Create, {}, 1);
  auto full = db.InsertRecord(Bytes(4085, 1));
  CheckDirectory(db, full.page_id);
  Reject([&] { db.InsertRecord(Bytes(4086, 2)); });
  db.DeleteRecord(full);
  auto reused = db.InsertRecord(Bytes(4085, 3));
  Require(reused.page_id == full.page_id && reused.slot == full.slot,
          "Maximum-size record did not reuse slot");
  auto small = db.InsertRecord(Bytes(1, 4));
  Require(small.page_id != full.page_id, "Full page accepted another record");
  Require(db.ReadRecord(reused) == Bytes(4085, 3), "Full page data changed");
  auto valid = db.ReadPage(small.page_id);
  auto corrupt = [&](size_t offset, uint16_t value) {
    auto page = valid;
    std::memcpy(page.GetData() + offset, &value, sizeof(value));
    db.WritePage(page);
    Reject([&] { db.ReadRecord(small); });
    db.WritePage(valid);
  };
  corrupt(1, UINT16_MAX); // Slot directory exceeds page.
  corrupt(3, 0);          // Live count disagrees with slots.
  corrupt(5, 0);          // Data region overlaps directory.
  corrupt(5, 4094);       // Gap before packed one-byte record.
  Require(db.ReadRecord(small) == Bytes(1, 4), "Validation changed healthy record");
  db.Close();
}

void TestFailure(const std::filesystem::path& path) {
  bool fail = false;
  size_t calls = 0;
  RecordID id;
  {
    Database db(path, Database::Mode::Create, [&](DiskManager::IOOperation op) {
      ++calls;
      if (fail && op == DiskManager::IOOperation::Write) throw std::runtime_error("Injected write");
    }, 1);
    id = db.InsertRecord(Bytes(3000, 1));
    db.Checkpoint();
    db.UpdateRecord(id, Bytes(3000, 2));
    fail = true;
    Reject([&] { db.InsertRecord(Bytes(3000, 3)); }); // Dirty eviction fails.
    auto stopped = calls;
    Reject([&] { db.ReadRecord(id); });
    Reject([&] { db.Close(); });
    Require(calls == stopped, "Failure caused extra I/O");
  }
  Database db(path, Database::Mode::Open, {}, 1);
  Require(db.ReadRecord(id) == Bytes(3000, 1), "Pre-write failure changed saved record");
}
} // namespace
int main() {
  try {
    Directory dir;
    TestMutations(dir.path / "mutations");
    TestManyPages(dir.path / "many");
    TestInvalidPages(dir.path / "invalid");
    TestFailure(dir.path / "failure");
    TestBoundaries(dir.path / "boundaries");
  } catch (const std::exception& error) {
    std::cerr << "Database record test failed: " << error.what() << '\n';
    return 1;
  }
}
