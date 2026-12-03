// File systems for fault injection (design doc 6.1, level L5).
//
//  * FaultInjectionEnv wraps another Env and can fail every kind of call:
//    opening files, reads on both kinds of file, Append (also as a partial
//    write on a full disk), Flush, Sync, Close, and the directory
//    operations. Every failable call is counted, so a test can fail call k
//    for k = 1, 2, ... until a run completes without a fault. A read hook
//    can hold a read, e.g. to keep a compaction from finishing.
//  * PowerCutEnv wraps another Env and remembers what a power cut would
//    leave: each file's contents at its last Sync, and each directory's
//    entries at its last SyncDir. DurableImage() is that state; a test
//    restores it into a fresh MemEnv and recovers from it.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm::test {

// ===========================================================================
// FaultInjectionEnv
// ===========================================================================

enum class FaultOp {
  kOpenRead,     // NewSequentialFile, NewRandomAccessFile
  kOpenWrite,    // NewWritableFile, NewAppendableFile
  kRead,         // SequentialFile::Read/Skip, RandomAccessFile::Read
  kAppend,
  kFlush,
  kSync,
  kClose,
  kRename,
  kRemove,
  kGetFileSize,
  kGetChildren,
  kCreateDir,
  kSyncDir,
  kLock,
};

class FaultInjectionEnv final : public Env {
 public:
  explicit FaultInjectionEnv(Env* target) : target_(target) {}

  // --- Counter loop ---------------------------------------------------------
  // Restarts the call counter; the k-th failable call from now on (1-based)
  // fails once with IOError. k = 0 disables it.
  void FailNthCall(uint64_t k) {
    std::lock_guard<std::mutex> l(mu_);
    calls_ = 0;
    fail_at_ = k;
    injected_ = false;
  }
  uint64_t calls() const {
    std::lock_guard<std::mutex> l(mu_);
    return calls_;
  }
  bool fault_injected() const {
    std::lock_guard<std::mutex> l(mu_);
    return injected_;
  }

  // --- Persistent faults ----------------------------------------------------
  // Every call of this kind fails (for files matching the suffix filter).
  void SetFailing(FaultOp op, bool fail) {
    std::lock_guard<std::mutex> l(mu_);
    if (fail) {
      failing_.insert(op);
    } else {
      failing_.erase(op);
    }
  }
  void SetFailSync(bool fail) { SetFailing(FaultOp::kSync, fail); }
  // Disk full: once `bytes` more have been appended, Append writes the part
  // that still fits and fails with an ENOSPC-like IOError. -1 = unlimited.
  void SetWriteBudget(int64_t bytes) { write_budget_.store(bytes); }
  // RandomAccessFile::Read returns only half of the requested bytes.
  void SetShortReads(bool on) { short_reads_.store(on); }
  // Called with the file name and offset before every RandomAccessFile
  // read; it may block, e.g. to hold a compaction. Set before use.
  void SetReadHook(std::function<void(const std::string&, uint64_t)> hook) {
    read_hook_ = std::move(hook);
  }
  // Only files whose name ends with this suffix are affected ("" = all).
  void SetFaultSuffix(std::string suffix) {
    std::lock_guard<std::mutex> l(mu_);
    fault_suffix_ = std::move(suffix);
  }
  void ClearFaults() {
    FailNthCall(0);
    std::lock_guard<std::mutex> l(mu_);
    failing_.clear();
    fault_suffix_.clear();
    write_budget_.store(-1);
    short_reads_.store(false);
  }

  // --- Observation ----------------------------------------------------------
  uint64_t sync_calls() const { return sync_calls_.load(); }
  uint64_t random_reads() const { return random_reads_.load(); }
  void ResetCounters() {
    sync_calls_ = 0;
    random_reads_ = 0;
  }

  // Counts the call and decides whether it fails. Public for the file
  // wrappers below.
  Status MaybeFail(FaultOp op, const std::string& fname) {
    std::lock_guard<std::mutex> l(mu_);
    ++calls_;
    if (fail_at_ != 0 && calls_ == fail_at_) {
      injected_ = true;
      return Status::IOError(fname + ": injected fault (call " +
                             std::to_string(calls_) + ")");
    }
    if (failing_.count(op) > 0 && AffectsLocked(fname)) {
      injected_ = true;
      return Status::IOError(fname + ": injected fault");
    }
    return Status::OK();
  }
  bool Affects(const std::string& fname) const {
    std::lock_guard<std::mutex> l(mu_);
    return AffectsLocked(fname);
  }

