#include "db/database.h"
#include "index/bplus_tree.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace {
void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
template<class F> void Reject(F operation) {
  bool rejected = false;
  try { operation(); } catch (const std::exception&) { rejected = true; }
  Require(rejected, "Expected rejection");
}
bool Same(RecordID a, RecordID b) { return a.page_id == b.page_id && a.slot == b.slot; }
struct Directory {
  std::filesystem::path path;
  Directory() {
    auto text = (std::filesystem::temp_directory_path() / "vl-tree-XXXXXX").string();
    std::vector<char> name(text.begin(), text.end());
    name.push_back('\0');
    Require(mkdtemp(name.data()) != nullptr, "Cannot create fixture");
    path = name.data();
  }
  ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
struct Range { Key minimum, maximum; size_t count, depth; };
Range Inspect(Database& db, PageID id, PageID parent, std::set<PageID>& seen,
              std::vector<PageID>& leaves) {
  Require(seen.insert(id).second, "Cycle or shared child");
  auto page = db.ReadPage(id);
  if (page.GetPageType() == PageType::BPLUS_LEAF) {
    BPlusLeafPage leaf(page);
    auto count = leaf.GetEntryCount();
    Require(count > 0 && count <= BPlusLeafPage::MAX_ENTRIES, "Leaf capacity violated");
    Require(parent == INVALID_PAGE_ID || count >= (BPlusLeafPage::MAX_ENTRIES + 1) / 2,
            "Underfilled leaf");
    Require(leaf.GetParentPageID() == parent, "Wrong leaf parent");
    for (uint16_t i = 1; i < count; ++i)
      Require(leaf.GetEntryKey(i - 1) < leaf.GetEntryKey(i), "Unsorted leaf");
    leaves.push_back(id);
    return {leaf.GetEntryKey(0), leaf.GetEntryKey(count - 1), count, 1};
  }
  Require(page.GetPageType() == PageType::BPLUS_INTERNAL, "Wrong node type");
  BPlusInternalPage node(page);
  auto count = node.GetKeyCount();
  Require(count > 0 && count <= BPlusInternalPage::MAX_ENTRIES, "Internal capacity violated");
  Require(parent == INVALID_PAGE_ID || count >= BPlusInternalPage::MAX_ENTRIES / 2,
          "Underfilled internal node");
  Require(node.GetParentPageID() == parent, "Wrong internal parent");
  auto result = Inspect(db, node.GetFirstChildPageID(), id, seen, leaves);
  const auto child_depth = result.depth;
  for (uint16_t i = 0; i < count; ++i) {
    auto right = Inspect(db, node.GetEntryChildPageID(i), id, seen, leaves);
    Require(right.minimum == node.GetEntryKey(i) && result.maximum < right.minimum,
            "Separator does not partition children");
    Require(right.depth == child_depth, "Leaves have unequal depth");
    result.maximum = right.maximum;
    result.count += right.count;
  }
  ++result.depth;
  return result;
}
size_t CheckTree(Database& db, size_t count) {
  if (count == 0) {
    Require(db.GetRootPageID() == INVALID_PAGE_ID, "Empty tree retained root");
    return 0;
  }
  std::set<PageID> seen;
  std::vector<PageID> leaves;
  auto range = Inspect(db, db.GetRootPageID(), INVALID_PAGE_ID, seen, leaves);
  Require(range.count == count, "Tree entry count mismatch");
  for (size_t i = 0; i < leaves.size(); ++i) {
    auto page = db.ReadPage(leaves[i]);
    BPlusLeafPage leaf(page);
    Require(leaf.GetPreviousLeafPageID() == (i ? leaves[i - 1] : INVALID_PAGE_ID),
            "Broken previous leaf link");
    Require(leaf.GetNextLeafPageID() == (i + 1 < leaves.size() ? leaves[i + 1] : INVALID_PAGE_ID),
            "Broken next leaf link");
  }
  return range.depth;
}
void TestSmall(const std::filesystem::path& path) {
  RecordID first, second;
  {
    Database db(path, Database::Mode::Create, {}, 1);
    BPlusTree tree(db);
    Require(!tree.Lookup(0), "Empty lookup found a key");
    Reject([&] { tree.Insert(5, {0, 0}); });
    Require(db.GetRootPageID() == INVALID_PAGE_ID, "Invalid reference created root");
    first = db.InsertRecord({std::byte{1}});
    second = db.InsertRecord({std::byte{2}});
    Require(tree.Insert(UINT64_MAX, first), "Maximum key rejected");
    Require(tree.Insert(0, second), "Zero key rejected");
    for (Key key = 1500; key > 0; --key) Require(tree.Insert(key * 2, first), "Insert failed");
    Require(!tree.Insert(0, first), "Duplicate accepted");
    Require(Same(*tree.Lookup(0), second), "Duplicate replaced original");
    Require(!tree.Lookup(1) && !tree.Lookup(3001), "Missing key found");
    Require(Same(*tree.Lookup(UINT64_MAX), first), "Maximum key lost");
    CheckTree(db, 1502);
    db.Close();
    Reject([&] { tree.Lookup(0); });
  }
  Database db(path, Database::Mode::Open, {}, 1);
  BPlusTree tree(db);
  Require(Same(*tree.Lookup(0), second), "Root or mapping not restored");
  Require(db.ReadRecord(*tree.Lookup(0)) == std::vector<std::byte>{std::byte{2}},
          "Lookup did not resolve persisted record");
  Require(tree.Insert(1, first), "Insert after reopening failed");
  CheckTree(db, 1503);
}
void TestDeep(const std::filesystem::path& path) {
  // More keys than a two-level tree can hold, even with completely full leaves.
  constexpr size_t count = BPlusLeafPage::MAX_ENTRIES * (BPlusInternalPage::MAX_ENTRIES + 1) + 1;
  std::vector<Key> keys(count);
  std::iota(keys.begin(), keys.end(), Key{0});
  std::mt19937 random(12345);
  std::shuffle(keys.begin(), keys.end(), random);
  std::vector<RecordID> records;
  {
    Database db(path, Database::Mode::Create, {}, 3);
    BPlusTree tree(db);
    for (int i = 0; i < 16; ++i) records.push_back(db.InsertRecord({static_cast<std::byte>(i)}));
    for (auto key : keys) Require(tree.Insert(key * 2, records[key % records.size()]), "Shuffled insert failed");
    Require(CheckTree(db, count) >= 3, "Internal/root split not exercised");
    const auto scan = tree.Scan(0, count * 2, count);
    Require(scan.size() == count, "Deep scan missed entries");
    for (size_t i = 0; i < count; ++i)
      Require(scan[i].key == i * 2 && Same(scan[i].record, records[i % records.size()]),
              "Deep scan lost ordering or mapping across internal parents");
    for (auto key : keys) {
      auto found = tree.Lookup(key * 2);
      Require(found && Same(*found, records[key % records.size()]), "Shuffled mapping lost");
    }
    db.Close();
  }
  {
    Database db(path, Database::Mode::Open, {}, 1);
    BPlusTree tree(db);
    Require(CheckTree(db, count) >= 3, "Deep tree not restored");
    for (size_t i = 0; i < count; i += 97) {
      auto found = tree.Lookup(i * 2);
      Require(found && Same(*found, records[i % records.size()]), "Reopened mapping lost");
      Require(!tree.Lookup(i * 2 + 1), "Absent key found");
    }
    for (Key i = 0; i < 1000; ++i) Require(tree.Insert(i * 2 + 1, records[0]), "Reopened insert failed");
    CheckTree(db, count + 1000);
    db.Close();
  }
  Database db(path, Database::Mode::Open, {}, 1);
  BPlusTree tree(db);
  for (Key i = 0; i < 1000; ++i)
    Require(tree.Lookup(i * 2 + 1).has_value(), "Post-reopen insert not persisted");
}
void TestLeafDeletion(const std::filesystem::path& path, bool descending, size_t count) {
  RecordID record;
  PageID old_root;
  {
    Database db(path, Database::Mode::Create, {}, 1);
    BPlusTree tree(db);
    Require(!tree.Delete(0), "Empty deletion succeeded");
    record = db.InsertRecord({std::byte{42}});
    for (size_t i = 0; i < count; ++i)
      tree.Insert(descending ? count - 1 - i : i, record);
    old_root = db.GetRootPageID();
    const Key victim = descending ? count - 1 : 0;
    Require(tree.Delete(victim), "Existing key not deleted");
    Require(!tree.Delete(victim), "Repeated delete succeeded");
    Require(!tree.Lookup(victim), "Deleted key still found");
    const auto depth = CheckTree(db, count - 1);
    if (count == 292) {
      Require(depth == 1 && db.GetRootPageID() != old_root, "Merge did not collapse root");
      Reject([&] { db.ReadPage(old_root); });
    } else {
      Require(depth == 2 && db.GetRootPageID() == old_root, "Borrow unexpectedly merged");
    }
    Require(db.ReadRecord(record) == std::vector<std::byte>{std::byte{42}},
            "Index deletion destroyed shared record");
    db.Close();
  }
  PageID last_root;
  {
    Database db(path, Database::Mode::Open, {}, 1);
    BPlusTree tree(db);
    CheckTree(db, count - 1);
    size_t remaining = count - 1;
    for (size_t i = 0; i < count; ++i) {
      const Key key = descending ? count - 1 - i : i;
      last_root = db.GetRootPageID();
      if (tree.Delete(key)) --remaining;
      CheckTree(db, remaining);
    }
    Require(!tree.Lookup(0), "Empty tree lookup found key");
    // Last root ID should become available through the shared allocator.
    auto reused = db.AllocatePage();
    Require(reused.GetPageID() == last_root, "Deleted root ID was not reused");
    db.DeletePage(reused.GetPageID());
    db.Close();
  }
  Database db(path, Database::Mode::Open, {}, 1);
  BPlusTree tree(db);
  CheckTree(db, 0);
  Require(tree.Insert(UINT64_MAX, record), "Insertion after empty reopen failed");
  Require(tree.Delete(UINT64_MAX), "Maximum key deletion failed");
  CheckTree(db, 0);
}

void TestDeepDeletion(const std::filesystem::path& path) {
  // Reuse the persisted three-level fixture from TestDeep.
  std::set<Key> remaining;
  constexpr size_t count = BPlusLeafPage::MAX_ENTRIES * (BPlusInternalPage::MAX_ENTRIES + 1) + 1;
  for (Key i = 0; i < count; ++i) remaining.insert(i * 2);
  for (Key i = 0; i < 1000; ++i) remaining.insert(i * 2 + 1);
  std::vector<Key> order;
  auto working = remaining;
  for (size_t i = 0; i < count / 3; ++i) {
    order.push_back(*working.begin());
    working.erase(working.begin());
  }
  for (size_t i = 0; i < count / 3; ++i) {
    auto last = std::prev(working.end());
    order.push_back(*last);
    working.erase(last);
  }
  std::vector<Key> shuffled(working.begin(), working.end());
  std::mt19937 random(789);
  std::shuffle(shuffled.begin(), shuffled.end(), random);
  order.insert(order.end(), shuffled.begin(), shuffled.end());
  // Reopen halfway through deletion to exercise persisted rebalancing state.
  for (int phase = 0; phase < 2; ++phase) {
    Database db(path, Database::Mode::Open, {}, 1);
    BPlusTree tree(db);
    CheckTree(db, remaining.size());
    const size_t begin = phase == 0 ? 0 : order.size() / 2;
    const size_t end = phase == 0 ? order.size() / 2 : order.size();
    for (size_t i = begin; i < end; ++i) {
      Require(tree.Delete(order[i]), "Deep deletion failed");
      remaining.erase(order[i]);
      Require(!tree.Lookup(order[i]), "Deleted deep key found");
      if (i % 251 == 0 || i + 1 == end) {
        CheckTree(db, remaining.size());
        if (!remaining.empty()) {
          Require(tree.Lookup(*remaining.begin()).has_value(), "Minimum remaining key lost");
          Require(tree.Lookup(*remaining.rbegin()).has_value(), "Maximum remaining key lost");
        }
      }
    }
    // Compare every remaining key against the reference set at the phase boundary.
    for (auto key : remaining) Require(tree.Lookup(key).has_value(), "Remaining mapping lost");
    db.Close();
  }
  Database db(path, Database::Mode::Open, {}, 1);
  CheckTree(db, 0);
}

void TestMixedMutations(const std::filesystem::path& path) {
  std::set<Key> expected;
  RecordID record;
  std::mt19937 random(2468);
  for (int phase = 0; phase < 2; ++phase) {
    Database db(path, phase == 0 ? Database::Mode::Create : Database::Mode::Open, {}, 1);
    BPlusTree tree(db);
    if (phase == 0) record = db.InsertRecord({std::byte{7}});
    for (size_t i = 0; i < 6000; ++i) {
      const Key key = random() % 2000;
      if (random() % 2) {
        const bool inserted = expected.insert(key).second;
        Require(tree.Insert(key, record) == inserted, "Mixed insert disagreed with reference");
      } else {
        const bool removed = expected.erase(key) != 0;
        Require(tree.Delete(key) == removed, "Mixed delete disagreed with reference");
      }
      if (i % 200 == 0) CheckTree(db, expected.size());
    }
    CheckTree(db, expected.size());
    for (Key key = 0; key < 2000; ++key) {
      auto found = tree.Lookup(key);
      Require(found.has_value() == (expected.count(key) != 0), "Mixed lookup disagreed with reference");
      if (found) Require(Same(*found, record), "Mixed mutation changed record mapping");
    }
    db.Close();
  }
}

void TestDeleteFailure(const std::filesystem::path& path, int fail_on) {
  int remaining = 0;
  size_t calls = 0;
  Database db(path, Database::Mode::Create, [&](DiskManager::IOOperation op) {
    ++calls;
    if (op == DiskManager::IOOperation::Write && remaining > 0 && --remaining == 0)
      throw std::runtime_error("Injected deletion write");
  }, 1);
  BPlusTree tree(db);
  auto record = db.InsertRecord({std::byte{1}});
  for (Key key = 0; key < 292; ++key) tree.Insert(key, record);
  db.Checkpoint();
  remaining = fail_on;
  Reject([&] { tree.Delete(0); });
  const auto stopped = calls;
  Reject([&] { tree.Lookup(1); });
  Reject([&] { db.Close(); });
  db.Close();
  Require(calls == stopped, "Deletion failure retried writes");
}

void TestScan(const std::filesystem::path& path) {
  std::set<Key> expected;
  RecordID even, odd;
  auto check = [&](BPlusTree& tree, Key lower, Key upper, size_t limit) {
    auto entries = tree.Scan(lower, upper, limit);
    size_t position = 0;
    for (auto it = expected.lower_bound(lower);
         it != expected.end() && *it < upper && position < limit; ++it, ++position) {
      Require(position < entries.size() && entries[position].key == *it,
              "Scan keys differ from reference");
      Require(Same(entries[position].record, (*it / 2) % 2 ? odd : even),
              "Scan returned wrong record");
    }
    Require(entries.size() == position, "Scan returned extra entries");
  };
  {
    Database db(path, Database::Mode::Create, {}, 1);
    BPlusTree tree(db);
    Require(tree.Scan(0, 10, 10).empty(), "Empty tree scan returned data");
    even = db.InsertRecord({std::byte{1}});
    odd = db.InsertRecord({std::byte{2}});
    for (Key i = 0; i < 1500; ++i) {
      tree.Insert(i * 2, i % 2 ? odd : even);
      expected.insert(i * 2);
    }
    tree.Insert(UINT64_MAX, odd);
    expected.insert(UINT64_MAX);
    check(tree, 0, UINT64_MAX, SIZE_MAX);
    check(tree, 111, 1791, 400); // Missing boundaries, several leaves, limited.
    check(tree, 292, 584, SIZE_MAX); // Exact boundaries.
    check(tree, 0, 100, 1);
    check(tree, 1, 2, 20);
    check(tree, 3001, UINT64_MAX, 20);
    check(tree, UINT64_MAX - 1, UINT64_MAX, 20);
    Require(tree.Scan(1, 1, 20).empty() && tree.Scan(20, 1, 20).empty() &&
                tree.Scan(0, UINT64_MAX, 0).empty(), "Empty request returned data");
    auto detached = tree.Scan(0, 1, 1);
    detached[0].key = 99;
    Require(tree.Scan(0, 1, 1)[0].key == 0, "Scan exposed mutable tree storage");
    // Force merges, then reinsert into the merged tree.
    for (Key i = 0; i < 1100; ++i) {
      tree.Delete(i * 2);
      expected.erase(i * 2);
    }
    for (Key i = 0; i < 500; ++i) {
      tree.Insert(i * 2, i % 2 ? odd : even);
      expected.insert(i * 2);
    }
    check(tree, 0, UINT64_MAX, SIZE_MAX);
    db.Close();
    Reject([&] { tree.Scan(0, 1, 1); });
    Reject([&] { tree.Scan(0, 0, 0); });
  }
  size_t reads = 0;
  Database db(path, Database::Mode::Open, [&](DiskManager::IOOperation op) {
    if (op == DiskManager::IOOperation::Read) ++reads;
  }, 1);
  BPlusTree tree(db);
  reads = 0;
  check(tree, 0, UINT64_MAX, 1);
  Require(reads == 2, "Limited scan read past starting leaf");
  reads = 0;
  check(tree, 0, UINT64_MAX, SIZE_MAX);
  Require(reads < 15, "Scan repeated root lookups rather than following leaves");
  check(tree, 991, 2401, SIZE_MAX);

  auto page = db.ReadPage(db.GetRootPageID());
  const auto first_id = BPlusInternalPage(page).GetFirstChildPageID();
  auto first = db.ReadPage(first_id);
  const auto next_id = BPlusLeafPage(first).GetNextLeafPageID();
  auto next = db.ReadPage(next_id);
  auto bad = first;
  BPlusLeafPage(bad).SetNextLeafPageID(first_id);
  db.WritePage(bad);
  check(tree, 0, 1, 1); // Limit reached before the broken link: do not follow it.
  Reject([&] { tree.Scan(0, UINT64_MAX, SIZE_MAX); });
  db.WritePage(first);
  bad = next;
  BPlusLeafPage(bad).SetPreviousLeafPageID(INVALID_PAGE_ID);
  db.WritePage(bad);
  Reject([&] { tree.Scan(0, UINT64_MAX, SIZE_MAX); });
  db.WritePage(next);
  bad = next;
  BPlusLeafPage(bad).SetEntryCount(UINT16_MAX);
  db.WritePage(bad);
  Reject([&] { tree.Scan(0, UINT64_MAX, SIZE_MAX); });
  db.WritePage(next);
  bad = next;
  BPlusLeafPage(bad).SetEntryKey(0, 0); // Sorted locally but overlaps previous leaf.
  db.WritePage(bad);
  Reject([&] { tree.Scan(0, UINT64_MAX, SIZE_MAX); });
  db.WritePage(next);
  check(tree, 0, UINT64_MAX, SIZE_MAX);
}

void TestScanFailure(const std::filesystem::path& path) {
  {
    Database db(path, Database::Mode::Create);
    BPlusTree tree(db);
    auto record = db.InsertRecord({std::byte{1}});
    for (Key i = 0; i < 400; ++i) tree.Insert(i, record);
    db.Close();
  }
  int remaining = 0;
  size_t calls = 0;
  Database db(path, Database::Mode::Open, [&](DiskManager::IOOperation op) {
    ++calls;
    if (op == DiskManager::IOOperation::Read && remaining > 0 && --remaining == 0)
      throw std::runtime_error("Injected scan read");
  }, 1);
  BPlusTree tree(db);
  remaining = 3; // Root, starting leaf, then fail reading its sibling.
  Reject([&] { tree.Scan(0, 400, 400); });
  const auto stopped = calls;
  Reject([&] { tree.Scan(0, 0, 0); });
  Reject([&] { db.Close(); });
  Require(calls == stopped, "Failed scan retried I/O");
}

void TestCorruption(const std::filesystem::path& path) {
  Database db(path, Database::Mode::Create, {}, 1);
  auto record = db.InsertRecord({std::byte{1}});
  BPlusTree tree(db);
  tree.Insert(1, record);
  auto root = db.ReadPage(db.GetRootPageID());
  auto bad = root;
  BPlusLeafPage(bad).SetEntryCount(UINT16_MAX);
  db.WritePage(bad);
  Reject([&] { tree.Lookup(1); });
  db.WritePage(root);
  auto internal = db.AllocatePage();
  internal.SetPageType(PageType::BPLUS_INTERNAL);
  BPlusInternalPage node(internal);
  node.SetParentPageID(INVALID_PAGE_ID);
  node.SetFirstChildPageID(internal.GetPageID());
  node.SetKeyCount(1);
  node.SetEntry(0, {10, internal.GetPageID()});
  db.WritePage(internal);
  db.SetRootPageID(internal.GetPageID());
  Reject([&] { tree.Lookup(0); });
  db.SetRootPageID(root.GetPageID());
  Require(tree.Lookup(1).has_value(), "Validation rejection disabled healthy database");
}
void TestSplitFailure(const std::filesystem::path& path, int fail_on) {
  int remaining = 0;
  size_t calls = 0;
  RecordID record;
  {
    Database db(path, Database::Mode::Create, [&](DiskManager::IOOperation op) {
      ++calls;
      if (op == DiskManager::IOOperation::Write && remaining > 0 && --remaining == 0)
        throw std::runtime_error("Injected write");
    }, 1);
    BPlusTree tree(db);
    record = db.InsertRecord({std::byte{1}});
    for (size_t i = 0; i < BPlusLeafPage::MAX_ENTRIES; ++i) tree.Insert(i, record);
    db.Checkpoint();
    remaining = fail_on;
    Reject([&] { tree.Insert(BPlusLeafPage::MAX_ENTRIES, record); });
    auto stopped = calls;
    Reject([&] { tree.Lookup(0); });
    Reject([&] { db.Close(); });
    Require(calls == stopped, "Failed split retried I/O");
  }
  if (fail_on != 1) return; // Partial-write cases make no recovery promise.
  Database db(path, Database::Mode::Open, {}, 1);
  BPlusTree tree(db);
  Require(!tree.Lookup(BPlusLeafPage::MAX_ENTRIES), "Failed pre-write insert persisted");
  CheckTree(db, BPlusLeafPage::MAX_ENTRIES);
}
} // namespace
int main() {
  try {
    Directory directory;
    TestSmall(directory.path / "small");
    TestScan(directory.path / "scan");
    TestScanFailure(directory.path / "scan-failure");
    TestDeep(directory.path / "deep");
    TestDeepDeletion(directory.path / "deep");
    TestMixedMutations(directory.path / "mixed");
    TestLeafDeletion(directory.path / "borrow-right", false, 400);
    TestLeafDeletion(directory.path / "borrow-left", true, 400);
    TestLeafDeletion(directory.path / "merge-right", false, 292);
    TestLeafDeletion(directory.path / "merge-left", true, 292);
    TestDeleteFailure(directory.path / "delete-failure-first", 1);
    TestDeleteFailure(directory.path / "delete-failure-later", 2);
    TestCorruption(directory.path / "corrupt");
    TestSplitFailure(directory.path / "failure-first", 1);
    TestSplitFailure(directory.path / "failure-leaf", 3);
    TestSplitFailure(directory.path / "failure-root", 5);
  } catch (const std::exception& error) {
    std::cerr << "B+ tree test failed: " << error.what() << '\n';
    return 1;
  }
}
