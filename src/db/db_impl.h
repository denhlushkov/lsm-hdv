// DBImpl: the StorageEngine implementation (design doc, sections 2.3, 3).
//
// Write path (3.1): under mutex_, assign the next sequence number, append
// the record to the WAL, insert it into the MemTable, publish the sequence.
// When the MemTable is full it becomes immutable, a new MemTable and a new
// WAL file are started, and the background thread flushes it into a
// Level-0 table. When Level 0 holds level0_compaction_trigger tables the
// background thread compacts Level 0 into Level 1.
//
// Read path (3.2): pin a SuperVersion (MemTable, immutable MemTable,
// Version) and the last published sequence, then search MemTable,
// immutable MemTable and tables, newest first, without holding a lock.
//
// Recovery (Open): read the manifest, replay every WAL file the manifest
// does not cover, flush the replayed entries into Level-0 tables, record
// them in a new manifest, and only then delete the old WAL files.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cache/lru_cache.h"
#include "db/dbformat.h"
#include "db/version_set.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "memtable/memtable.h"
#include "wal/log_writer.h"

namespace lsm {

// Checks the numeric options (InvalidArgument names the first bad one).
Status ValidateOptions(const Options& options);

class DBImpl final : public StorageEngine {
 public:
  DBImpl(const Options& options, std::string dbname);
  ~DBImpl() override;

  // Called once by StorageEngine::Open.
  Status Recover();

  Status Put(std::string_view key, std::string_view value) override;
  Status Delete(std::string_view key) override;
  Status Get(std::string_view key, std::string* value) override;
  std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                 std::string_view end_key) override;
  std::unique_ptr<Iterator> NewIterator() override;
  Status Sync() override;
  Status Close() override;
  Status FlushMemTable() override;
  Status CompactAll() override;
  EngineStats GetStats() override;
  Status CheckInvariants() override;

 private:
  // What readers pin: replaced (never modified) under sv_mutex_.
  struct SuperVersion {
    std::shared_ptr<MemTable> mem;
    std::shared_ptr<MemTable> imm;  // may be null
    std::shared_ptr<const Version> version;
  };

  Status Write(ValueType type, std::string_view key, std::string_view value);
  // REQUIRES: mutex_ held (through lock). Makes room in the MemTable,
  // switching to a new one (and a new WAL) if it is full; waits while the
  // previous MemTable is still being flushed or Level 0 is too large.
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& lock, bool force);
  // REQUIRES: mutex_ held. Starts a new WAL file and MemTable.
  Status SwitchMemTable();
  // Creates WAL file `number` and makes it the current log; on failure
  // nothing changes. The previous log, if any, is synced and closed and
  // *old_log_status is the result.
  Status NewLogFile(FileNumber number, Status* old_log_status);

  void InstallSuperVersion();  // REQUIRES: mutex_ held
  std::shared_ptr<const SuperVersion> GetSuperVersion() const;
  std::unique_ptr<Iterator> NewInternalIterator(
      std::shared_ptr<const SuperVersion>* pinned);

  void BackgroundThread();
  bool HasBackgroundWork() const;  // REQUIRES: mutex_ held
  // REQUIRES: mutex_ held; released while the files are written.
  void BackgroundFlush(std::unique_lock<std::mutex>& lock);
  void BackgroundCompaction(std::unique_lock<std::mutex>& lock);
  // Compacts Level 0 into Level 1 if it reached the trigger (with force: if
  // it holds any file). REQUIRES: mutex_ held; released while it runs.
  void CompactLevel0(std::unique_lock<std::mutex>& lock, bool force);
  // Deletes WAL files below the log number and manifests other than the
  // live one; at_open also deletes temporary files and tables that are not
  // live (leftovers of a crash). REQUIRES: mutex_ held.
  void RemoveObsoleteFiles(bool at_open);
  // Recovery: replays one WAL file into *mem, flushing full MemTables into
  // Level-0 tables recorded in *edit.
  Status ReplayLogFile(FileNumber number, std::shared_ptr<MemTable>* mem,
                       SequenceNumber* seq, VersionEdit* edit);
  Status FlushForRecovery(const MemTable& mem, VersionEdit* edit);

  const std::string dbname_;
  Options options_;  // env resolved
  Env* const env_;
  const InternalKeyComparator icmp_;
  std::unique_ptr<LRUCache> block_cache_;
  std::unique_ptr<FileLock> db_lock_;

  std::mutex mutex_;
  std::condition_variable bg_cv_;  // background work to do, or done
  std::unique_ptr<VersionSet> versions_;
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  std::unique_ptr<WritableFile> log_file_;
  std::unique_ptr<wal::Writer> log_;
  FileNumber log_number_;
  Status bg_error_;
  bool shutting_down_ = false;
  // CompactAll requests: request n is done once manual_done_ >= n. A flag
  // would be cleared when the compaction starts, while it still runs with
  // the mutex released.
  uint64_t manual_requested_ = 0;
  uint64_t manual_done_ = 0;
  EngineStats stats_;
  std::atomic<bool> closed_{false};

  // Last sequence number whose write is complete; readers snapshot it.
  std::atomic<SequenceNumber> visible_sequence_{0};

  mutable std::mutex sv_mutex_;
  std::shared_ptr<const SuperVersion> sv_;

  std::thread bg_thread_;
};

}  // namespace lsm