  // --- Env ------------------------------------------------------------------
  Status NewSequentialFile(const std::string& f,
                           std::unique_ptr<SequentialFile>* r) override;
  Status NewRandomAccessFile(const std::string& f,
                             std::unique_ptr<RandomAccessFile>* r) override;
  Status NewWritableFile(const std::string& f,
                         std::unique_ptr<WritableFile>* r) override;
  Status NewAppendableFile(const std::string& f,
                           std::unique_ptr<WritableFile>* r) override;
  bool FileExists(const std::string& f) override {
    return target_->FileExists(f);
  }
  Status GetChildren(const std::string& d,
                     std::vector<std::string>* r) override {
    Status s = MaybeFail(FaultOp::kGetChildren, d);
    return s.ok() ? target_->GetChildren(d, r) : s;
  }
  Status RemoveFile(const std::string& f) override {
    Status s = MaybeFail(FaultOp::kRemove, f);
    return s.ok() ? target_->RemoveFile(f) : s;
  }
  Status CreateDir(const std::string& d) override {
    Status s = MaybeFail(FaultOp::kCreateDir, d);
    return s.ok() ? target_->CreateDir(d) : s;
  }
  Status GetFileSize(const std::string& f, uint64_t* size) override {
    Status s = MaybeFail(FaultOp::kGetFileSize, f);
    return s.ok() ? target_->GetFileSize(f, size) : s;
  }
  Status RenameFile(const std::string& src, const std::string& t) override {
    Status s = MaybeFail(FaultOp::kRename, t);
    return s.ok() ? target_->RenameFile(src, t) : s;
  }
  Status SyncDir(const std::string& d) override {
    Status s = MaybeFail(FaultOp::kSyncDir, d);
    return s.ok() ? target_->SyncDir(d) : s;
  }
  Status LockFile(const std::string& f,
                  std::unique_ptr<FileLock>* lock) override {
    Status s = MaybeFail(FaultOp::kLock, f);
    return s.ok() ? target_->LockFile(f, lock) : s;
  }

 private:
  friend class FaultyWritableFile;
  friend class FaultyRandomAccessFile;

  bool AffectsLocked(const std::string& fname) const {
    return fault_suffix_.empty() || fname.ends_with(fault_suffix_);
  }

  Env* const target_;
  mutable std::mutex mu_;
  uint64_t calls_ = 0;
  uint64_t fail_at_ = 0;
  bool injected_ = false;
  std::set<FaultOp> failing_;
  std::string fault_suffix_;
  std::atomic<int64_t> write_budget_{-1};
  std::atomic<bool> short_reads_{false};
  std::atomic<uint64_t> sync_calls_{0};
  std::atomic<uint64_t> random_reads_{0};
  std::function<void(const std::string&, uint64_t)> read_hook_;
};

class FaultySequentialFile final : public SequentialFile {
 public:
  FaultySequentialFile(FaultInjectionEnv* env, std::string fname,
                       std::unique_ptr<SequentialFile> base)
      : env_(env), fname_(std::move(fname)), base_(std::move(base)) {}
  Status Read(size_t n, std::string_view* result, char* scratch) override {
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    if (!s.ok()) {
      *result = {};
      return s;
    }
    return base_->Read(n, result, scratch);
  }
  Status Skip(uint64_t n) override {
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    return s.ok() ? base_->Skip(n) : s;
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<SequentialFile> base_;
};

class FaultyRandomAccessFile final : public RandomAccessFile {
 public:
  FaultyRandomAccessFile(FaultInjectionEnv* env, std::string fname,
                         std::unique_ptr<RandomAccessFile> base)
      : env_(env), fname_(std::move(fname)), base_(std::move(base)) {}
  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    env_->random_reads_.fetch_add(1);
    if (env_->read_hook_) {
      env_->read_hook_(fname_, offset);
    }
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    if (!s.ok()) {
      *result = {};
      return s;
    }
    if (env_->short_reads_.load() && env_->Affects(fname_) && n > 1) {
      n /= 2;
    }
    return base_->Read(offset, n, result, scratch);
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<RandomAccessFile> base_;
};

class FaultyWritableFile final : public WritableFile {
 public:
  FaultyWritableFile(FaultInjectionEnv* env, std::string fname,
                     std::unique_ptr<WritableFile> base)
      : env_(env), fname_(std::move(fname)), base_(std::move(base)) {}

