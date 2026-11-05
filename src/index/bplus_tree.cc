#include "bplus_tree.h"
#include "../db/database.h"

#include <algorithm>
#include <stdexcept>
#include <set>
#include <vector>

namespace {
void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
void WriteLeaf(Page& page, PageID parent, PageID previous, PageID next,
               const std::vector<LeafEntry>& entries, size_t begin, size_t end) {
  Require(end - begin <= BPlusLeafPage::MAX_ENTRIES, "Leaf overflow");
  page.ResetData();
  page.SetPageType(PageType::BPLUS_LEAF);
  BPlusLeafPage leaf(page);
  leaf.SetParentPageID(parent);
  leaf.SetPreviousLeafPageID(previous);
  leaf.SetNextLeafPageID(next);
  leaf.SetEntryCount(static_cast<uint16_t>(end - begin));
  for (size_t i = begin; i < end; ++i)
    leaf.SetEntry(static_cast<uint16_t>(i - begin), entries[i]);
}
void WriteInternal(Page& page, PageID parent, const std::vector<Key>& keys,
                   const std::vector<PageID>& children, size_t begin, size_t end) {
  Require(end - begin <= BPlusInternalPage::MAX_ENTRIES, "Internal overflow");
  page.ResetData();
  page.SetPageType(PageType::BPLUS_INTERNAL);
  BPlusInternalPage node(page);
  node.SetParentPageID(parent);
  node.SetFirstChildPageID(children[begin]);
  node.SetKeyCount(static_cast<uint16_t>(end - begin));
  for (size_t i = begin; i < end; ++i)
    node.SetEntry(static_cast<uint16_t>(i - begin), {keys[i], children[i + 1]});
}
} // namespace

Page BPlusTree::ReadNode(PageID id, PageID parent) {
  auto page = db_.ReadPage(id);
  if (page.GetPageType() == PageType::BPLUS_LEAF) {
    BPlusLeafPage leaf(page);
    Require(leaf.GetParentPageID() == parent, "Invalid leaf parent");
    auto count = leaf.GetEntryCount();
    Require(count > 0 && count <= BPlusLeafPage::MAX_ENTRIES, "Invalid leaf count");
    for (uint16_t i = 1; i < count; ++i)
      Require(leaf.GetEntryKey(i - 1) < leaf.GetEntryKey(i), "Unsorted leaf keys");
  } else {
    Require(page.GetPageType() == PageType::BPLUS_INTERNAL, "Not a B+ tree node");
    BPlusInternalPage node(page);
    Require(node.GetParentPageID() == parent, "Invalid internal parent");
    auto count = node.GetKeyCount();
    Require(count > 0 && count <= BPlusInternalPage::MAX_ENTRIES, "Invalid internal count");
    for (uint16_t i = 1; i < count; ++i)
      Require(node.GetEntryKey(i - 1) < node.GetEntryKey(i), "Unsorted separator keys");
  }
  return page;
}

std::optional<RecordID> BPlusTree::Lookup(Key key) {
  auto id = db_.GetRootPageID();
  PageID parent = INVALID_PAGE_ID;
  std::set<PageID> visited;
  while (id != INVALID_PAGE_ID) {
    Require(visited.insert(id).second, "Cyclic B+ tree path");
    auto page = ReadNode(id, parent);
    if (page.GetPageType() == PageType::BPLUS_LEAF) {
      BPlusLeafPage leaf(page);
      size_t low = 0, high = leaf.GetEntryCount();
      while (low < high) {
        auto middle = low + (high - low) / 2;
        if (leaf.GetEntryKey(static_cast<uint16_t>(middle)) < key) low = middle + 1;
        else high = middle;
      }
      if (low < leaf.GetEntryCount() && leaf.GetEntryKey(static_cast<uint16_t>(low)) == key)
        return leaf.GetEntryRecordID(static_cast<uint16_t>(low));
      return std::nullopt;
    }
    BPlusInternalPage node(page);
    size_t low = 0, high = node.GetKeyCount();
    // Separators are minima of the right subtree: equality descends right.
    while (low < high) {
      auto middle = low + (high - low) / 2;
      if (key >= node.GetEntryKey(static_cast<uint16_t>(middle))) low = middle + 1;
      else high = middle;
    }
    parent = id;
    id = low == 0 ? node.GetFirstChildPageID()
                  : node.GetEntryChildPageID(static_cast<uint16_t>(low - 1));
    Require(id != INVALID_PAGE_ID, "Missing internal child");
  }
  return std::nullopt;
}

