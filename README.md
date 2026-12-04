# VL-treedata

A C++17 page-based database in development. The database lifecycle supports
creating a file, persisting pages and metadata, and reopening after a clean
shutdown. A B+ tree supports unique-key lookup, insertion, deletion, and range scans.
A string key/value API and command-line interface provide an interactive demo.

## Build and test

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The current temporary-file fixtures and exclusive database creation use POSIX
APIs, supported on macOS and Linux.

## Command-line demo

```sh
./build/vl_tree create demo.db
```

Enter commands (names are lowercase):

```text
insert 100 "hello world"
insert 200 "another value"
get 100
update 100 "hello"
scan 0 300 20
delete 200
checkpoint
quit
```

Reopen with `./build/vl_tree open demo.db`. `create` refuses to overwrite an
existing file. Both `quit` and EOF explicitly close and checkpoint the database.
Commands also work through stdin redirection, without prompts. `help` lists
commands. Invalid commands report an error and allow subsequent commands;
a terminal storage failure ends the session. Any command error makes the
process exit nonzero, even if later commands succeed. Earlier successful
mutations are checkpointed individually before success is reported; a script is
not a transaction.

Keys are unsigned decimal 64-bit integers. Values must be double-quoted;
backslash escapes the next literal character, so `\\` represents a backslash
and `\"` represents a quote. C-style escape sequences are not interpreted.
Empty strings are valid. CLI values occupy one input line. `insert` reports
`EXISTS` without replacing a duplicate; `get`, `update`, and `delete` report
`NOT FOUND` for missing keys. Successful mutations report `OK`.
`scan LOWER UPPER LIMIT` returns sorted keys and quoted values in `[LOWER, UPPER)`;
the CLI caps LIMIT at 10,000. Use `get 18446744073709551615` for the maximum key,
which cannot be included by the exclusive scan upper bound.

## String key/value API

`KeyValueStore` in `src/db/key_value_store.h` owns its Database and index. It
provides `Insert`, `Get`, `Update`, `Delete`, `Scan`, `Checkpoint`, and `Close`.
Each inserted key owns a distinct record. Duplicate checks happen before record
allocation, and deletion removes the mapping before freeing its record. This
prevents dangling references during normal use. Use this API exclusively for
its files: mixing raw record/index edits or shared RecordIDs violates ownership.
Existing databases containing arbitrary byte records are not automatically
converted to string records.

String records contain a version byte (1), a four-byte little-endian byte length,
and the exact string bytes. Serialization supports empty strings and embedded
NUL bytes, validates version and exact length, and permits up to 4080 payload
bytes within the existing 4085-byte record limit. This does not change the
underlying database format version or the native-endian index/record layouts.

Updates preserve the RecordID and require enough space on the original record
page. An update that cannot grow in place is rejected without changing the old
value. Each successful Insert, Update, or Delete checkpoints the coordinated
record/index change before returning true. A crash during an unfinished command
recovers either the previous command's state or the completed new state; earlier
acknowledged commands survive. A failure after mutation begins disables further
work. Close and reopen to recover; there is no in-session rollback API. A commit
error near WAL removal has an uncertain outcome: reopen and inspect the key.
Multi-command transactions and concurrent access remain future work.

## Performance measurements

A standalone `database_bench` executable measures verified record/index workloads
and reports throughput, p50/p95/p99 latency, cache/I/O counters, file size, and
separate checkpoint costs. Use a Release build; test-suite runtimes are not
benchmarks. See [benchmark instructions](benchmarks/README.md) for commands,
counter definitions, workload details, and persistence limitations.

## Database lifecycle

```cpp
#include "db/database.h"

{
  Database db("example.db", Database::Mode::Create);
  Page page = db.AllocatePage();  // Writes a zero-filled page, initially ID 1.
  page.GetData()[0] = std::byte{42};
  db.WritePage(page);
  db.Close();
}
{
  Database db("example.db", Database::Mode::Open);
  Page page = db.ReadPage(1);  // Allocator state is restored automatically.
  db.Close();
}
```

`Create` refuses to overwrite an existing path. `Open` requires an existing,
valid database. `Open` recovers an unfinished WAL before loading metadata.
`Checkpoint` flushes cached data before saving metadata and committing the WAL;
`Close` checkpoints and releases the file. Call `Close` explicitly to receive
save errors. The destructor attempts a save but cannot report errors.

