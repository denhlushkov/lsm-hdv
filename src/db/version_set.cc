#include "db/version_set.h"

#include <algorithm>
#include <cstdio>
#include <map>

#include "db/filename.h"
#include "wal/log_reader.h"

namespace lsm {

// ---------------------------------------------------------------------------
// TableFile
// ---------------------------------------------------------------------------

Status TableFile::Open(Env* env, const std::string& dbname,
                       const TableOptions& options, LRUCache* cache,
                       const FileMetaData& meta,
                       std::shared_ptr<TableFile>* out) {
  out->reset();
  const std::string fname = TableFileName(dbname, meta.number);
  uint64_t size = 0;
  Status s = env->GetFileSize(fname, &size);
  if (s.is_not_found()) {
    return Status::Corruption("missing table file " + fname);
  }
  if (!s.ok()) {
    return s;
  }
  if (size != meta.file_size) {
    return Status::Corruption("table file has the wrong size: " + fname);
  }
  std::unique_ptr<RandomAccessFile> file;
  s = env->NewRandomAccessFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  std::shared_ptr<Table> table;
  s = Table::Open(options, std::move(file), size, cache, &table);
  if (!s.ok()) {
    return s;
  }
  out->reset(new TableFile(env, fname, meta, std::move(table)));
  return Status::OK();
}

TableFile::~TableFile() {
  if (obsolete_.load(std::memory_order_acquire)) {
    table_.reset();  // close the file first (required on Windows)
    env_->RemoveFile(fname_).IgnoreError();  // leftovers are removed on Open
  }
}

// ---------------------------------------------------------------------------
// Version
// ---------------------------------------------------------------------------

Status TableGet(const Table& table, const LookupKey& key,
                const Comparator* user_comparator, std::string* value,
                LookupResult* result) {
  *result = LookupResult::kNotPresent;
  Status parse_status;
  Status s = table.InternalGet(
      key.internal_key(), [&](std::string_view k, std::string_view v) {
        ParsedInternalKey parsed;
        if (!ParseInternalKey(k, &parsed)) {
          parse_status = Status::Corruption("malformed key in table");
          return;
        }
        if (user_comparator->Compare(parsed.user_key, key.user_key()) != 0) {
          return;
        }
        if (parsed.type == kTypeValue) {
          value->assign(v.data(), v.size());
          *result = LookupResult::kFound;
        } else {
          *result = LookupResult::kDeleted;
        }
      });
  return s.ok() ? parse_status : s;
}

Status Version::Get(const LookupKey& key, const Comparator* ucmp,
                    std::string* value, LookupResult* result) const {
  *result = LookupResult::kNotPresent;
  const std::string_view user_key = key.user_key();
  auto in_range = [&](const TableFile& f) {
    return ucmp->Compare(user_key, f.smallest_user_key()) >= 0 &&
           ucmp->Compare(user_key, f.largest_user_key()) <= 0;
  };
  // Level 0: files may overlap; newest first.
  for (const auto& f : files[0]) {
    if (!in_range(*f)) {
      continue;
    }
    Status s = TableGet(f->table(), key, ucmp, value, result);
    if (!s.ok() || *result != LookupResult::kNotPresent) {
      return s;
    }
  }
  // Level 1: binary search for the one file that may hold the key.
  const auto& l1 = files[1];
  auto it = std::lower_bound(
      l1.begin(), l1.end(), user_key,
      [&](const std::shared_ptr<TableFile>& f, std::string_view k) {
        return ucmp->Compare(f->largest_user_key(), k) < 0;
      });
  if (it != l1.end() && in_range(**it)) {
    return TableGet((*it)->table(), key, ucmp, value, result);
  }
  return Status::OK();
}

Status Version::CheckInvariants(const Comparator* ucmp) const {
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : files[level]) {
      if (ucmp->Compare(f->smallest_user_key(), f->largest_user_key()) > 0) {
        return Status::Corruption("file key range is inverted");
      }
    }
  }
  for (size_t i = 1; i < files[0].size(); ++i) {
    if (files[0][i - 1]->meta().number <= files[0][i]->meta().number) {
      return Status::Corruption("level 0 is not ordered newest first");
    }
  }
  for (size_t i = 1; i < files[1].size(); ++i) {
    if (ucmp->Compare(files[1][i - 1]->largest_user_key(),
                      files[1][i]->smallest_user_key()) >= 0) {
      return Status::Corruption("level 1 files overlap or are unsorted");
    }
  }
  return Status::OK();
}

// ---------------------------------------------------------------------------
// VersionSet
// ---------------------------------------------------------------------------

