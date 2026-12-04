// Engine options (design doc, section 5).
//
// Numeric options are validated once, by StorageEngine::Open, which returns
// InvalidArgument for a value out of range; the modules never clamp them.
#pragma once

#include <cstddef>

#include "lsm/comparator.h"

namespace lsm {

class Env;

// Engine-wide size limits of a key and of a value. Defined once: the WAL
// writer and reader, the MemTable, the SSTable builder and Put() all check
// these numbers (design doc 9.2). A WAL record therefore never exceeds
// 64 MiB of key + value (design doc 4.1).
inline constexpr size_t kMaxKeySize = size_t{64} << 10;                // 64 KiB
inline constexpr size_t kMaxValueSize = (size_t{64} << 20) - kMaxKeySize;

struct Options {
  // MemTable size after which it becomes immutable and is flushed (4 MB).
  size_t write_buffer_size = 4 * 1024 * 1024;
  // Target size of an uncompressed SSTable data block (4 KB). A block is cut
  // once its size reaches the target, so blocks can be somewhat larger.
  size_t block_size = 4 * 1024;
  // Capacity of the LRU block cache in bytes (32 MB). 0 disables the cache.
  size_t block_cache_capacity = 32 * 1024 * 1024;
  // Bloom filter bits per key; 10 bits gives ~1% false positives.
  // 0 disables filters; negative values are rejected.
  int bloom_bits_per_key = 10;
  // fsync the WAL after every Put/Delete.
  bool sync_wal = false;

  // --- Extensions over the design document --------------------------------
  // Number of keys between restart points for prefix (delta) compression
  // (>= 1).
  int block_restart_interval = 16;
  // Verify CRC32 of every data block read from an SSTable (meta blocks are
  // always verified).
  bool verify_checksums = true;
  // Ordering of user keys. Must have the same Name() on every Open.
  const Comparator* comparator = BytewiseComparator();
  // File system; nullptr means Env::Default(). Resolved once by Open.
  Env* env = nullptr;
  // Open creates the database if it does not exist.
  bool create_if_missing = true;
  // Open fails with InvalidArgument if the database already exists.
  bool error_if_exists = false;
  // Number of Level-0 files that triggers a compaction into Level 1 (>= 2).
  int level0_compaction_trigger = 4;
  // Writes wait for the compaction when Level 0 holds this many files
  // (> level0_compaction_trigger).
  int level0_stop_writes_trigger = 12;
  // Size at which a compaction output file is closed and a new one started.
  size_t target_file_size = 2 * 1024 * 1024;
  // Number of block cache shards = 2^cache_shard_bits (0..8).
  int cache_shard_bits = 4;
};

}  // namespace lsm
