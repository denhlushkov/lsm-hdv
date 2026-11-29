#include "db/db_impl.h"

#include <algorithm>
#include <set>
#include <utility>

#include "compaction/compaction.h"
#include "compaction/merging_iterator.h"
#include "db/builder.h"
#include "db/db_iter.h"
#include "db/filename.h"
#include "filter/bloom_filter.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {

constexpr size_t kMinWriteBufferSize = 1024;

Options ResolveEnv(const Options& options) {
  Options result = options;
  if (result.env == nullptr) {
    result.env = Env::Default();
  }
  return result;
}

Status ClosedError() { return Status::InvalidArgument("engine is closed"); }

}  // namespace

Status ValidateOptions(const Options& o) {
  if (o.comparator == nullptr) {
    return Status::InvalidArgument("comparator must not be null");
  }
  if (o.write_buffer_size < kMinWriteBufferSize) {
    return Status::InvalidArgument("write_buffer_size must be at least 1024");
  }
  if (o.block_size == 0) {
    return Status::InvalidArgument("block_size must be positive");
  }
  if (o.bloom_bits_per_key < 0 ||
      (o.bloom_bits_per_key > 0 &&
       !BloomFilterPolicy::Create(o.bloom_bits_per_key))) {
    return Status::InvalidArgument("bloom_bits_per_key is out of range");
  }
  if (o.block_restart_interval < 1) {
    return Status::InvalidArgument("block_restart_interval must be >= 1");
  }
  if (o.level0_compaction_trigger < 2) {
    return Status::InvalidArgument("level0_compaction_trigger must be >= 2");
  }
  if (o.level0_stop_writes_trigger <= o.level0_compaction_trigger) {
    return Status::InvalidArgument(
        "level0_stop_writes_trigger must be above level0_compaction_trigger");
  }
  if (o.target_file_size == 0) {
    return Status::InvalidArgument("target_file_size must be positive");
  }
  if (o.cache_shard_bits < 0 || o.cache_shard_bits > LRUCache::kMaxShardBits) {
    return Status::InvalidArgument("cache_shard_bits must be in [0, 8]");
  }
  return Status::OK();
}

Status StorageEngine::Open(const std::string& db_path, const Options& options,
                           std::unique_ptr<StorageEngine>* db) {
  db->reset();
  Status s = ValidateOptions(options);
  if (!s.ok()) {
    return s;
  }
  auto impl = std::make_unique<DBImpl>(options, db_path);
  s = impl->Recover();
  if (!s.ok()) {
    return s;
  }
  *db = std::move(impl);
  return Status::OK();
}

DBImpl::DBImpl(const Options& options, std::string dbname)
    : dbname_(std::move(dbname)),
      options_(ResolveEnv(options)),
      env_(options_.env),
      icmp_(options_.comparator),
      block_cache_(options_.block_cache_capacity > 0
                       ? std::make_unique<LRUCache>(
                             options_.block_cache_capacity,
                             options_.cache_shard_bits)
                       : nullptr),
      versions_(std::make_unique<VersionSet>(dbname_, env_, options_, &icmp_,
                                             block_cache_.get())) {}

DBImpl::~DBImpl() { Close().IgnoreError(); }

// ---------------------------------------------------------------------------
// Recovery
// ---------------------------------------------------------------------------

