#include "db/database.h"
#include "index/bplus_tree.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::byte>;
struct Options { size_t records = 10000, pool = 64, repeats = 3; uint32_t seed = 42; bool shuffled = true; };
void Require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
size_t Number(const std::string& value) {
  Require(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos, "Expected unsigned decimal integer");
  size_t used = 0;
  auto result = std::stoull(value, &used);
  Require(used == value.size() && result <= SIZE_MAX, "Integer out of range");
  return static_cast<size_t>(result);
}
Options Parse(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    std::string flag = argv[i];
    if (flag == "--help") {
      std::cout << "database_bench [--records N] [--pool N] [--seed N] [--repeats N] [--order sequential|shuffled]\n";
      std::exit(0);
    }
    Require(i + 1 < argc, "Missing option value");
    std::string value = argv[++i];
    if (flag == "--records") options.records = Number(value);
    else if (flag == "--pool") options.pool = Number(value);
    else if (flag == "--repeats") options.repeats = Number(value);
    else if (flag == "--seed") { auto n = Number(value); Require(n <= UINT32_MAX, "Seed out of range"); options.seed = static_cast<uint32_t>(n); }
    else if (flag == "--order") { Require(value == "sequential" || value == "shuffled", "Invalid order"); options.shuffled = value == "shuffled"; }
    else throw std::runtime_error("Unknown option: " + flag);
  }
  Require(options.records > 0 && options.records <= 10000000, "Records must be 1..10000000");
  Require(options.pool > 0 && options.pool <= UINT16_MAX, "Pool must be 1..65535");
  Require(options.repeats > 0 && options.repeats <= 100, "Repeats must be 1..100");
  return options;
}
struct Directory {
  std::filesystem::path path;
  Directory() {
    auto pattern = (std::filesystem::temp_directory_path() / "vl-bench-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end()); name.push_back('\0');
    Require(mkdtemp(name.data()) != nullptr, "Cannot create benchmark directory");
    path = name.data();
  }
  ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
Bytes Payload(size_t key, bool updated) {
  Bytes bytes(updated ? (key % 2 ? 64 : 32) : 64, std::byte{updated ? uint8_t{0xAB} : uint8_t{0xCD}});
  for (size_t i = 0; i < 8; ++i) bytes[i] = static_cast<std::byte>((static_cast<uint64_t>(key) >> (i * 8)) & 255);
  return bytes;
}
struct Result { std::string phase; size_t operations; double seconds, p50, p95, p99; StorageStats stats; uintmax_t file_bytes; };
struct Measure {
  template<class F> static Result Run(Database& db, const std::filesystem::path& path,
                                     const std::string& phase, size_t count, F operation) {
    std::vector<double> latency(count);
    db.ResetStats();
    const auto begin = Clock::now();
    for (size_t i = 0; i < count; ++i) {
      const auto start = Clock::now();
      operation(i);
      const auto finish = Clock::now();
      latency[i] = std::chrono::duration<double, std::micro>(finish - start).count();
    }
    const auto end = Clock::now();
    const auto stats = db.GetStats();
    std::sort(latency.begin(), latency.end());
    auto percentile = [&](double p) { return latency[static_cast<size_t>(std::ceil(p * count)) - 1]; };
    return {phase, count, std::chrono::duration<double>(end - begin).count(),
            percentile(.50), percentile(.95), percentile(.99), stats, std::filesystem::file_size(path)};
  }
};
void Verify(Database& db, const std::vector<RecordID>& ids, bool updated) {
  BPlusTree tree(db);
  for (size_t i = 0; i < ids.size(); ++i) {
    const auto found = tree.Lookup(i * 2);
    Require(found && found->page_id == ids[i].page_id && found->slot == ids[i].slot, "Index verification failed");
    Require(db.ReadRecord(*found) == Payload(i, updated), "Payload verification failed");
  }
}
void Print(const Result& r, const Options& o, size_t repeat) {
  const auto requests = r.stats.buffer.hits + r.stats.buffer.misses;
  std::cout << "{\"phase\":\"" << r.phase << "\",\"records\":" << o.records
    << ",\"pool_frames\":" << o.pool << ",\"seed\":" << o.seed << ",\"repeat\":" << repeat
    << ",\"order\":\"" << (o.shuffled ? "shuffled" : "sequential") << "\",\"build\":\"" << VL_BUILD_TYPE
    << "\",\"operations\":" << r.operations << ",\"seconds\":" << r.seconds
    << ",\"ops_per_second\":" << r.operations / r.seconds
    << ",\"p50_us\":" << r.p50 << ",\"p95_us\":" << r.p95 << ",\"p99_us\":" << r.p99
    << ",\"cache_hits\":" << r.stats.buffer.hits << ",\"cache_misses\":" << r.stats.buffer.misses
    << ",\"hit_rate\":";
  if (requests) std::cout << static_cast<double>(r.stats.buffer.hits) / requests;
  else std::cout << "null";
  std::cout << ",\"evictions\":" << r.stats.buffer.evictions << ",\"page_reads\":" << r.stats.disk.page_reads
    << ",\"page_writes\":" << r.stats.disk.page_writes << ",\"stream_flushes\":" << r.stats.disk.flushes
    << ",\"file_bytes\":" << r.file_bytes << ",\"verified\":true}\n";
}
void Run(const Options& options, size_t repeat) {
  Directory directory;
  const auto path = directory.path / "data.db";
  std::vector<size_t> order(options.records); std::iota(order.begin(), order.end(), 0);
  std::mt19937 random(options.seed);
  auto next_order = [&] {
    std::iota(order.begin(), order.end(), 0);
    if (options.shuffled) std::shuffle(order.begin(), order.end(), random);
  };
  next_order();
  std::vector<Bytes> initial, updated;
  for (size_t i = 0; i < options.records; ++i) { initial.push_back(Payload(i, false)); updated.push_back(Payload(i, true)); }
  std::vector<RecordID> ids(options.records);
  std::vector<Result> results;
  auto checkpoint = [&](Database& db, const char* phase) {
    results.push_back(Measure::Run(db, path, phase, 1, [&](size_t) { db.Checkpoint(); }));
  };
  {
    Database db(path, Database::Mode::Create, {}, options.pool); BPlusTree tree(db);
    std::vector<uint8_t> success(options.records);
    results.push_back(Measure::Run(db, path, "insert_record_and_index", options.records, [&](size_t j) {
      auto i = order[j]; ids[i] = db.InsertRecord(initial[i]); success[j] = tree.Insert(i * 2, ids[i]);
    }));
    checkpoint(db, "checkpoint_insert");
    Require(std::all_of(success.begin(), success.end(), [](auto value) { return value; }), "Insert failed");
    db.Close();
  }
  { Database db(path, Database::Mode::Open, {}, options.pool); Verify(db, ids, false); db.Close(); }
  next_order();
  {
    Database db(path, Database::Mode::Open, {}, options.pool); BPlusTree tree(db);
    std::vector<Bytes> fetched(options.records);
    results.push_back(Measure::Run(db, path, "lookup_and_read_record", options.records, [&](size_t j) {
      auto found = tree.Lookup(order[j] * 2);
      if (found) fetched[j] = db.ReadRecord(*found);
    }));
    for (size_t j = 0; j < options.records; ++j) Require(fetched[j] == initial[order[j]], "Lookup verification failed");
    db.Close();
  }
  next_order();
  {
    Database db(path, Database::Mode::Open, {}, options.pool);
    results.push_back(Measure::Run(db, path, "update_record_by_id", options.records, [&](size_t j) {
      const auto i = order[j]; db.UpdateRecord(ids[i], updated[i]);
    }));
    checkpoint(db, "checkpoint_update"); db.Close();
  }
  { Database db(path, Database::Mode::Open, {}, options.pool); Verify(db, ids, true); db.Close(); }
  next_order();
  {
    Database db(path, Database::Mode::Open, {}, options.pool); BPlusTree tree(db);
    const auto count = std::min(options.records, size_t{1000});
    std::vector<std::vector<LeafEntry>> scans(count);
    results.push_back(Measure::Run(db, path, "scan_up_to_64_entries", count, [&](size_t j) {
      const auto start = order[j]; scans[j] = tree.Scan(start * 2, (start + 64) * 2, 64);
    }));
    for (size_t j = 0; j < count; ++j) {
      auto start = order[j]; Require(scans[j].size() == std::min(size_t{64}, options.records - start), "Scan length wrong");
      for (size_t k = 0; k < scans[j].size(); ++k) {
        const auto& e = scans[j][k]; const auto id = ids[start + k];
        Require(e.key == (start + k) * 2 && e.record.page_id == id.page_id && e.record.slot == id.slot, "Scan entry wrong");
      }
    }
    db.Close();
  }
  next_order();
  {
    Database db(path, Database::Mode::Open, {}, options.pool); BPlusTree tree(db);
    std::vector<uint8_t> removed(options.records);
    results.push_back(Measure::Run(db, path, "delete_index_and_record", options.records, [&](size_t j) {
      const auto i = order[j]; removed[j] = tree.Delete(i * 2); db.DeleteRecord(ids[i]);
    }));
    checkpoint(db, "checkpoint_delete");
    Require(std::all_of(removed.begin(), removed.end(), [](auto value) { return value; }), "Delete failed");
    db.Close();
  }
  {
    Database db(path, Database::Mode::Open, {}, options.pool); BPlusTree tree(db);
    Require(db.GetRootPageID() == INVALID_PAGE_ID && tree.Scan(0, UINT64_MAX, 1).empty(), "Deleted index not empty");
    for (auto id : ids) {
      bool rejected = false;
      try { db.ReadRecord(id); } catch (const std::runtime_error&) { rejected = true; }
      Require(rejected, "Deleted record still readable");
    }
    db.Close();
  }
  // Publish only after the complete workload and persisted-state checks pass.
  for (const auto& result : results) Print(result, options, repeat);
}
} // namespace
int main(int argc, char** argv) {
  try {
    const auto options = Parse(argc, argv);
#ifndef NDEBUG
    std::cerr << "Warning: assertions enabled; use a Release build for performance measurements.\n";
#endif
    std::cerr << "compiler=" << __VERSION__ << "; build=" << VL_BUILD_TYPE
              << "; page_bytes=" << PAGE_SIZE << "; hardware_threads=single; OS cache is not cleared\n";
    for (size_t repeat = 1; repeat <= options.repeats; ++repeat) Run(options, repeat);
  } catch (const std::exception& error) {
    std::cerr << "Benchmark failed: " << error.what() << '\n'; return 1;
  }
}
