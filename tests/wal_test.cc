#include "db/database.h"
#include "db/key_value_store.h"
#include "index/bplus_tree.h"
#include "record/serializer.h"

#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using Path = std::filesystem::path;
using Op = DiskManager::IOOperation;
void Require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class F> void Reject(F f) {
  bool failed = false;
  try { f(); } catch (const std::runtime_error&) { failed = true; }
  Require(failed, "Expected rejection");
}
struct Directory {
  Path path;
  Directory() {
    auto pattern = (std::filesystem::temp_directory_path() / "vl-wal-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end()); name.push_back(0);
    Require(mkdtemp(name.data()) != nullptr, "mkdtemp failed"); path = name.data();
  }
  ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
std::string Bytes(const Path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
int Child(const std::function<void()>& run) {
  auto pid = fork(); Require(pid >= 0, "fork failed");
  if (pid == 0) {
    try { run(); _exit(0); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; _exit(99); }
  }
  int status = 0;
  Require(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "Child failed unexpectedly");
  return WEXITSTATUS(status);
}
void Populate(const Path& path, size_t count) {
  Database db(path, Database::Mode::Create, {}, 1); BPlusTree tree(db);
  for (size_t i = 0; i < count; ++i)
    Require(tree.Insert(i, db.InsertRecord(Serializer::Encode("original"))), "Populate failed");
  db.Close();
}
using Change = std::function<void(Database&)>;
void Matrix(const Path& seed, const Path& trial, const Change& change) {
  const auto old = Bytes(seed);
  std::filesystem::copy_file(seed, trial, std::filesystem::copy_options::overwrite_existing);
  { Database db(trial, Database::Mode::Open, {}, 1); change(db); db.Close(); }
  const auto updated = Bytes(trial);
  Require(old != updated, "Matrix needs a real mutation");
  int crashes = 0;
  for (int stop = 1; stop < 500; ++stop) {
    std::filesystem::copy_file(seed, trial, std::filesystem::copy_options::overwrite_existing);
    const auto status = Child([&] {
      int events = 0;
      Database db(trial, Database::Mode::Open, [&](Op op) {
        if (op != Op::Read && ++events == stop) _exit(70);
      }, 1);
      change(db); db.Checkpoint();
      _exit(0); // Successful checkpoint must suffice without a destructor.
    });
    Require(status == 0 || status == 70, "Mutation child threw");
    {
      Database db(trial, Database::Mode::Open);
      auto restored = Bytes(trial);
      Require(restored == old || restored == updated, "Recovery exposed a partial checkpoint");
      if (status == 0) Require(restored == updated, "Completed checkpoint lost data");
      db.Close();
    }
    Require(!std::filesystem::exists(trial.string() + ".wal"), "Recovery left WAL behind");
    if (status == 0) break;
    ++crashes;
    Require(stop < 499, "Crash matrix limit too small");
  }
  Require(crashes > 5, "Too few crash points tested");
  std::cout << "Verified " << crashes << " crash boundaries\n" << std::flush;
}
void Abandon(const Path& path) {
  Require(Child([&] {
    Database db(path, Database::Mode::Open, {}, 1); BPlusTree tree(db);
    db.UpdateRecord(*tree.Lookup(0), Serializer::Encode("changed!"));
    db.AllocatePage(); // Evict changed data without committing it.
    _exit(70);
  }) == 70, "Could not abandon mutation");
}
void RecoveryTests(const Path& seed, const Path& path) {
  auto old = Bytes(seed);
  for (auto op : {Op::RecoveryWrite, Op::RecoveryTruncate, Op::DatabaseSync, Op::WalRemove, Op::DirectorySync}) {
    std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
    Abandon(path);
    Require(Child([&] {
      Database db(path, Database::Mode::Open, [&](Op current) { if (current == op) _exit(70); });
    }) == 70, "Recovery crash point not reached");
    Database db(path, Database::Mode::Open);
    Require(Bytes(path) == old, "Repeated recovery changed snapshot"); db.Close();
  }
  std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
  Abandon(path);
  { std::ofstream append(path.string() + ".wal", std::ios::binary | std::ios::app); append << "partial record"; }
  { Database db(path, Database::Mode::Open); Require(Bytes(path) == old, "Partial tail failed recovery"); db.Close(); }
  Abandon(path);
  const auto damaged = Bytes(path);
  const Path wal = path.string() + ".wal";
  {
    std::fstream file(wal, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(44 + 10); file.put('!');
  }
  Reject([&] { Database db(path, Database::Mode::Open); });
  Require(Bytes(path) == damaged && std::filesystem::exists(wal), "Corrupt WAL changed database");
  std::filesystem::remove(wal); // Intentionally corrupt disposable fixture only.
  std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
  Abandon(path);
  Path other = path.string() + ".other";
  std::filesystem::copy_file(seed, other);
  std::filesystem::copy_file(wal, other.string() + ".wal");
  Reject([&] { Database db(other, Database::Mode::Open); });
  { Database db(path, Database::Mode::Open); db.Close(); }
  { std::ofstream file(wal, std::ios::binary); file << "VLUN"; }
  { Database db(path, Database::Mode::Open); Require(Bytes(path) == old, "Partial header changed data"); db.Close(); }
}
void IOFailures(const Path& seed, const Path& path) {
  for (auto target : {Op::WalAppend, Op::WalSync, Op::DirectorySync, Op::DatabaseSync, Op::WalRemove}) {
    std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
    {
      Database db(path, Database::Mode::Open, [=](Op op) {
        if (op == target) throw std::runtime_error("Injected WAL failure");
      }, 1);
      BPlusTree tree(db);
      Reject([&] { db.UpdateRecord(*tree.Lookup(0), Serializer::Encode("changed!")); db.Checkpoint(); });
      Reject([&] { db.GetStats(); }); Reject([&] { db.Close(); });
    }
    { Database db(path, Database::Mode::Open); Require(Bytes(path) == Bytes(seed), "Failed WAL operation committed"); db.Close(); }
  }
}
void TornPages(const Path& seed, const Path& path) {
  std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
  Require(Child([&] {
    Database db(path, Database::Mode::Open, [](Op op) {
      if (op == Op::WalRemove) _exit(70);
    }, 1);
    BPlusTree tree(db);
    tree.Insert(291, db.InsertRecord(Serializer::Encode("new")));
    db.Checkpoint();
  }) == 70, "Could not interrupt commit");
  auto wal = Bytes(path.string() + ".wal");
  // Simulate torn database writes for every page protected by this WAL,
  // including page 0, before allowing recovery to inspect metadata.
  {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    for (size_t offset = 44; offset + 4104 <= wal.size(); offset += 4104) {
      uint64_t id = 0;
      for (size_t i = 0; i < 4; ++i)
        id |= static_cast<uint64_t>(static_cast<unsigned char>(wal[offset + i])) << (8 * i);
      file.seekp(id * PAGE_SIZE);
      file.write("torn page bytes", 15);
    }
  }
  Database db(path, Database::Mode::Open);
  Require(Bytes(path) == Bytes(seed), "Torn pages were not restored"); db.Close();
}
void UncertainCommit(const Path& seed, const Path& path) {
  std::filesystem::copy_file(seed, path, std::filesystem::copy_options::overwrite_existing);
  {
    int directories = 0;
    Database db(path, Database::Mode::Open, [&](Op op) {
      if (op == Op::DirectorySync && ++directories == 2)
        throw std::runtime_error("Failed directory sync after unlink");
    });
    BPlusTree tree(db);
    db.UpdateRecord(*tree.Lookup(0), Serializer::Encode("changed!"));
    Reject([&] { db.Checkpoint(); }); Reject([&] { db.Close(); });
  }
  Database db(path, Database::Mode::Open); BPlusTree tree(db);
  Require(Serializer::Decode(db.ReadRecord(*tree.Lookup(0))) == "changed!",
          "Post-unlink commit error lost completed state");
  db.Close();
}
void DurableCommands(const Path& path) {
  Require(Child([&] {
    KeyValueStore store(path, Database::Mode::Create);
    Require(store.Insert(1, "first") && store.Insert(2, "second"), "Insert failed");
    Require(store.Update(1, "new") && store.Delete(2), "Mutation failed");
    _exit(0);
  }) == 0, "Command child failed");
  KeyValueStore store(path, Database::Mode::Open);
  Require(store.Get(1) == "new" && !store.Get(2), "Acknowledged mutation lost after crash");
  Reject([&] { Database second(path, Database::Mode::Open); });
  store.Close();
}
}
int main() {
  try {
    Directory dir;
    const auto seed = dir.path / "seed.db", trial = dir.path / "trial.db";
    Populate(seed, 291);
    Matrix(seed, trial, [](Database& db) {
      BPlusTree tree(db);
      Require(tree.Insert(291, db.InsertRecord(Serializer::Encode("new"))), "Split failed");
    });
    RecoveryTests(seed, trial); IOFailures(seed, trial);
    TornPages(seed, trial); UncertainCommit(seed, trial);
    const auto merge = dir.path / "merge.db";
    Populate(merge, 292);
    Matrix(merge, trial, [](Database& db) {
      BPlusTree tree(db); auto id = *tree.Lookup(0);
      Require(tree.Delete(0), "Merge failed"); db.DeleteRecord(id);
      Require(tree.Insert(1000, db.InsertRecord(Serializer::Encode("reuse"))), "Reuse failed");
    });
    const auto metadata = dir.path / "metadata.db";
    {
      Database db(metadata, Database::Mode::Create);
      for (int i = 0; i < 520; ++i) db.SetRecordFreeSpace(db.AllocatePage().GetPageID(), 100);
      db.Close();
    }
    Matrix(metadata, trial, [](Database& db) {
      db.DeletePage(1); db.DeletePage(2);
      auto page = db.AllocatePage(); page.GetData()[8] = std::byte{42}; db.WritePage(page);
      db.SetRecordFreeSpace(page.GetPageID(), 200); db.SetRootPageID(page.GetPageID());
    });
    DurableCommands(dir.path / "commands.db");
  } catch (const std::exception& error) {
    std::cerr << "WAL test failed: " << error.what() << '\n'; return 1;
  }
}