Status DBImpl::Recover() {
  std::unique_lock<std::mutex> lock(mutex_);
  const std::string current = CurrentFileName(dbname_);
  if (!options_.create_if_missing && !env_->FileExists(current)) {
    return Status::InvalidArgument(dbname_ +
                                   " does not exist (create_if_missing is off)");
  }
  Status s = env_->CreateDir(dbname_);
  if (!s.ok()) {
    return s;
  }
  s = env_->LockFile(LockFileName(dbname_), &db_lock_);
  if (!s.ok()) {
    return s;
  }
  if (!env_->FileExists(current)) {
    s = versions_->CreateNew();
    if (!s.ok()) {
      return s;
    }
  } else if (options_.error_if_exists) {
    return Status::InvalidArgument(dbname_ +
                                   " exists (error_if_exists is on)");
  }
  s = versions_->Recover();
  if (!s.ok()) {
    return s;
  }

  // Every file number found on disk counts as used: a WAL file is created
  // before the manifest records the next file number.
  std::vector<std::string> children;
  s = env_->GetChildren(dbname_, &children);
  if (!s.ok()) {
    return s;
  }
  std::vector<FileNumber> logs;
  for (const auto& name : children) {
    FileNumber number;
    FileType type;
    if (!ParseFileName(name, &number, &type)) {
      continue;
    }
    versions_->MarkFileNumberUsed(number);
    if (type == FileType::kWalFile && number >= versions_->log_number()) {
      logs.push_back(number);
    }
  }
  std::sort(logs.begin(), logs.end());

  // Replay the logs in order; sequence numbers continue after the manifest's
  // last sequence (they are not stored in the WAL, design doc 9.2).
  VersionEdit edit;
  std::shared_ptr<MemTable> mem;
  SequenceNumber seq = versions_->last_sequence();
  auto remove_new_tables = [&] {
    for (const auto& [level, meta] : edit.new_files) {
      env_->RemoveFile(TableFileName(dbname_, meta.number)).IgnoreError();
    }
  };
  for (FileNumber number : logs) {
    s = ReplayLogFile(number, &mem, &seq, &edit);
    if (!s.ok()) {
      remove_new_tables();
      return s;
    }
  }
  if (mem && !mem->Empty()) {
    s = FlushForRecovery(*mem, &edit);
    if (!s.ok()) {
      remove_new_tables();
      return s;
    }
  }
  mem.reset();

  // A new WAL for this session; the manifest edit makes it the first live
  // log, so the replayed logs become obsolete only once their contents are
  // recorded as tables.
  versions_->SetLastSequence(seq);
  const FileNumber log_number = versions_->NewFileNumber();
  Status ignored;
  s = NewLogFile(log_number, &ignored);
  if (!s.ok()) {
    remove_new_tables();
    return s;
  }
  edit.log_number = log_number;
  s = versions_->LogAndApply(&edit);
  if (!s.ok()) {
    // The new tables stay: the edit may be durable although LogAndApply
    // failed (e.g. the manifest's fsync failed after the write). The next
    // Open deletes them if the manifest does not name them. The new WAL is
    // empty either way.
    log_.reset();
    log_file_->Close().IgnoreError();
    log_file_.reset();
    env_->RemoveFile(WalFileName(dbname_, log_number)).IgnoreError();
    return s;
  }

  mem_ = MemTable::Create(icmp_);
  visible_sequence_.store(seq, std::memory_order_release);
  InstallSuperVersion();
  RemoveObsoleteFiles(/*at_open=*/true);
  bg_thread_ = std::thread([this] { BackgroundThread(); });
  return Status::OK();
}

Status DBImpl::ReplayLogFile(FileNumber number, std::shared_ptr<MemTable>* mem,
                             SequenceNumber* seq, VersionEdit* edit) {
  const std::string fname = WalFileName(dbname_, number);
  std::unique_ptr<SequentialFile> file;
  Status s = env_->NewSequentialFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  wal::Reader reader(file.get());
  wal::Record record;
  while (reader.ReadRecord(&record)) {
    if (*seq >= kMaxSequenceNumber) {
      return Status::Corruption("sequence numbers exhausted during replay");
    }
    if (!*mem) {
      *mem = MemTable::Create(icmp_);
    }
    ++*seq;
    s = (*mem)->Add(*seq, ToValueType(record.type), record.key, record.value);
    if (!s.ok()) {
      return s;
    }
    if ((*mem)->ShouldFlush(options_.write_buffer_size)) {
      s = FlushForRecovery(**mem, edit);
      if (!s.ok()) {
        return s;
      }
      mem->reset();
    }
  }
  s = reader.status();
  if (s.is_corruption()) {
    // A damaged record before the end: the records after it cannot be
    // trusted to be the next writes, so Open refuses (design doc 9.2).
    return Status::Corruption(fname + ": " + s.message());
  }
  return s;
}

