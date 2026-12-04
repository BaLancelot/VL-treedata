#include "key_value_store.h"
#include "../record/serializer.h"
#include <stdexcept>

bool KeyValueStore::Insert(Key key, const std::string& value) {
  if (tree_.Lookup(key)) return false;
  auto bytes = Serializer::Encode(value);
  auto id = db_.InsertRecord(bytes);
  try {
    if (!tree_.Insert(key, id)) throw std::runtime_error("Unexpected duplicate key");
    db_.Checkpoint();
  } catch (...) {
    db_.failed_ = true; // Do not checkpoint an incomplete record/index mutation.
    throw;
  }
  return true;
}

std::optional<std::string> KeyValueStore::Get(Key key) {
  auto id = tree_.Lookup(key);
  if (!id) return std::nullopt;
  return Serializer::Decode(db_.ReadRecord(*id));
}

bool KeyValueStore::Update(Key key, const std::string& value) {
  auto id = tree_.Lookup(key);
  if (!id) return false;
  db_.UpdateRecord(*id, Serializer::Encode(value));
  db_.Checkpoint();
  return true;
}

bool KeyValueStore::Delete(Key key) {
  auto id = tree_.Lookup(key);
  if (!id) return false;
  Serializer::Decode(db_.ReadRecord(*id)); // Validate before changing the index.
  try {
    if (!tree_.Delete(key)) throw std::runtime_error("Key disappeared during delete");
    db_.DeleteRecord(*id);
    db_.Checkpoint();
  } catch (...) {
    db_.failed_ = true;
    throw;
  }
  return true;
}

std::vector<std::pair<Key, std::string>> KeyValueStore::Scan(Key lower, Key upper, size_t limit) {
  std::vector<std::pair<Key, std::string>> result;
  for (const auto& entry : tree_.Scan(lower, upper, limit))
    result.emplace_back(entry.key, Serializer::Decode(db_.ReadRecord(entry.record)));
  return result;
}
