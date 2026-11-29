// StorageEngine: the public engine API (design doc, sections 2.1.5 and 5).
//
// Thread safety (design doc 2.3): every method may be called from any
// number of threads. Put and Delete are serialized by an internal mutex
// (one linear order of writes in the WAL); Get and iterators only take a
// short lock to pin the current MemTables and Version, and never wait for
// writers or background work. One background thread flushes immutable
// MemTables and runs compactions.
//
// Lifetime: iterators must be destroyed before the engine.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/status.h"

namespace lsm {

struct EngineStats {
  size_t level0_files = 0;
  size_t level1_files = 0;
  uint64_t last_sequence = 0;
  uint64_t flushes = 0;
  uint64_t compactions = 0;
  uint64_t compaction_entries_dropped = 0;
};

class StorageEngine {
 public:
  // Opens (and with options.create_if_missing creates) the database in
  // directory db_path, replaying the WAL files of the last session. On
  // success *db holds the engine. Fails with InvalidArgument for options out
  // of range or a database created with another comparator, IOError if the
  // database is locked by another engine, Corruption if a WAL or the
  // manifest is damaged (the files are left untouched).
  static Status Open(const std::string& db_path, const Options& options,
                     std::unique_ptr<StorageEngine>* db);

  StorageEngine() = default;
  StorageEngine(const StorageEngine&) = delete;
  StorageEngine& operator=(const StorageEngine&) = delete;
  // Calls Close().
  virtual ~StorageEngine() = default;

  // InvalidArgument for a key above kMaxKeySize or a value above
  // kMaxValueSize. After a background error (e.g. a full disk during a
  // flush) every write returns that error; the data written before is safe
  // in the WAL and is recovered by the next Open.
  virtual Status Put(std::string_view key, std::string_view value) = 0;
  virtual Status Delete(std::string_view key) = 0;

  // OK and *value, or NotFound if the key has no value (never written, or
  // deleted). Any other status is an error.
  virtual Status Get(std::string_view key, std::string* value) = 0;

  // Iterator over the user keys in [start_key, end_key) (end exclusive; an
  // empty range if end_key <= start_key), positioned at its first entry.
  // The iterator reads a snapshot: writes made after it was created are not
  // visible. Seek/SeekToFirst stay inside the range.
  virtual std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                         std::string_view end_key) = 0;
  // Iterator over all keys (unbounded), not yet positioned.
  virtual std::unique_ptr<Iterator> NewIterator() = 0;

  // fsync the current WAL file.
  virtual Status Sync() = 0;
  // Stops background work and closes the WAL. Further calls return
  // InvalidArgument. Returns the first background error, if any.
  virtual Status Close() = 0;

  // --- Maintenance and test hooks (extensions over the design doc) --------
  // Flushes the MemTable into a Level-0 table and waits for it.
  virtual Status FlushMemTable() = 0;
  // Flushes, then compacts all of Level 0 into Level 1 and waits for it.
  virtual Status CompactAll() = 0;
  virtual EngineStats GetStats() = 0;
  // Checks the invariants of the live file set (Level 1 sorted and
  // disjoint, key ranges ordered); Corruption otherwise.
  virtual Status CheckInvariants() = 0;
};

}  // namespace lsm