Status DBImpl::FlushForRecovery(const MemTable& mem, VersionEdit* edit) {
  const FileNumber number = versions_->NewFileNumber();
  std::optional<FileMetaData> meta;
  Status s = lsm::FlushMemTable(*env_, dbname_, options_, mem, number, &meta);
  if (s.ok() && meta) {
    edit->AddFile(0, std::move(*meta));
  }
  return s;
}

void DBImpl::RemoveObsoleteFiles(bool at_open) {
  std::vector<std::string> children;
  if (!env_->GetChildren(dbname_, &children).ok()) {
    return;  // retried at the next flush or Open
  }
  std::set<FileNumber> live;
  const auto version = versions_->current();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : version->files[level]) {
      live.insert(f->meta().number);
    }
  }
  for (const auto& name : children) {
    FileNumber number;
    FileType type;
    if (!ParseFileName(name, &number, &type)) {
      continue;
    }
    bool keep = true;
    switch (type) {
      case FileType::kWalFile:
        keep = number >= versions_->log_number();
        break;
      case FileType::kManifestFile:
        keep = number == versions_->manifest_number();
        break;
      case FileType::kTableFile:
        // While running, tables are deleted by TableFile once unreferenced;
        // a table that is not live yet may be a compaction output.
        keep = !at_open || live.count(number) > 0;
        break;
      case FileType::kTempFile:
        keep = !at_open;  // a crash leftover, or a file being written now
        break;
      case FileType::kCurrentFile:
      case FileType::kLockFile:
        keep = true;
        break;
    }
    if (!keep) {
      env_->RemoveFile(dbname_ + "/" + name).IgnoreError();
    }
  }
}

// ---------------------------------------------------------------------------
// Write path
// ---------------------------------------------------------------------------

Status DBImpl::Put(std::string_view key, std::string_view value) {
  return Write(kTypeValue, key, value);
}

Status DBImpl::Delete(std::string_view key) {
  return Write(kTypeDeletion, key, {});
}

Status DBImpl::Write(ValueType type, std::string_view key,
                     std::string_view value) {
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key is larger than kMaxKeySize");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value is larger than kMaxValueSize");
  }
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  Status s = MakeRoomForWrite(lock, /*force=*/false);
  if (!s.ok()) {
    return s;
  }
  const SequenceNumber seq = versions_->last_sequence() + 1;
  if (seq > kMaxSequenceNumber) {
    return Status::InvalidArgument("sequence numbers exhausted");
  }
  s = type == kTypeValue ? log_->AddPut(key, value) : log_->AddDelete(key);
  if (!s.ok()) {
    // The log may end in a partial record now; nothing may follow it.
    bg_error_ = s;
    return s;
  }
  s = mem_->Add(seq, type, key, value);
  if (!s.ok()) {
    // The WAL holds a record the MemTable lacks; stop accepting writes.
    bg_error_ = s;
    return s;
  }
  versions_->SetLastSequence(seq);
  visible_sequence_.store(seq, std::memory_order_release);
  return Status::OK();
}

Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& lock,
                                bool force) {
  while (true) {
    if (!bg_error_.ok()) {
      return bg_error_;
    }
    if (shutting_down_) {
      return ClosedError();
    }
    if (!force && !mem_->ShouldFlush(options_.write_buffer_size)) {
      return Status::OK();
    }
    if (force && mem_->Empty()) {
      return Status::OK();
    }
    if (imm_ != nullptr) {
      bg_cv_.wait(lock);  // the previous MemTable is still being flushed
      continue;
    }
    if (static_cast<int>(versions_->current()->NumFiles(0)) >=
        options_.level0_stop_writes_trigger) {
      bg_cv_.wait(lock);  // Level 0 is full: wait for the compaction
      continue;
    }
    return SwitchMemTable();
  }
}