Database owns a BufferPool for all user-page operations. It returns detached
page values, so modifications must be copied back using `WritePage`. That call
updates the cache and marks the page dirty; eviction, checkpoint, or close
writes it to disk. A successful `WritePage` is not a persistence guarantee.
Database pins pages only during its own calls; callers do not manage pins.
Returned values contain no cache pin or dirty state. As before, stale copies
can overwrite newer edits, and page IDs must not be used after deletion/reuse.

The default pool has 64 frames (256 KiB of page bytes, plus bookkeeping).
Pass a fourth constructor argument to choose a capacity, for example
`Database db("example.db", Database::Mode::Open, {}, 1)` for one frame. The third
argument remains the optional I/O hook. Valid capacities are 1 through 65535.

Page 0 and metadata overflow pages bypass the cache and remain inaccessible
through user-page operations. Checkpoint writes dirty user pages and flushes
the stream, then writes overflow metadata and flushes, then writes the header
and flushes again, then syncs the database and retires the WAL. Every database
overwrite is protected by the WAL, including metadata. The file format remains
version 1. Database releases the
pool before DiskManager, and its pool never independently flushes on destruction;
Database controls saving and failure handling. Standalone BufferPool retains
its default best-effort destructor flush.

Only one owner may access a file at a time. Database holds an exclusive,
nonblocking advisory file lock and rejects a second Database owner. Direct
DiskManager/BufferPool use defaults to unjournaled, unlocked storage for the
low-level tests; never use it concurrently with Database. Do not rename, replace,
hard-link, or copy an active database/WAL pair. Back up after a successful close.

`SetRootPageID` saves the tree root used by the index.
`SetRecordFreeSpace` and `GetFitPageID` maintain the record-page free-space
directory. Record APIs update it automatically; raw page callers must update
it after editing record pages.
Deleting a page removes its free-space entry. The current root cannot be
deleted until its root reference is changed or cleared.

## Record operations

```cpp
Database db("records.db", Database::Mode::Create);
RecordID id = db.InsertRecord({std::byte{1}, std::byte{2}});
auto bytes = db.ReadRecord(id);
db.UpdateRecord(id, {std::byte{3}, std::byte{4}, std::byte{5}});
db.DeleteRecord(id);
db.Close();
```

Records are nonempty byte vectors, up to 4085 bytes on a new page (4096 minus
7 header bytes and one 4-byte slot). Insert chooses a registered page with
enough space or initializes a new record page. Insert, update, and delete
refresh the page's maximum insertable record size automatically. Empty record
pages remain allocated so their slots can be reused. These APIs use the buffer
pool and have the same checkpoint/close persistence rules as page operations.

RecordID is a `(page_id, slot)` pair. Compaction and successful resizing preserve
live record IDs. Updates never move a record to another page: if it cannot grow
in place, the call throws and leaves page bytes and its directory entry unchanged.
Empty records and invalid/deleted slots are rejected; deleting an already deleted
record throws. Once a slot or page is reused, an old ID may refer to a different
record. There are no generation counters; discard IDs after deletion.

Record APIs validate page type, directory bounds, live counts, and packed record
ranges before using stored slot offsets. Direct RecordPage users must call
`Validate()` before accessing untrusted bytes. This is structural validation,
not a checksum or recovery mechanism.

Raw page APIs remain available and can bypass record invariants. Callers mixing
raw edits with record operations must save valid record layouts and keep their
free-space entries current. Insert rechecks a selected page and corrects an
overestimated entry, but it does not scan for missing or underestimated entries.
If publishing a changed record page or directory fails, Database stops further
work and does not checkpoint potentially inconsistent state. Reopening rolls
back the entire unfinished checkpoint interval, including earlier uncommitted
operations. Individual raw record calls do not commit independently.

## B+ tree lookup, insertion, and deletion

```cpp
#include "db/database.h"
#include "index/bplus_tree.h"

Database db("indexed.db", Database::Mode::Create);
BPlusTree tree(db); // Non-owning facade; db must outlive tree.
RecordID record = db.InsertRecord({std::byte{42}});
bool inserted = tree.Insert(100, record);
if (auto found = tree.Lookup(100)) {
  auto bytes = db.ReadRecord(*found);
}
db.Close();
```

Each Database has one index, rooted at its persisted root ID. Keys are unsigned
64-bit integers, including zero and UINT64_MAX. `Lookup` returns
`std::optional<RecordID>`; a missing key gives `std::nullopt`. `Insert` returns
false for duplicates without replacing their mapping. New keys must reference
an existing live record. Several keys may reference the same record. Inserting
a record and indexing it are separate operations, not an atomic transaction;
check for a duplicate before creating a record if you want to avoid an orphan.

