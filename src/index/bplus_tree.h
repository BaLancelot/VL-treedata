#ifndef BPLUS_TREE_H_
#define BPLUS_TREE_H_

#include "bplus_internal_page.h"
#include "bplus_leaf_page.h"

#include <optional>

class Database;

// One unique-key index per Database, using its persisted root ID.
// Database must outlive this non-owning facade. No deletion or transactions yet.
class BPlusTree {
 public:
  explicit BPlusTree(Database& database) : db_(database) {}
  std::optional<RecordID> Lookup(Key key);
  // Returns false for a duplicate without replacing the original mapping.
  // New mappings must reference a live record. Caller owns record lifetime.
  bool Insert(Key key, RecordID record);

 private:
  struct Split { Key separator; PageID right; };
  Page ReadNode(PageID id, PageID parent);
  std::optional<Split> InsertNode(PageID id, PageID parent, Key key, RecordID record);
  void SetParent(PageID id, PageID parent);
  Database& db_;
};

#endif