Status DBImpl::NewLogFile(FileNumber number, Status* old_log_status) {
  *old_log_status = Status::OK();
  const std::string fname = WalFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(fname, &file);
  if (s.ok()) {
    // The new name must survive a power cut before any write in the file
    // can be durable (a file's fsync does not cover its directory entry).
    s = env_->SyncDir(dbname_);
    if (!s.ok()) {
      file->Close().IgnoreError();
      file.reset();
      env_->RemoveFile(fname).IgnoreError();
    }
  }
  if (!s.ok()) {
    return s;
  }
  if (log_file_) {
    // Synced so that Sync() covers the writes of the immutable MemTable too.
    *old_log_status = log_->Sync();
    log_.reset();
    Status close_status = log_file_->Close();
    if (old_log_status->ok()) {
      *old_log_status = close_status;
    }
  }
  log_file_ = std::move(file);
  log_ = std::make_unique<wal::Writer>(log_file_.get(), options_.sync_wal);
  log_number_ = number;
  return Status::OK();
}

Status DBImpl::SwitchMemTable() {
  const FileNumber number = versions_->NewFileNumber();
  Status old_log_status;
  Status s = NewLogFile(number, &old_log_status);
  if (!s.ok()) {
    return s;  // nothing changed; a later write tries again
  }
  mem_->MarkImmutable();
  imm_ = std::move(mem_);
  mem_ = MemTable::Create(icmp_);
  InstallSuperVersion();
  bg_cv_.notify_all();
  if (!old_log_status.ok()) {
    bg_error_ = old_log_status;
  }
  return old_log_status;
}

Status DBImpl::Sync() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  Status s = log_->Sync();
  if (!s.ok()) {
    bg_error_ = s;
  }
  return s;
}

// ---------------------------------------------------------------------------
// Read path
// ---------------------------------------------------------------------------

void DBImpl::InstallSuperVersion() {
  auto sv = std::make_shared<const SuperVersion>(
      SuperVersion{mem_, imm_, versions_->current()});
  std::shared_ptr<const SuperVersion> old;
  {
    std::lock_guard<std::mutex> lock(sv_mutex_);
    old = std::exchange(sv_, std::move(sv));
  }
  // `old` is released here, outside sv_mutex_: dropping the last reference
  // to a Version may delete obsolete table files.
}

std::shared_ptr<const DBImpl::SuperVersion> DBImpl::GetSuperVersion() const {
  std::lock_guard<std::mutex> lock(sv_mutex_);
  return sv_;
}

Status DBImpl::Get(std::string_view key, std::string* value) {
  if (closed_.load(std::memory_order_acquire)) {
    return ClosedError();
  }
  // The sequence is read before the SuperVersion: every write up to it is
  // in that SuperVersion's MemTables or tables.
  const SequenceNumber snapshot =
      visible_sequence_.load(std::memory_order_acquire);
  const auto sv = GetSuperVersion();
  const LookupKey lkey(key, snapshot);
  LookupResult result = sv->mem->Get(lkey, value);
  if (result == LookupResult::kNotPresent && sv->imm) {
    result = sv->imm->Get(lkey, value);
  }
  if (result == LookupResult::kNotPresent) {
    Status s = sv->version->Get(lkey, options_.comparator, value, &result);
    if (!s.ok()) {
      return s;
    }
  }
  if (result == LookupResult::kFound) {
    return Status::OK();
  }
  return Status::NotFound();
}

std::unique_ptr<Iterator> DBImpl::NewInternalIterator(
    std::shared_ptr<const SuperVersion>* pinned) {
  *pinned = GetSuperVersion();
  const SuperVersion& sv = **pinned;
  // Newest source first (the merge breaks ties by recency).
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(sv.mem->NewIterator());
  if (sv.imm) {
    children.push_back(sv.imm->NewIterator());
  }
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : sv.version->files[level]) {
      children.push_back(f->table().NewIterator());
    }
  }
  return NewMergingIterator(&icmp_, std::move(children));
}