void BPlusTree::SetParent(PageID id, PageID parent) {
  auto page = db_.ReadPage(id);
  if (page.GetPageType() == PageType::BPLUS_LEAF)
    BPlusLeafPage(page).SetParentPageID(parent);
  else {
    Require(page.GetPageType() == PageType::BPLUS_INTERNAL, "Invalid child type");
    BPlusInternalPage(page).SetParentPageID(parent);
  }
  db_.WritePage(page);
}

std::optional<BPlusTree::Split> BPlusTree::InsertNode(
    PageID id, PageID parent, Key key, RecordID record) {
  auto page = ReadNode(id, parent);
  if (page.GetPageType() == PageType::BPLUS_LEAF) {
    BPlusLeafPage leaf(page);
    std::vector<LeafEntry> entries;
    for (uint16_t i = 0; i < leaf.GetEntryCount(); ++i) entries.push_back(leaf.GetEntry(i));
    auto position = std::lower_bound(entries.begin(), entries.end(), key,
        [](const LeafEntry& entry, Key value) { return entry.key < value; });
    entries.insert(position, {key, record});
    auto previous = leaf.GetPreviousLeafPageID();
    auto next = leaf.GetNextLeafPageID();
    if (entries.size() <= BPlusLeafPage::MAX_ENTRIES) {
      WriteLeaf(page, parent, previous, next, entries, 0, entries.size());
      db_.WritePage(page);
      return std::nullopt;
    }
    auto right = db_.AllocatePage();
    const auto middle = entries.size() / 2;
    WriteLeaf(page, parent, previous, right.GetPageID(), entries, 0, middle);
    WriteLeaf(right, parent, id, next, entries, middle, entries.size());
    if (next != INVALID_PAGE_ID) {
      auto neighbor = db_.ReadPage(next);
      Require(neighbor.GetPageType() == PageType::BPLUS_LEAF &&
                  BPlusLeafPage(neighbor).GetPreviousLeafPageID() == id,
              "Invalid leaf sibling link");
      BPlusLeafPage(neighbor).SetPreviousLeafPageID(right.GetPageID());
      db_.WritePage(neighbor);
    }
    db_.WritePage(page);
    db_.WritePage(right);
    return Split{entries[middle].key, right.GetPageID()};
  }

  BPlusInternalPage node(page);
  std::vector<Key> keys;
  std::vector<PageID> children{node.GetFirstChildPageID()};
  for (uint16_t i = 0; i < node.GetKeyCount(); ++i) {
    keys.push_back(node.GetEntryKey(i));
    children.push_back(node.GetEntryChildPageID(i));
  }
  const size_t position = std::upper_bound(keys.begin(), keys.end(), key) - keys.begin();
  auto split = InsertNode(children[position], id, key, record);
  if (!split) return std::nullopt;
  keys.insert(keys.begin() + position, split->separator);
  children.insert(children.begin() + position + 1, split->right);
  if (keys.size() <= BPlusInternalPage::MAX_ENTRIES) {
    WriteInternal(page, parent, keys, children, 0, keys.size());
    db_.WritePage(page);
    return std::nullopt;
  }
  auto right = db_.AllocatePage();
  const auto middle = keys.size() / 2;
  // Promote the middle key; it is not retained in either internal node.
  WriteInternal(page, parent, keys, children, 0, middle);
  WriteInternal(right, parent, keys, children, middle + 1, keys.size());
  for (size_t i = middle + 1; i < children.size(); ++i)
    SetParent(children[i], right.GetPageID());
  db_.WritePage(page);
  db_.WritePage(right);
  return Split{keys[middle], right.GetPageID()};
}

bool BPlusTree::Insert(Key key, RecordID record) {
  if (Lookup(key)) return false; // Duplicates do not mutate pages or records.
  db_.ReadRecord(record);        // Reject invalid record references before mutation.
  const auto root = db_.GetRootPageID();
  try {
    if (root == INVALID_PAGE_ID) {
      auto page = db_.AllocatePage();
      WriteLeaf(page, INVALID_PAGE_ID, INVALID_PAGE_ID, INVALID_PAGE_ID,
                {{key, record}}, 0, 1);
      db_.WritePage(page);
      db_.SetRootPageID(page.GetPageID());
    } else if (auto split = InsertNode(root, INVALID_PAGE_ID, key, record)) {
      auto page = db_.AllocatePage();
      WriteInternal(page, INVALID_PAGE_ID, {split->separator}, {root, split->right}, 0, 1);
      SetParent(root, page.GetPageID());
      SetParent(split->right, page.GetPageID());
      db_.WritePage(page);
      db_.SetRootPageID(page.GetPageID());
    }
    return true;
  } catch (...) {
    // Splits can have modified multiple pages. Do not save a partial tree.
    db_.failed_ = true;
    throw;
  }
}
