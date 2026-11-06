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
void ValidateLeaf(Page& page) {
  Require(page.GetPageType() == PageType::BPLUS_LEAF, "Not a leaf page");
  BPlusLeafPage leaf(page);
  const auto count = leaf.GetEntryCount();
  Require(count > 0 && count <= BPlusLeafPage::MAX_ENTRIES, "Invalid leaf count");
  for (uint16_t i = 1; i < count; ++i)
    Require(leaf.GetEntryKey(i - 1) < leaf.GetEntryKey(i), "Unsorted leaf keys");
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
    ValidateLeaf(page);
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

std::optional<Page> BPlusTree::FindLeaf(Key key) {
  auto id = db_.GetRootPageID();
  PageID parent = INVALID_PAGE_ID;
  std::set<PageID> visited;
  while (id != INVALID_PAGE_ID) {
    Require(visited.insert(id).second, "Cyclic B+ tree path");
    auto page = ReadNode(id, parent);
    if (page.GetPageType() == PageType::BPLUS_LEAF) return page;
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

namespace {
size_t LeafLowerBound(BPlusLeafPage& leaf, Key key) {
  size_t low = 0, high = leaf.GetEntryCount();
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (leaf.GetEntryKey(static_cast<uint16_t>(middle)) < key) low = middle + 1;
    else high = middle;
  }
  return low;
}
} // namespace

std::optional<RecordID> BPlusTree::Lookup(Key key) {
  auto page = FindLeaf(key);
  if (!page) return std::nullopt;
  BPlusLeafPage leaf(*page);
  const auto position = LeafLowerBound(leaf, key);
  if (position < leaf.GetEntryCount() && leaf.GetEntryKey(static_cast<uint16_t>(position)) == key)
    return leaf.GetEntryRecordID(static_cast<uint16_t>(position));
  return std::nullopt;
}

std::vector<LeafEntry> BPlusTree::Scan(Key lower, Key upper, size_t limit) {
  db_.RequireOpen(); // Even an empty request must reject closed/failed databases.
  std::vector<LeafEntry> results;
  if (lower >= upper || limit == 0) return results;
  auto page = FindLeaf(lower);
  if (!page) return results;
  std::set<PageID> visited{page->GetPageID()};
  BPlusLeafPage first(*page);
  size_t position = LeafLowerBound(first, lower);
  while (true) {
    BPlusLeafPage leaf(*page);
    for (; position < leaf.GetEntryCount(); ++position) {
      auto entry = leaf.GetEntry(static_cast<uint16_t>(position));
      if (entry.key >= upper) return results;
      results.push_back(entry);
      if (results.size() == limit) return results;
    }
    const auto next = leaf.GetNextLeafPageID();
    if (next == INVALID_PAGE_ID) return results;
    Require(visited.insert(next).second, "Cyclic leaf chain");
    const auto previous = page->GetPageID();
    const auto last_key = leaf.GetEntryKey(leaf.GetEntryCount() - 1);
    auto neighbor = db_.ReadPage(next);
    ValidateLeaf(neighbor); // A sibling may have a different parent.
    BPlusLeafPage next_leaf(neighbor);
    Require(next_leaf.GetPreviousLeafPageID() == previous, "Broken previous leaf link");
    Require(last_key < next_leaf.GetEntryKey(0), "Leaf chain is not ordered");
    page = neighbor;
    position = 0;
  }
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

namespace {
std::vector<LeafEntry> LeafEntries(Page& page) {
  BPlusLeafPage leaf(page);
  std::vector<LeafEntry> entries;
  for (uint16_t i = 0; i < leaf.GetEntryCount(); ++i) entries.push_back(leaf.GetEntry(i));
  return entries;
}
void InternalEntries(Page& page, std::vector<Key>& keys, std::vector<PageID>& children) {
  BPlusInternalPage node(page);
  children.push_back(node.GetFirstChildPageID());
  for (uint16_t i = 0; i < node.GetKeyCount(); ++i) {
    keys.push_back(node.GetEntryKey(i));
    children.push_back(node.GetEntryChildPageID(i));
  }
}
size_t EntryCount(Page& page) {
  return page.GetPageType() == PageType::BPLUS_LEAF
      ? BPlusLeafPage(page).GetEntryCount() : BPlusInternalPage(page).GetKeyCount();
}
} // namespace

void BPlusTree::Rebalance(std::vector<Key>& keys, std::vector<PageID>& children,
                         size_t position, PageID parent) {
  auto child = ReadNode(children[position], parent);
  const bool leaf = child.GetPageType() == PageType::BPLUS_LEAF;
  const size_t minimum = leaf ? (BPlusLeafPage::MAX_ENTRIES + 1) / 2
                              : BPlusInternalPage::MAX_ENTRIES / 2;
  if (EntryCount(child) >= minimum) return;

  // Prefer a sibling with spare entries; otherwise merge with an adjacent one.
  size_t left_position = position ? position - 1 : position;
  bool redistribute = false;
  if (position > 0) {
    auto left = ReadNode(children[position - 1], parent);
    Require(left.GetPageType() == child.GetPageType(), "Sibling type mismatch");
    redistribute = EntryCount(left) > minimum;
  }
  if (!redistribute && position + 1 < children.size()) {
    auto right = ReadNode(children[position + 1], parent);
    Require(right.GetPageType() == child.GetPageType(), "Sibling type mismatch");
    if (EntryCount(right) > minimum) {
      left_position = position;
      redistribute = true;
    }
  }
  Require(left_position + 1 < children.size(), "Missing sibling during deletion");
  auto left = ReadNode(children[left_position], parent);
  auto right = ReadNode(children[left_position + 1], parent);
  Require(left.GetPageType() == right.GetPageType(), "Sibling type mismatch");
  if (leaf) {
    BPlusLeafPage l(left), r(right);
    Require(l.GetNextLeafPageID() == right.GetPageID() &&
                r.GetPreviousLeafPageID() == left.GetPageID(), "Invalid sibling links");
    const auto previous = l.GetPreviousLeafPageID(), next = r.GetNextLeafPageID();
    auto entries = LeafEntries(left);
    auto right_entries = LeafEntries(right);
    entries.insert(entries.end(), right_entries.begin(), right_entries.end());
    if (redistribute) {
      const size_t middle = entries.size() / 2;
      WriteLeaf(left, parent, previous, right.GetPageID(), entries, 0, middle);
      WriteLeaf(right, parent, left.GetPageID(), next, entries, middle, entries.size());
      keys[left_position] = entries[middle].key;
    } else {
      WriteLeaf(left, parent, previous, next, entries, 0, entries.size());
      if (next != INVALID_PAGE_ID) {
        auto neighbor = db_.ReadPage(next);
        Require(neighbor.GetPageType() == PageType::BPLUS_LEAF &&
                    BPlusLeafPage(neighbor).GetPreviousLeafPageID() == right.GetPageID(),
                "Invalid next leaf link");
        BPlusLeafPage(neighbor).SetPreviousLeafPageID(left.GetPageID());
        db_.WritePage(neighbor);
      }
    }
  } else {
    std::vector<Key> combined_keys;
    std::vector<PageID> combined_children;
    InternalEntries(left, combined_keys, combined_children);
    combined_keys.push_back(keys[left_position]);
    InternalEntries(right, combined_keys, combined_children);
    if (redistribute) {
      const size_t middle = combined_keys.size() / 2;
      WriteInternal(left, parent, combined_keys, combined_children, 0, middle);
      WriteInternal(right, parent, combined_keys, combined_children, middle + 1, combined_keys.size());
      keys[left_position] = combined_keys[middle];
      for (size_t i = 0; i < combined_children.size(); ++i)
        SetParent(combined_children[i], i <= middle ? left.GetPageID() : right.GetPageID());
    } else {
      WriteInternal(left, parent, combined_keys, combined_children, 0, combined_keys.size());
      for (auto id : combined_children) SetParent(id, left.GetPageID());
    }
  }
  db_.WritePage(left);
  if (redistribute) db_.WritePage(right);
  else {
    db_.DeletePage(right.GetPageID());
    keys.erase(keys.begin() + left_position);
    children.erase(children.begin() + left_position + 1);
  }
}

std::optional<Key> BPlusTree::DeleteNode(PageID id, PageID parent, Key key) {
  auto page = ReadNode(id, parent);
  if (page.GetPageType() == PageType::BPLUS_LEAF) {
    BPlusLeafPage leaf(page);
    const auto previous = leaf.GetPreviousLeafPageID(), next = leaf.GetNextLeafPageID();
    auto entries = LeafEntries(page);
    auto found = std::lower_bound(entries.begin(), entries.end(), key,
        [](const LeafEntry& entry, Key value) { return entry.key < value; });
    Require(found != entries.end() && found->key == key, "Key disappeared during deletion");
    const bool changed_minimum = found == entries.begin();
    entries.erase(found);
    WriteLeaf(page, parent, previous, next, entries, 0, entries.size());
    db_.WritePage(page);
    if (changed_minimum && !entries.empty()) return entries.front().key;
    return std::nullopt;
  }
  std::vector<Key> keys;
  std::vector<PageID> children;
  InternalEntries(page, keys, children);
  const size_t position = std::upper_bound(keys.begin(), keys.end(), key) - keys.begin();
  auto minimum = DeleteNode(children[position], id, key);
  if (minimum && position > 0) keys[position - 1] = *minimum;
  Rebalance(keys, children, position, id);
  WriteInternal(page, parent, keys, children, 0, keys.size());
  db_.WritePage(page);
  // Only a change in the first child's minimum propagates to our parent.
  return position == 0 ? minimum : std::nullopt;
}

bool BPlusTree::Delete(Key key) {
  if (!Lookup(key)) return false;
  const auto root = db_.GetRootPageID();
  try {
    DeleteNode(root, INVALID_PAGE_ID, key);
    auto page = db_.ReadPage(root);
    if (EntryCount(page) == 0) {
      PageID replacement = INVALID_PAGE_ID;
      if (page.GetPageType() == PageType::BPLUS_INTERNAL) {
        replacement = BPlusInternalPage(page).GetFirstChildPageID();
        SetParent(replacement, INVALID_PAGE_ID);
      }
      db_.SetRootPageID(replacement); // Clear the root reference before freeing it.
      db_.DeletePage(root);
    }
    return true;
  } catch (...) {
    db_.failed_ = true; // Multi-page edits cannot be rolled back safely.
    throw;
  }
}