std::unique_ptr<Iterator> DBImpl::Scan(std::string_view start_key,
                                       std::string_view end_key) {
  if (closed_.load(std::memory_order_acquire)) {
    return NewErrorIterator(ClosedError());
  }
  const SequenceNumber snapshot =
      visible_sequence_.load(std::memory_order_acquire);
  std::shared_ptr<const SuperVersion> sv;
  auto internal = NewInternalIterator(&sv);
  auto iter = NewDBIterator(std::move(internal), options_.comparator, snapshot,
                            std::string(start_key), std::string(end_key),
                            std::move(sv));
  iter->SeekToFirst();
  return iter;
}

std::unique_ptr<Iterator> DBImpl::NewIterator() {
  if (closed_.load(std::memory_order_acquire)) {
    return NewErrorIterator(ClosedError());
  }
  const SequenceNumber snapshot =
      visible_sequence_.load(std::memory_order_acquire);
  std::shared_ptr<const SuperVersion> sv;
  auto internal = NewInternalIterator(&sv);
  return NewDBIterator(std::move(internal), options_.comparator, snapshot,
                       std::nullopt, std::nullopt, std::move(sv));
}

// ---------------------------------------------------------------------------
// Background work
// ---------------------------------------------------------------------------

bool DBImpl::HasBackgroundWork() const {
  if (imm_ != nullptr || manual_done_ < manual_requested_) {
    return true;
  }
  return static_cast<int>(versions_->current()->NumFiles(0)) >=
         options_.level0_compaction_trigger;
}

void DBImpl::BackgroundThread() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    bg_cv_.wait(lock, [this] {
      return shutting_down_ || (bg_error_.ok() && HasBackgroundWork());
    });
    if (shutting_down_) {
      break;
    }
    if (imm_ != nullptr) {
      BackgroundFlush(lock);  // a flush first: writers may be waiting
    } else {
      BackgroundCompaction(lock);
    }
    bg_cv_.notify_all();
  }
  bg_cv_.notify_all();
}

void DBImpl::BackgroundFlush(std::unique_lock<std::mutex>& lock) {
  const std::shared_ptr<MemTable> imm = imm_;
  const FileNumber number = versions_->NewFileNumber();
  // No switch happens while imm_ is set, so every WAL file before the
  // current one holds only entries of imm (or of tables already written).
  const FileNumber log_number = log_number_;

  lock.unlock();
  std::optional<FileMetaData> meta;
  Status s = lsm::FlushMemTable(*env_, dbname_, options_, *imm, number, &meta);
  lock.lock();

  if (s.ok()) {
    VersionEdit edit;
    if (meta) {
      edit.AddFile(0, std::move(*meta));
    }
    edit.log_number = log_number;
    // On failure the table stays: the manifest may already name it. The
    // next Open deletes it if it does not.
    s = versions_->LogAndApply(&edit);
  }
  if (!s.ok()) {
    bg_error_ = s;
    return;
  }
  imm_.reset();
  ++stats_.flushes;
  InstallSuperVersion();
  RemoveObsoleteFiles(/*at_open=*/false);
}

void DBImpl::BackgroundCompaction(std::unique_lock<std::mutex>& lock) {
  // Every CompactAll request made so far is served by this compaction: it
  // takes all of Level 0 as it is now, and each request flushed first.
  const uint64_t ticket = manual_requested_;
  CompactLevel0(lock, /*force=*/manual_done_ < ticket);
  manual_done_ = ticket;  // also on failure: the waiters see bg_error_
}