Leaves store sorted `(key, RecordID)` entries (291 per page). Internal nodes
store a first child plus up to 340 `(separator, right child)` entries. A separator
is the minimum key in its right subtree, so lookup follows the right child on
equality. Full leaves split evenly and copy a separator upward. Full internal
nodes promote their middle separator. Splits update parent IDs and both leaf
sibling links; a root split creates a new persisted root. Existing node layouts
and metadata format version 1 are unchanged, including native byte order for
index pages.

`tree.Delete(key)` removes only the key-to-RecordID mapping and returns true;
a missing key returns false without mutation. The referenced record remains
alive, including when several keys reference it. To remove a record too, first
remove all its index references, then call `db.DeleteRecord(record)`.

Deletion updates separators when subtree minima change. Non-root leaves retain
at least 146 entries and non-root internal nodes at least 170 separators. An
underfilled node redistributes entries with an adjacent sibling that has spare
capacity; otherwise the pair merges. Internal redistribution moves the parent
separator between nodes and updates moved children's parent IDs. Leaf merges
repair both sibling links. Merged-away pages return to the page allocator. A
root with one child collapses to that child; deleting the last key clears the
root and frees the final leaf. An empty tree can be reopened and populated again.

`tree.Scan(lower, upper, limit)` returns a `std::vector<LeafEntry>` containing
sorted `(key, RecordID)` values for `lower <= key < upper`, with at most `limit`
entries. For example, `tree.Scan(100, 200, 20)` returns up to 20 entries with keys
100 through 199. Missing bounds are allowed; empty or reversed ranges and a zero
limit return an empty vector. Closed or failed databases still reject the call.
The upper bound is exclusive: this signature cannot include UINT64_MAX; use
`Lookup(UINT64_MAX)` for that key.

Scan descends to the starting leaf once, binary-searches its first matching key,
then follows leaf links. It stops at the bound or limit without fetching another
leaf unnecessarily. Results are detached copies, not live cursors or record bytes;
use `db.ReadRecord(entry.record)` to read a result's record. Memory grows with the
returned results and visited leaf IDs; use a reasonable limit for large ranges.
Scans reject visited cycles, broken backward links, invalid leaf layouts, and
out-of-order leaf boundaries, but do not validate the entire index. An I/O failure
throws without returning partial results and leaves Database terminally failed.

The tree uses Database's buffered page API and works with a one-frame pool;
operations hold detached page copies, not long-lived pins. Node type, count,
key ordering, parent references, and cycles along lookup paths are checked.
This is not a full corruption checker. If an insertion or deletion fails after mutation
begins, Database rejects further work and closes without another checkpoint.
Reopening restores the last committed checkpoint, undoing partial splits or merges.

The low-level Database/BPlusTree APIs do not coordinate record/index lifetimes.
Use KeyValueStore for exclusively owned string records.
Do not delete/reuse a record while any key still references it, alter
tree pages through raw page APIs, or replace the root while using the index.
Lookup returns the stored RecordID; it does not revalidate the record's lifetime.
Changes commit on successful checkpoint or close; recovery discards unfinished
checkpoint intervals.

## Metadata format, version 1

All pages contain 4096 bytes. Integer metadata fields use explicit little-endian
encoding, with no C++ struct padding. The remaining existing index and record
page formats still use native byte order.

Page 0 is reserved and contains:

| Byte offset | Size | Field |
| --- | --- | --- |
| 0 | 1 | PageType::METADATA |
| 1 | 8 | File identifier: VLTREEDB |
| 9 | 4 | Format version: 1 |
| 13 | 4 | Root page ID, or INVALID_PAGE_ID for an empty tree |
| 17 | 4 | Next unused page ID |
| 21 | 4 | First metadata overflow page, or INVALID_PAGE_ID |
| 25 | 4 | Reusable page ID count |
| 29 | 4 | Record free-space entry count |

Variable-length lists occupy linked overflow pages. Each overflow page contains
a one-byte METADATA type, a four-byte next-page ID at offset 1, a four-byte
payload word count at offset 5, and up to 1021 four-byte words from offset 9.
The combined payload is the reusable-ID list followed by `(page ID, free bytes)`
pairs, which may cross overflow-page boundaries. Unused bytes are zeroed.

Overflow pages are appended through the allocator and reserved from user access.
Checkpoints reuse these pages; they do not reclaim excess overflow pages when
lists shrink. Data allocations can still reuse deleted user-page IDs.

