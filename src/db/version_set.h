// Versions: the set of live SSTables, and the manifest that persists it.
//
//  * A TableFile is one open SSTable with its metadata. It is shared by
//    every Version (and every engine iterator) that contains it; once it is
//    obsolete (compacted away) its file is deleted when the last reference
//    is dropped (design doc, section 5.2).
//  * A Version is an immutable snapshot of the live files: Level 0 newest
//    first (files may overlap), Level 1 sorted by key (no overlaps).
//  * VersionSet owns the current Version, the counters that must survive a
//    restart (next file number, last sequence, log number) and the
//    manifest. Every change goes through LogAndApply, which appends a
//    VersionEdit to the manifest, syncs it and only then installs the new
//    Version. Not thread-safe: the engine calls it under its mutex.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cache/lru_cache.h"
#include "db/builder.h"
#include "db/dbformat.h"
#include "db/version_edit.h"
#include "lsm/env.h"
#include "lsm/options.h"
#include "lsm/status.h"
#include "sstable/table.h"
#include "wal/log_writer.h"

namespace lsm {

class TableFile {
 public:
  // Opens table `meta.number` of dbname.
  static Status Open(Env* env, const std::string& dbname,
                     const TableOptions& options, LRUCache* cache,
                     const FileMetaData& meta, std::shared_ptr<TableFile>* out);

  TableFile(const TableFile&) = delete;
  TableFile& operator=(const TableFile&) = delete;
  // Deletes the file if MarkObsolete() was called.
  ~TableFile();

  const FileMetaData& meta() const { return meta_; }
  const Table& table() const { return *table_; }
  std::string_view smallest_user_key() const {
    return ExtractUserKey(meta_.smallest);
  }
  std::string_view largest_user_key() const {
    return ExtractUserKey(meta_.largest);
  }
  void MarkObsolete() { obsolete_.store(true, std::memory_order_release); }

 private:
  TableFile(Env* env, std::string fname, FileMetaData meta,
            std::shared_ptr<Table> table)
      : env_(env),
        fname_(std::move(fname)),
        meta_(std::move(meta)),
        table_(std::move(table)) {}

  Env* const env_;
  const std::string fname_;
  const FileMetaData meta_;
  std::shared_ptr<Table> table_;
  std::atomic<bool> obsolete_{false};
};

struct Version {
  // files[0]: Level 0, newest (largest file number) first.
  // files[1]: Level 1, sorted by smallest key, key ranges disjoint.
  std::vector<std::shared_ptr<TableFile>> files[kNumLevels];

  size_t NumFiles(int level) const { return files[level].size(); }

  // Point lookup in the tables, newest data first. *result is kFound,
  // kDeleted or kNotPresent; the status reports I/O errors and corruption.
  Status Get(const LookupKey& key, const Comparator* user_comparator,
             std::string* value, LookupResult* result) const;

  // OK if Level 1 is sorted and disjoint and each file's key range is
  // ordered; Corruption naming the problem otherwise (a global invariant
  // checked by tests after every change).
  Status CheckInvariants(const Comparator* user_comparator) const;
};

// Point lookup of one table holding internal keys.
Status TableGet(const Table& table, const LookupKey& key,
                const Comparator* user_comparator, std::string* value,
                LookupResult* result);

class VersionSet {
 public:
  VersionSet(std::string dbname, Env* env, const Options& options,
             const InternalKeyComparator* icmp, LRUCache* cache);
  VersionSet(const VersionSet&) = delete;
  VersionSet& operator=(const VersionSet&) = delete;

  // Initializes an empty database: writes MANIFEST-000001 and CURRENT.
  Status CreateNew();
  // Reads CURRENT and the manifest it names, and opens every live table.
  // Corruption for a damaged manifest or a missing table; InvalidArgument if
  // the database was created with another comparator.
  Status Recover();

  // Sets the counters in *edit, applies it to the current Version, writes
  // it to the manifest (starting a new manifest with a full snapshot first,
  // if none is open yet) and installs the result. On failure nothing
  // changes.
  Status LogAndApply(VersionEdit* edit);

  std::shared_ptr<const Version> current() const { return current_; }
  const TableOptions& table_options() const { return table_options_; }

  FileNumber NewFileNumber() { return FileNumber(next_file_number_++); }
  // Makes sure later numbers are above n (numbers are never reused).
  void MarkFileNumberUsed(FileNumber n) {
    if (next_file_number_ <= n.value) {
      next_file_number_ = n.value + 1;
    }
  }
  SequenceNumber last_sequence() const { return last_sequence_; }
  void SetLastSequence(SequenceNumber s) { last_sequence_ = s; }
  FileNumber log_number() const { return log_number_; }
  FileNumber manifest_number() const { return manifest_number_; }

 private:
  // Builds the Version that results from applying edit to base.
  Status Apply(const Version& base, const VersionEdit& edit,
               std::shared_ptr<Version>* result);
  Status StartNewManifest();
  Status WriteCurrentFile(FileNumber manifest_number);

  const std::string dbname_;
  Env* const env_;
  const InternalKeyComparator* const icmp_;
  LRUCache* const cache_;
  const TableOptions table_options_;

  std::shared_ptr<const Version> current_;
  uint64_t next_file_number_ = 2;
  SequenceNumber last_sequence_ = 0;
  FileNumber log_number_;
  FileNumber manifest_number_;
  std::unique_ptr<WritableFile> manifest_file_;
  std::unique_ptr<wal::Writer> manifest_log_;
};

}  // namespace lsm