void DBImpl::CompactLevel0(std::unique_lock<std::mutex>& lock, bool force) {
  std::optional<CompactionInputs> inputs =
      PickCompaction(*versions_->current(), options_.comparator,
                     options_.level0_compaction_trigger, force);
  if (!inputs) {
    return;
  }

  lock.unlock();
  CompactionResult result;
  Status s = RunCompaction(
      *env_, dbname_, versions_->table_options(), options_.comparator, *inputs,
      options_.target_file_size,
      [this] {
        std::lock_guard<std::mutex> guard(mutex_);
        return versions_->NewFileNumber();
      },
      &result);
  lock.lock();

  if (s.ok()) {
    VersionEdit edit;
    for (const auto& f : inputs->level0) {
      edit.DeleteFile(0, f->meta().number);
    }
    for (const auto& f : inputs->level1) {
      edit.DeleteFile(1, f->meta().number);
    }
    for (auto& out : result.outputs) {
      edit.AddFile(1, std::move(out));
    }
    s = versions_->LogAndApply(&edit);
  }
  if (!s.ok()) {
    bg_error_ = s;
    return;
  }
  // The inputs are deleted once the last reader drops them.
  for (const auto& f : inputs->level0) {
    f->MarkObsolete();
  }
  for (const auto& f : inputs->level1) {
    f->MarkObsolete();
  }
  ++stats_.compactions;
  stats_.compaction_entries_dropped += result.stats.entries_dropped;
  InstallSuperVersion();
  RemoveObsoleteFiles(/*at_open=*/false);
}

// ---------------------------------------------------------------------------
// Maintenance
// ---------------------------------------------------------------------------

Status DBImpl::FlushMemTable() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  Status s = MakeRoomForWrite(lock, /*force=*/true);
  if (!s.ok()) {
    return s;
  }
  bg_cv_.wait(lock, [this] {
    return imm_ == nullptr || !bg_error_.ok() || shutting_down_;
  });
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  return imm_ == nullptr ? Status::OK() : ClosedError();
}

Status DBImpl::CompactAll() {
  Status s = FlushMemTable();
  if (!s.ok()) {
    return s;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  const uint64_t ticket = ++manual_requested_;
  bg_cv_.notify_all();
  bg_cv_.wait(lock, [this, ticket] {
    return manual_done_ >= ticket || !bg_error_.ok() || shutting_down_;
  });
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  return manual_done_ >= ticket ? Status::OK() : ClosedError();
}

EngineStats DBImpl::GetStats() {
  std::lock_guard<std::mutex> lock(mutex_);
  EngineStats stats = stats_;
  const auto version = versions_->current();
  stats.level0_files = version->NumFiles(0);
  stats.level1_files = version->NumFiles(1);
  stats.last_sequence = versions_->last_sequence();
  return stats;
}

Status DBImpl::CheckInvariants() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto version = versions_->current();
  Status s = version->CheckInvariants(options_.comparator);
  if (!s.ok()) {
    return s;
  }
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : version->files[level]) {
      uint64_t size = 0;
      const std::string fname = TableFileName(dbname_, f->meta().number);
      s = env_->GetFileSize(fname, &size);
      if (!s.ok() || size != f->meta().file_size) {
        return Status::Corruption("live table is missing or has the wrong "
                                  "size: " + fname);
      }
    }
  }
  if (versions_->last_sequence() !=
      visible_sequence_.load(std::memory_order_acquire)) {
    return Status::Corruption("published sequence lags the last sequence");
  }
  return Status::OK();
}

Status DBImpl::Close() {
  if (closed_.exchange(true, std::memory_order_acq_rel)) {
    return ClosedError();
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    shutting_down_ = true;
  }
  bg_cv_.notify_all();
  if (bg_thread_.joinable()) {
    bg_thread_.join();
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Status s = bg_error_;
  if (log_) {
    Status ls = log_->Sync();
    log_.reset();
    Status cs = log_file_->Close();
    if (s.ok()) {
      s = ls.ok() ? cs : ls;
    }
    log_file_.reset();
  }
  db_lock_.reset();
  return s;
}

}  // namespace lsm
