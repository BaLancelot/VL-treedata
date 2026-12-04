#ifndef BPLUS_TREE_H_
#define BPLUS_TREE_H_

#include "bplus_internal_page.h"
#include "bplus_leaf_page.h"

#include <optional>
#include <vector>

class Database;

// One unique-key index per Database, using its persisted root ID.
// Database must outlive this non-owning facade. Commit with Database::Checkpoint;
// unfinished checkpoint intervals are undone on reopening.
class BPlusTree {
 public:
  explicit BPlusTree(Database& database) : db_(database) {}
  std::optional<RecordID> Lookup(Key key);
  // Sorted detached entries in [lower, upper), at most limit results.
  // Empty/reversed intervals and limit == 0 return an empty vector.
  std::vector<LeafEntry> Scan(Key lower, Key upper, size_t limit);
  // Returns false for a duplicate without replacing the original mapping.
  // New mappings must reference a live record. Caller owns record lifetime.
  bool Insert(Key key, RecordID record);
  // Removes only the index entry; the referenced record remains alive.
  bool Delete(Key key);

 private:
  struct Split { Key separator; PageID right; };
  std::optional<Page> FindLeaf(Key key);
  Page ReadNode(PageID id, PageID parent);
  std::optional<Split> InsertNode(PageID id, PageID parent, Key key, RecordID record);
  std::optional<Key> DeleteNode(PageID id, PageID parent, Key key);
  void Rebalance(std::vector<Key>& keys, std::vector<PageID>& children,
                 size_t position, PageID parent);
  void SetParent(PageID id, PageID parent);
  Database& db_;
};

#endif
