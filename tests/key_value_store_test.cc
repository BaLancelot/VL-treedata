#include "db/key_value_store.h"
#include "record/serializer.h"
#include "cli/parser.h"
#include <iostream>
#include <stdexcept>
#include <unistd.h>

void Require(bool ok) { if (!ok) throw std::runtime_error("Check failed"); }
template<class F> void Reject(F operation) {
  bool rejected = false;
  try { operation(); } catch (const std::exception&) { rejected = true; }
  Require(rejected);
}
int main() {
  auto pattern = (std::filesystem::temp_directory_path() / "vl-kv-XXXXXX").string();
  std::vector<char> name(pattern.begin(), pattern.end()); name.push_back(0);
  if (!mkdtemp(name.data())) return 1;
  std::filesystem::path directory(name.data());
  try {
    for (const auto& value : {std::string{}, std::string("a\0\xff", 3), std::string(4080, 'x')})
      Require(Serializer::Decode(Serializer::Encode(value)) == value);
    auto bytes = Serializer::Encode("abc");
    Require(bytes[0] == std::byte{1} && bytes[1] == std::byte{3} && bytes[4] == std::byte{0});
    Reject([] { Serializer::Encode(std::string(4081, 'x')); });
    Reject([] { Serializer::Decode({}); });
    bytes.pop_back(); Reject([&] { Serializer::Decode(bytes); });
    bytes = Serializer::Encode(""); bytes.push_back(std::byte{0});
    Reject([&] { Serializer::Decode(bytes); });
    bytes = Serializer::Encode(""); bytes[0] = std::byte{2};
    Reject([&] { Serializer::Decode(bytes); });
    Require(CLI::Parse("insert 0 \"\"").value.empty());
    Require(CLI::Parse("get 18446744073709551615").key == UINT64_MAX);
    Require(CLI::Parse("insert 1 \"a\\\"b\\\\c\"").value == "a\"b\\c");
    for (auto line : {"get -1", "get +1", "get 18446744073709551616", "get 1x", "get", "quit x",
                      "insert 1 abc", "insert 1 \"abc", "insert 1 \"a\" junk", "scan 0 2 10001"})
      Reject([&] { CLI::Parse(line); });
    auto path = directory / "demo.db";
    {
      KeyValueStore store(path, Database::Mode::Create, {}, 1);
      for (Key i = 0; i < 600; ++i) Require(store.Insert(i, "original"));
      Require(!store.Insert(0, "duplicate"));
      Require(store.Get(0) == "original");
      Require(store.Insert(UINT64_MAX, ""));
      Require(store.Update(12, "new"));
      Reject([&] { store.Update(12, std::string(4080, 'x')); });
      Require(store.Get(12) == "new");
      Require(!store.Update(900, "missing"));
      Require(!store.Delete(900));
      Require(store.Delete(13));
      Require(store.Insert(900, "reused"));
      Require(!store.Get(13));
      auto scan = store.Scan(10, 15, 10);
      Require(scan.size() == 4 && scan[2].first == 12 && scan[2].second == "new" && scan[3].first == 14);
      store.Checkpoint(); store.Close();
      Reject([&] { store.Get(0); });
    }
    {
      KeyValueStore store(path, Database::Mode::Open, {}, 1);
      Require(store.Get(12) == "new" && !store.Get(13) && store.Get(UINT64_MAX) == "");
      for (Key i = 0; i < 600; ++i) Require(store.Delete(i) == (i != 13));
      Require(store.Delete(900) && store.Delete(UINT64_MAX));
      store.Close();
    }
    {
      KeyValueStore store(path, Database::Mode::Open);
      Require(store.Scan(0, UINT64_MAX, 10).empty());
      Require(store.Insert(1, std::string(4080, 'x')));
      store.Close();
    }
    bool fail = false;
    size_t writes = 0;
    KeyValueStore broken(directory / "failure.db", Database::Mode::Create,
      [&](DiskManager::IOOperation operation) {
        // First write allocates the record; fail allocating the index page.
        if (fail && operation == DiskManager::IOOperation::Write && ++writes == 2)
          throw std::runtime_error("Injected failure");
      }, 1);
    fail = true;
    Reject([&] { broken.Insert(1, "value"); });
    Reject([&] { broken.Get(1); });
    Reject([&] { broken.Close(); });
    std::filesystem::remove_all(directory);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    std::filesystem::remove_all(directory);
    return 1;
  }
}
