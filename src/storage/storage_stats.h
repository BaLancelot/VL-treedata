#ifndef STORAGE_STATS_H_
#define STORAGE_STATS_H_

#include <cstdint>

// Counts successful operations, not attempted or physical-device I/O.
struct DiskStats {
  uint64_t page_reads = 0;
  uint64_t page_writes = 0;
  uint64_t flushes = 0;
};
struct BufferStats {
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t evictions = 0;
};
struct StorageStats {
  DiskStats disk;
  BufferStats buffer;
};
#endif