  Status Append(std::string_view data) override {
    Status s = env_->MaybeFail(FaultOp::kAppend, fname_);
    if (!s.ok()) {
      return s;
    }
    if (env_->Affects(fname_)) {
      const int64_t budget = env_->write_budget_.load();
      if (budget >= 0 && static_cast<int64_t>(data.size()) > budget) {
        // Partial write, then "No space left on device". The part is
        // flushed so it is visible on every Env (stdio buffers otherwise).
        base_->Append(data.substr(0, static_cast<size_t>(budget)))
            .IgnoreError();
        base_->Flush().IgnoreError();
        env_->write_budget_.store(0);
        return Status::IOError("No space left on device (ENOSPC)");
      }
      if (budget >= 0) {
        env_->write_budget_.fetch_sub(static_cast<int64_t>(data.size()));
      }
    }
    return base_->Append(data);
  }
  Status Flush() override {
    Status s = env_->MaybeFail(FaultOp::kFlush, fname_);
    return s.ok() ? base_->Flush() : s;
  }
  Status Sync() override {
    env_->sync_calls_.fetch_add(1);
    Status s = env_->MaybeFail(FaultOp::kSync, fname_);
    return s.ok() ? base_->Sync() : s;
  }
  Status Close() override {
    Status s = env_->MaybeFail(FaultOp::kClose, fname_);
    // A failed close still releases the file, as close(2) does.
    Status base_status = base_->Close();
    return s.ok() ? base_status : s;
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<WritableFile> base_;
};

inline Status FaultInjectionEnv::NewSequentialFile(
    const std::string& f, std::unique_ptr<SequentialFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenRead, f);
  std::unique_ptr<SequentialFile> base;
  if (s.ok()) {
    s = target_->NewSequentialFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultySequentialFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewRandomAccessFile(
    const std::string& f, std::unique_ptr<RandomAccessFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenRead, f);
  std::unique_ptr<RandomAccessFile> base;
  if (s.ok()) {
    s = target_->NewRandomAccessFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyRandomAccessFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewWritableFile(
    const std::string& f, std::unique_ptr<WritableFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenWrite, f);
  std::unique_ptr<WritableFile> base;
  if (s.ok()) {
    s = target_->NewWritableFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyWritableFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewAppendableFile(
    const std::string& f, std::unique_ptr<WritableFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenWrite, f);
  std::unique_ptr<WritableFile> base;
  if (s.ok()) {
    s = target_->NewAppendableFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyWritableFile>(this, f, std::move(base));
  }
  return s;
}

// ===========================================================================
// PowerCutEnv
// ===========================================================================

// Model: a file is an inode with its contents at the last Sync; a directory
// is a map from name to inode, made durable by SyncDir. Directories
// themselves are durable once created (a simplification). Contents written
// after the last Sync, and names created, renamed or removed after the last
// SyncDir, are lost by a power cut.
class PowerCutEnv final : public Env {
 public:
  using Image = std::map<std::string, std::string>;  // path -> contents

  explicit PowerCutEnv(Env* target) : target_(target) {}

  // What a power cut now would leave on disk.
  Image DurableImage() const {
    std::lock_guard<std::mutex> l(mu_);
    return DurableImageLocked();
  }

  // Calls before mutating operation n (1-based) take the image a power cut
  // at that moment would leave; see crash_image().
  void SetCrashPoint(uint64_t n) {
    std::lock_guard<std::mutex> l(mu_);
    crash_point_ = n;
    crash_image_.reset();
  }
  std::optional<Image> crash_image() const {
    std::lock_guard<std::mutex> l(mu_);
    return crash_image_;
  }
  uint64_t mutating_ops() const {
    std::lock_guard<std::mutex> l(mu_);
    return ops_;
  }

  // Writes an image into env, creating the directories.
  static Status Restore(const Image& image, Env* env) {
    for (const auto& [path, contents] : image) {
      Status s = env->CreateDir(DirName(path));
      if (s.ok()) {
        s = WriteStringToFile(env, contents, path, /*sync=*/true);
      }
      if (!s.ok()) {
        return s;
      }
    }
    return Status::OK();
  }

  // Bookkeeping hooks of the writable file wrapper.
  void BeforeMutation() {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
  }
  void Synced(uint64_t inode, const std::string& contents) {
    std::lock_guard<std::mutex> l(mu_);
    synced_[inode] = contents;
  }

  Status NewSequentialFile(const std::string& f,
                           std::unique_ptr<SequentialFile>* r) override {
    return target_->NewSequentialFile(f, r);
  }
  Status NewRandomAccessFile(const std::string& f,
                             std::unique_ptr<RandomAccessFile>* r) override {
    return target_->NewRandomAccessFile(f, r);
  }
  Status NewWritableFile(const std::string& f,
                         std::unique_ptr<WritableFile>* r) override;
  Status NewAppendableFile(const std::string& f,
                           std::unique_ptr<WritableFile>* r) override;
  bool FileExists(const std::string& f) override {
    return target_->FileExists(f);
  }
  Status GetChildren(const std::string& d,
                     std::vector<std::string>* r) override {
    return target_->GetChildren(d, r);
  }
  Status RemoveFile(const std::string& f) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->RemoveFile(f);
    if (s.ok()) {
      names_.erase(f);
    }
    return s;
  }
  Status CreateDir(const std::string& d) override {
    return target_->CreateDir(d);
  }
  Status GetFileSize(const std::string& f, uint64_t* size) override {
    return target_->GetFileSize(f, size);
  }
  Status RenameFile(const std::string& src, const std::string& t) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->RenameFile(src, t);
    if (s.ok()) {
      auto it = names_.find(src);
      if (it != names_.end()) {
        names_[t] = it->second;
        names_.erase(src);
      }
    }
    return s;
  }
  Status SyncDir(const std::string& d) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->SyncDir(d);
    if (s.ok()) {
      auto& entries = durable_[d];
      entries.clear();
      for (const auto& [path, inode] : names_) {
        if (DirName(path) == d) {
          entries[path.substr(d.size() + 1)] = inode;
        }
      }
    }
    return s;
  }
  Status LockFile(const std::string& f,
                  std::unique_ptr<FileLock>* lock) override {
    return target_->LockFile(f, lock);
  }

