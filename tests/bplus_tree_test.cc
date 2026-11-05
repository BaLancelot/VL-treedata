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
    TestDeep(directory.path / "deep");
    TestCorruption(directory.path / "corrupt");
    TestSplitFailure(directory.path / "failure-first", 1);
    TestSplitFailure(directory.path / "failure-leaf", 3);
    TestSplitFailure(directory.path / "failure-root", 5);
  } catch (const std::exception& error) {
    std::cerr << "B+ tree test failed: " << error.what() << '\n';
    return 1;
  }
}