VersionSet::VersionSet(std::string dbname, Env* env, const Options& options,
                       const InternalKeyComparator* icmp, LRUCache* cache)
    : dbname_(std::move(dbname)),
      env_(env),
      icmp_(icmp),
      cache_(cache),
      table_options_(TableOptions::ForEngine(options, icmp)),
      current_(std::make_shared<Version>()) {}

Status VersionSet::WriteCurrentFile(FileNumber manifest_number) {
  char contents[64];
  std::snprintf(contents, sizeof(contents), "MANIFEST-%06llu\n",
                static_cast<unsigned long long>(manifest_number.value));
  const std::string tmp = TempFileName(dbname_, manifest_number);
  Status s = WriteStringToFile(env_, contents, tmp, /*sync=*/true);
  if (s.ok()) {
    s = env_->RenameFile(tmp, CurrentFileName(dbname_));
  }
  if (s.ok()) {
    s = env_->SyncDir(dbname_);
  }
  if (!s.ok()) {
    env_->RemoveFile(tmp).IgnoreError();
  }
  return s;
}

Status VersionSet::CreateNew() {
  VersionEdit edit;
  edit.comparator_name = icmp_->user_comparator()->Name();
  edit.log_number = FileNumber(0);
  edit.next_file_number = FileNumber(2);
  edit.last_sequence = 0;
  std::string record;
  edit.EncodeTo(&record);

  const FileNumber number(1);
  const std::string fname = ManifestFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  {
    wal::Writer writer(file.get(), /*sync_each_record=*/true);
    s = writer.AddPut("", record);
  }
  if (s.ok()) {
    s = file->Close();
  }
  if (!s.ok()) {
    env_->RemoveFile(fname).IgnoreError();
    return s;
  }
  // On failure the manifest stays: CURRENT may already name it (the rename
  // can succeed before SyncDir fails).
  return WriteCurrentFile(number);
}

Status VersionSet::Recover() {
  std::string current;
  Status s = ReadFileToString(env_, CurrentFileName(dbname_), &current);
  if (!s.ok()) {
    return s;
  }
  FileNumber manifest_number;
  FileType type;
  if (current.empty() || current.back() != '\n' ||
      !ParseFileName(std::string_view(current).substr(0, current.size() - 1),
                     &manifest_number, &type) ||
      type != FileType::kManifestFile) {
    return Status::Corruption("CURRENT file is malformed");
  }

  std::unique_ptr<SequentialFile> file;
  s = env_->NewSequentialFile(ManifestFileName(dbname_, manifest_number), &file);
  if (s.is_not_found()) {
    return Status::Corruption("CURRENT names a missing manifest");
  }
  if (!s.ok()) {
    return s;
  }

  std::optional<FileNumber> log_number;
  std::optional<FileNumber> next_file;
  std::optional<SequenceNumber> last_sequence;
  std::map<uint64_t, FileMetaData> live[kNumLevels];
  wal::Reader reader(file.get());
  wal::Record record;
  while (reader.ReadRecord(&record)) {
    VersionEdit edit;
    if (record.type != wal::RecordType::kPut || !record.key.empty()) {
      return Status::Corruption("manifest record is not a version edit");
    }
    s = edit.DecodeFrom(record.value);
    if (!s.ok()) {
      return s;
    }
    if (edit.comparator_name &&
        *edit.comparator_name != icmp_->user_comparator()->Name()) {
      return Status::InvalidArgument("database was created with comparator " +
                                     *edit.comparator_name);
    }
    if (edit.log_number) log_number = edit.log_number;
    if (edit.next_file_number) next_file = edit.next_file_number;
    if (edit.last_sequence) last_sequence = edit.last_sequence;
    for (const auto& [level, number] : edit.deleted_files) {
      if (live[level].erase(number.value) == 0) {
        return Status::Corruption("manifest deletes a file that is not live");
      }
    }
    for (const auto& [level, meta] : edit.new_files) {
      live[level][meta.number.value] = meta;
    }
  }
  if (!reader.status().ok()) {
    return reader.status();
  }
  if (!log_number || !next_file || !last_sequence) {
    return Status::Corruption("manifest lacks log number, next file number "
                              "or last sequence");
  }

  auto version = std::make_shared<Version>();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& [number, meta] : live[level]) {
      std::shared_ptr<TableFile> table;
      s = TableFile::Open(env_, dbname_, table_options_, cache_, meta, &table);
      if (!s.ok()) {
        return s;
      }
      version->files[level].push_back(std::move(table));
      MarkFileNumberUsed(FileNumber(number));
    }
  }
  std::sort(version->files[0].begin(), version->files[0].end(),
            [](const auto& a, const auto& b) {
              return a->meta().number > b->meta().number;
            });
  std::sort(version->files[1].begin(), version->files[1].end(),
            [&](const auto& a, const auto& b) {
              return icmp_->Compare(a->meta().smallest, b->meta().smallest) < 0;
            });
  s = version->CheckInvariants(icmp_->user_comparator());
  if (!s.ok()) {
    return s;
  }

  current_ = std::move(version);
  log_number_ = *log_number;
  last_sequence_ = *last_sequence;
  manifest_number_ = manifest_number;
  MarkFileNumberUsed(FileNumber(next_file->value - 1));
  MarkFileNumberUsed(manifest_number);
  MarkFileNumberUsed(log_number_);
  return Status::OK();
}

