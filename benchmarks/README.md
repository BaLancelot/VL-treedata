# Database benchmarks

Build an optimized executable separately from the development build:

```sh
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j 4
./build/release/database_bench --records 10000 --pool 64 --order shuffled --seed 42 --repeats 3
```

The executable emits JSON Lines on stdout and compiler/build context on stderr.
It creates an exclusive temporary directory for each repetition and removes its
own database afterward; it never opens an existing user database. Options reject
invalid inputs. `--help` lists them. Defaults are 10K records, 64 frames, seed 42,
three repetitions, and shuffled access. Record count is capped at 10 million
because the harness retains inputs/results in memory. There is no memory-usage
benchmark yet. Debug builds warn and should not be used for published timings.

Run the initial matrix serially (10K/100K records, 16/256 frames, sequential/shuffled):

```sh
python3 benchmarks/run_matrix.py --executable build/release/database_bench \
  --output benchmarks/results/my-run --repeats 3
```

The output directory must not exist. The runner saves raw samples, stderr logs,
a manifest with host/compiler context, commands, git state and source hash, and
a summary of median rates across repetitions. A failed or interrupted run leaves
`complete: false` in its manifest. Avoid other CPU/disk-intensive tasks while
running it. Fixed seeds repeat workloads within the same C++ standard-library
implementation; shuffled order may differ across library implementations.

## Workloads and timing

Each repetition creates a new database. Keys are `2 * record_number`, and input
payloads embed that number for independent validation. Every stored key owns a
distinct record. Sequential phases use increasing keys. Shuffled phases use
independently shuffled permutations from the seeded generator, so later record
access does not accidentally follow physical insertion order.

| Phase | One measured operation |
| --- | --- |
| insert_record_and_index | Insert a 64-byte record, then index its key |
| lookup_and_read_record | Lookup an existing key and read its payload |
| update_record_by_id | Use a known RecordID to replace its payload with 32 or 64 bytes |
| scan_up_to_64_entries | Scan up to 64 sorted entries, without reading payloads |
| delete_index_and_record | Remove the key, then delete its known record |
| checkpoint_insert/update/delete | One explicit checkpoint after that mutation phase |

Updates intentionally shrink or preserve size; growing updates may be rejected
by this engine and would require a separate workload. Scans use the first
`min(record_count, 1000)` starts in the access order. End-of-keyspace scans can
return fewer than 64 entries. Scan throughput counts calls, not returned records.
Index+record mutations are two low-level calls. Each entire mutation phase is
committed by its subsequent checkpoint, not by each measured operation.

Input generation, reopening, validation, counter snapshots, file-size queries,
percentile sorting, and JSON formatting are outside measured intervals. Timed
operations include API work, storing returned values in preallocated result
containers, and instrumentation. Phase throughput is operation count divided
by total loop wall time; per-operation latencies use `steady_clock` around each
call/group of calls. Clock sampling and bookkeeping add overhead, especially
for fast cache hits. Percentiles use nearest rank; checkpoint phases have one
sample, so their p50/p95/p99 are identical within a repetition.

Each phase starts with an empty application cache by opening a fresh Database
(or creating one for insertion). The cache warms during the phase. Counters
are reset after open, excluding metadata-load I/O. Reopening does **not** clear
the operating system's cache; these are not cold-device measurements. Verification
also warms the OS cache. Run all comparisons under equivalent conditions.

All inserted/updated payloads and mappings are checked after reopening. Lookup
and scan outputs are verified outside timing. Deletions are checked after
reopening, including the empty root and unreadable records. Results for a
repetition are emitted only after all checks pass. Verification contributes to
total process runtime but not the reported phase intervals.

## Counter semantics and persistence

`Database::GetStats()` returns cumulative counters; `ResetStats()` resets only
counters and leaves cache contents and dirty flags intact.

- Buffer hits/misses count successful `FetchPage` calls. Allocation is not a
  fetch; rejected/failed fetches do not count. A successful operation may perform
  multiple fetches, so cache counts are not high-level operation counts.
- Evictions count successful resident-frame replacement on fetch or allocation.
  Deletion is not eviction.
- Page reads/writes count successful 4096-byte DiskManager calls, including
  allocation's initial zero page and metadata I/O. They are not physical-device
  I/O or syscall counts. Byte volume can be derived as page count times 4096.
- Stream flushes count successful explicit flush calls, not fsync or file-close
  activity. Counter reset does not reset the stream.
- Counters exclude WAL reads/writes, recovery I/O, and durable sync calls.
  Measured elapsed times include WAL work performed within each phase.

Writes can occur during mutation through eviction. Checkpoint costs report the
remaining dirty pages and metadata, not all writes made by that workload.
Close performs another checkpoint outside timing. File bytes in a mutation row
are the observed file length at phase end, potentially before buffered stream
bytes reach the file; use the corresponding checkpoint row for saved file size.
Record pages remain allocated after records are deleted, and metadata overflow
pages are retained. File size therefore is not the live payload size.

Checkpoint now commits through an undo WAL with database/directory syncs
(and full file syncing on macOS). Mutation-phase timings include before-image
logging and WAL syncs on first page overwrites; checkpoint timings include the
remaining writes and commit syncs. These remain batched operation rates, not
per-operation durable transaction throughput. KeyValueStore/CLI checkpoint each
mutation and have a different cost profile. Saved results under results/2026-11-06
predate WAL and must not be presented as measurements of the current engine.