Opening validates the identifier, version, physical file length, chain bounds
and cycles, payload counts, reusable IDs, record entries, and root reference.
Old raw page files without this header are not supported.

## Write-ahead logging and recovery

Database uses a physical **undo WAL**, saved beside the canonical database path
as `<database>.wal`. Before overwriting any existing page for the first time in
a checkpoint interval, it appends that page's original contents and syncs the
WAL. New pages need no before-image: the WAL records the original file length,
so recovery truncates uncommitted allocations. Reused pages are logged normally.
The WAL header and its directory entry are synced before any database write.
This covers buffer-pool evictions, records, index nodes, page 0, and metadata
chains without changing their existing on-disk layouts.

Checkpoint flushes all data and metadata, syncs the database, unlinks the WAL,
and syncs the parent directory before returning. WAL deletion is the commit
point. Recovery validates the WAL before writing, restores all before-images,
truncates to the original length, syncs the database, then removes and syncs the
WAL directory entry. Recovery can itself be interrupted and safely retried.
A crash before the WAL is retired rolls back to the preceding checkpoint.
A crash or error around retirement can leave either complete state, never a
partially committed checkpoint under the supported filesystem assumptions.

The 44-byte WAL header contains `VLUNDO01` (8 bytes), version and page size
(4 bytes each), device and inode identity (8 bytes each), original file size
(8 bytes), and CRC32 (4 bytes). Each 4104-byte record contains a page ID
(4 bytes), its 4096-byte before-image, and CRC32 (4 bytes). Integers are
little-endian; checksums cover all preceding bytes of the header or record.
Identity checks reject a WAL copied from another file. Incomplete final records
are ignored because their page overwrite was never authorized. A corrupt
complete record or header fails closed and preserves the files for inspection.
Never delete a `.wal` to bypass a recovery error.

The implementation uses POSIX `fsync`, plus `F_FULLFSYNC` for database/WAL files
on macOS, and directory syncing. Durability relies on the local filesystem and
storage device honoring those operations and on retaining the WAL alongside
its database. Arbitrary media corruption, external file edits, and unsupported
network-filesystem behavior are outside the recovery guarantee. A crash during
initial creation before the constructor returns may leave an incomplete file;
recovery cannot invent an initial committed database.

Raw Database/BPlusTree users explicitly choose the commit boundary with
`Checkpoint`/`Close`. Several operations between checkpoints form one recovery
unit. KeyValueStore and the CLI checkpoint each successful mutation. There is
no concurrent transaction manager, redo replay, savepoint, or online abort API.

## Failure handling

Invalid page requests throw without disabling a healthy database. A detected
read, write, seek, or flush error makes DiskManager terminally failed: further
I/O and allocator mutations are rejected. Database also becomes terminally
failed if a checkpoint throws, because metadata may already have changed.
`Close()` always releases the file. If the database had already failed, it
releases without another checkpoint and throws; later `Close()` calls do nothing.
Destructors never propagate save errors and never retry a failed checkpoint.
Normal stream teardown may still flush buffered bytes, which remain WAL-protected.
Rollback occurs on the next Open, before any metadata is read.

Page allocation writes a zero-filled page before committing its allocator ID.
This preserves allocator bookkeeping if that write reports an error; success
still means stream acceptance, not durable storage. BufferPool now uses this
same allocation path, adding an initial zero-page write. Frame replacement keeps
the old frame and its eviction eligibility until required I/O succeeds.
Standalone BufferPool destruction makes a best-effort flush only while the disk is healthy;
call `FlushAllPages()` explicitly to observe errors. Existing pins may still be
released with `UnpinPage()` after failure, but new pool work is rejected.

Failed creation attempts best-effort removal of the newly created file. Existing
paths are never removed by the duplicate-create rejection path. This relies on
the existing single-owner rule: another process must not replace the path during
creation.

An optional DiskManager I/O hook (also accepted by Database) lets tests throw
before page I/O, WAL appends/syncs/removal, database/directory syncs, or recovery
writes/truncation. The hook must not reenter or mutate the
manager. The failure tests cover rejected fetches, allocator preservation,
eviction errors, destructor errors, checkpoint failures, creation cleanup, and
a real short read. The WAL tests terminate subprocesses at I/O boundaries for
splits, merges, reuse, and overflow metadata, compare complete database snapshots,
and interrupt recovery before retrying it. They also cover partial WAL tails,
checksum/identity rejection, sync failures, exclusive opens, and acknowledged
CLI/API mutation durability. These tests simulate process crashes; they do not
emulate every filesystem or physical power-loss outcome.