Status VersionSet::Apply(const Version& base, const VersionEdit& edit,
                         std::shared_ptr<Version>* result) {
  auto v = std::make_shared<Version>();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : base.files[level]) {
      if (edit.deleted_files.count({level, f->meta().number}) == 0) {
        v->files[level].push_back(f);
      }
    }
    const size_t expected =
        base.files[level].size() -
        static_cast<size_t>(std::count_if(
            edit.deleted_files.begin(), edit.deleted_files.end(),
            [&](const auto& d) { return d.first == level; }));
    if (v->files[level].size() != expected) {
      return Status::InvalidArgument("edit deletes a file that is not live");
    }
  }
  for (const auto& [level, meta] : edit.new_files) {
    std::shared_ptr<TableFile> table;
    Status s = TableFile::Open(env_, dbname_, table_options_, cache_, meta, &table);
    if (!s.ok()) {
      return s;
    }
    v->files[level].push_back(std::move(table));
  }
  std::sort(v->files[0].begin(), v->files[0].end(),
            [](const auto& a, const auto& b) {
              return a->meta().number > b->meta().number;
            });
  std::sort(v->files[1].begin(), v->files[1].end(),
            [&](const auto& a, const auto& b) {
              return icmp_->Compare(a->meta().smallest, b->meta().smallest) < 0;
            });
  Status s = v->CheckInvariants(icmp_->user_comparator());
  if (!s.ok()) {
    return s;
  }
  *result = std::move(v);
  return Status::OK();
}

Status VersionSet::StartNewManifest() {
  const FileNumber number = NewFileNumber();
  const std::string fname = ManifestFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  auto writer = std::make_unique<wal::Writer>(file.get(),
                                              /*sync_each_record=*/true);
  // The first record is a snapshot of the whole state.
  VersionEdit snapshot;
  snapshot.comparator_name = icmp_->user_comparator()->Name();
  snapshot.log_number = log_number_;
  snapshot.next_file_number = FileNumber(next_file_number_);
  snapshot.last_sequence = last_sequence_;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : current_->files[level]) {
      snapshot.AddFile(level, f->meta());
    }
  }
  std::string record;
  snapshot.EncodeTo(&record);
  s = writer->AddPut("", record);
  if (!s.ok()) {
    writer.reset();
    file.reset();
    env_->RemoveFile(fname).IgnoreError();
    return s;
  }
  s = WriteCurrentFile(number);
  if (!s.ok()) {
    // The manifest stays: CURRENT may already name it (the rename can
    // succeed before SyncDir fails). It holds a complete snapshot; the next
    // LogAndApply starts another manifest, and Open removes the manifests
    // that CURRENT does not name.
    return s;
  }
  manifest_file_ = std::move(file);
  manifest_log_ = std::move(writer);
  manifest_number_ = number;
  return Status::OK();
}

Status VersionSet::LogAndApply(VersionEdit* edit) {
  if (!edit->log_number) {
    edit->log_number = log_number_;
  }
  for (const auto& [level, meta] : edit->new_files) {
    MarkFileNumberUsed(meta.number);
  }
  std::shared_ptr<Version> v;
  Status s = Apply(*current_, *edit, &v);
  if (!s.ok()) {
    return s;
  }
  if (!manifest_log_) {
    s = StartNewManifest();
    if (!s.ok()) {
      return s;
    }
  }
  edit->next_file_number = FileNumber(next_file_number_);
  edit->last_sequence = last_sequence_;
  std::string record;
  edit->EncodeTo(&record);
  s = manifest_log_->AddPut("", record);
  if (!s.ok()) {
    // The manifest may now end in a partial record; start a new one next
    // time instead of appending after it.
    manifest_log_.reset();
    manifest_file_.reset();
    return s;
  }
  current_ = std::move(v);
  log_number_ = *edit->log_number;
  return Status::OK();
}

}  // namespace lsm
