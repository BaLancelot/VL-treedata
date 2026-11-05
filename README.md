# VL-treedata

A C++17 page-based database in development. The database lifecycle supports
creating a file, persisting pages and metadata, and reopening after a clean
shutdown. Key-based operations, the B+ tree algorithms, and the CLI are not yet
implemented.

## Build and test

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The current temporary-file fixtures and exclusive database creation use POSIX
APIs, supported on macOS and Linux.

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
valid database. `Checkpoint` saves metadata and flushes the file stream;
`Close` checkpoints and releases the file. Call `Close` explicitly to receive
save errors. The destructor attempts a save but cannot report errors.

This first database layer uses DiskManager directly. It returns page values,
so modifications must be saved using `WritePage`. BufferPool is tested
separately and is not yet owned by Database. Only one owner may access a file
at a time; concurrent opens are unsupported and are not locked out.

`SetRootPageID` saves the tree root for the future index implementation.
`SetRecordFreeSpace` and `GetFitPageID` maintain the record-page free-space
directory. Callers must update that directory after editing record pages.
Deleting a page removes its free-space entry. The current root cannot be
deleted until its root reference is changed or cleared.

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

Checkpoints support clean close/reopen, not crash recovery or transactions.
They overwrite metadata in place and are not atomic. Stream flushing does not
provide an fsync guarantee against power loss. Write-ahead logging or another
recovery mechanism remains future work.