 private:
  void BeforeMutationLocked() {
    ++ops_;
    if (ops_ == crash_point_) {
      crash_image_ = DurableImageLocked();
    }
  }
  Image DurableImageLocked() const {
    Image image;
    for (const auto& [dir, entries] : durable_) {
      for (const auto& [name, inode] : entries) {
        auto it = synced_.find(inode);
        image[dir + "/" + name] = it == synced_.end() ? "" : it->second;
      }
    }
    return image;
  }
  uint64_t NewInodeLocked(const std::string& path) {
    const uint64_t inode = next_inode_++;
    names_[path] = inode;
    return inode;
  }

  Env* const target_;
  mutable std::mutex mu_;
  std::map<std::string, uint64_t> names_;  // current namespace
  std::map<std::string, std::map<std::string, uint64_t>> durable_;
  std::map<uint64_t, std::string> synced_;
  uint64_t next_inode_ = 1;
  uint64_t ops_ = 0;
  uint64_t crash_point_ = 0;
  std::optional<Image> crash_image_;
};

class PowerCutWritableFile final : public WritableFile {
 public:
  PowerCutWritableFile(PowerCutEnv* env, uint64_t inode, std::string initial,
                       std::unique_ptr<WritableFile> base)
      : env_(env),
        inode_(inode),
        written_(std::move(initial)),
        base_(std::move(base)) {}
  Status Append(std::string_view data) override {
    env_->BeforeMutation();
    Status s = base_->Append(data);
    if (s.ok()) {
      written_.append(data.data(), data.size());
    }
    return s;
  }
  Status Flush() override { return base_->Flush(); }
  Status Sync() override {
    env_->BeforeMutation();
    Status s = base_->Sync();
    if (s.ok()) {
      env_->Synced(inode_, written_);
    }
    return s;
  }
  Status Close() override { return base_->Close(); }

 private:
  PowerCutEnv* env_;
  const uint64_t inode_;
  std::string written_;
  std::unique_ptr<WritableFile> base_;
};

inline Status PowerCutEnv::NewWritableFile(const std::string& f,
                                           std::unique_ptr<WritableFile>* r) {
  std::lock_guard<std::mutex> l(mu_);
  BeforeMutationLocked();
  std::unique_ptr<WritableFile> base;
  Status s = target_->NewWritableFile(f, &base);
  if (s.ok()) {
    const uint64_t inode = NewInodeLocked(f);
    synced_[inode] = "";
    *r = std::make_unique<PowerCutWritableFile>(this, inode, "",
                                                std::move(base));
  }
  return s;
}

inline Status PowerCutEnv::NewAppendableFile(const std::string& f,
                                             std::unique_ptr<WritableFile>* r) {
  std::string existing;
  if (target_->FileExists(f)) {
    Status s = ReadFileToString(target_, f, &existing);
    if (!s.ok()) {
      return s;
    }
  }
  std::lock_guard<std::mutex> l(mu_);
  BeforeMutationLocked();
  std::unique_ptr<WritableFile> base;
  Status s = target_->NewAppendableFile(f, &base);
  if (s.ok()) {
    auto it = names_.find(f);
    const uint64_t inode = it != names_.end() ? it->second : NewInodeLocked(f);
    *r = std::make_unique<PowerCutWritableFile>(this, inode,
                                                std::move(existing),
                                                std::move(base));
  }
  return s;
}

}  // namespace lsm::test
