// StorageEngine end to end (design doc sections 5, 6.2 and 9.3): the API
// and its errors, recovery, D-01 against std::map after every operation,
// a crash at every point of a workload on a file system that keeps only
// synced data, every failed file-system call in turn, and the 16-thread mix
// of S-02.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "db/dbformat.h"
#include "db/filename.h"
#include "db/version_edit.h"
#include "fault_env.h"
#include "lsm/db.h"
#include "test_util.h"
#include "util/random.h"
#include "wal/log_format.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using KVMap = std::map<std::string, std::string>;
using FileImage = std::map<std::string, std::string>;  // name -> contents

constexpr const char* kDb = "/db";

// The value, "NOT_FOUND", or "ERROR: <status>".
std::string GetString(StorageEngine* db, std::string_view key) {
  std::string value;
  const Status s = db->Get(key, &value);
  if (s.is_not_found()) {
    return "NOT_FOUND";
  }
  if (!s.ok()) {
    return "ERROR: " + s.to_string();
  }
  return value;
}

std::string Expected(const KVMap& model, const std::string& key) {
  const auto it = model.find(key);
  return it == model.end() ? "NOT_FOUND" : it->second;
}

// Entries from the iterator's current position to its end.
KVMap Collect(Iterator* it) {
  KVMap out;
  for (; it->Valid(); it->Next()) {
    EXPECT_TRUE(out.emplace(std::string(it->key()), std::string(it->value())).second)
        << "key returned twice: " << it->key();
  }
  EXPECT_OK(it->status());
  return out;
}

KVMap ScanAll(StorageEngine* db) {
  auto it = db->NewIterator();
  it->SeekToFirst();
  return Collect(it.get());
}

KVMap ScanRange(StorageEngine* db, std::string_view start, std::string_view end) {
  auto it = db->Scan(start, end);
  return Collect(it.get());
}

KVMap ModelRange(const KVMap& model, const std::string& start,
                 const std::string& end) {
  if (end <= start) {
    return {};
  }
  return KVMap(model.lower_bound(start), model.lower_bound(end));
}

FileImage SaveFiles(Env* env, const std::string& dir) {
  FileImage files;
  for (const auto& name : test::ListDir(env, dir)) {
    EXPECT_OK(ReadFileToString(env, dir + "/" + name, &files[name]));
  }
  return files;
}

void LoadFiles(Env* env, const std::string& dir, const FileImage& files) {
  ASSERT_OK(env->CreateDir(dir));
  for (const auto& [name, contents] : files) {
    ASSERT_OK(WriteStringToFile(env, contents, dir + "/" + name, false));
  }
}

std::string NewestLog(Env* env) {
  std::string newest;
  for (const auto& name : test::ListDir(env, kDb)) {
    if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
      newest = name;  // sorted, and numbers are zero padded
    }
  }
  return std::string(kDb) + "/" + newest;
}

class EngineTest : public ::testing::Test {
 protected:
  EngineTest() : env_(NewMemEnv()), fault_(env_.get()) {
    options_.env = env_.get();
    options_.write_buffer_size = 64 * 1024;
  }

  Status TryOpen() {
    db_.reset();
    return StorageEngine::Open(kDb, options_, &db_);
  }
  void Open() { ASSERT_OK(TryOpen()); }
  void Reopen() {
    if (db_) {
      ASSERT_OK(db_->Close());
    }
    Open();
  }
  std::string Get(std::string_view key) { return GetString(db_.get(), key); }
  std::vector<std::string> Files() { return test::ListDir(env_.get(), kDb); }
  int CountFiles(FileType wanted) {
    int n = 0;
    for (const auto& name : Files()) {
      FileNumber number;
      FileType type;
      if (ParseFileName(name, &number, &type) && type == wanted) {
        ++n;
      }
    }
    return n;
  }

  std::unique_ptr<Env> env_;  // declared first: destroyed after db_
  test::FaultInjectionEnv fault_;  // over env_; used when options_.env is set to it
  Options options_;
  std::unique_ptr<StorageEngine> db_;
};

// ===================================================================== API

TEST_F(EngineTest, PutGetDelete) {
  Open();
  ASSERT_OK(db_->Put("k1", "v1"));
  EXPECT_EQ(Get("k1"), "v1");
  ASSERT_OK(db_->Put("k1", "v2"));
  EXPECT_EQ(Get("k1"), "v2");
  ASSERT_OK(db_->Delete("k1"));
  EXPECT_EQ(Get("k1"), "NOT_FOUND");
  EXPECT_EQ(Get("never"), "NOT_FOUND");
  ASSERT_OK(db_->Delete("never"));  // deleting a missing key is not an error
  EXPECT_EQ(Get("never"), "NOT_FOUND");
  ASSERT_OK(db_->Put("k1", "v3"));  // a put after a delete
  EXPECT_EQ(Get("k1"), "v3");
}

TEST_F(EngineTest, EmptyAndBinaryKeysAndValues) {
  Open();
  const std::string binary_key("\0k\xff", 3);
  const std::string binary_value("\0\x01\x80\xff", 4);
  ASSERT_OK(db_->Put("", "empty key"));
  ASSERT_OK(db_->Put("empty value", ""));
  ASSERT_OK(db_->Put(binary_key, binary_value));
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(Get(""), "empty key");
    EXPECT_EQ(Get("empty value"), "");
    EXPECT_EQ(Get(binary_key), binary_value);
    EXPECT_EQ(Get(std::string("\0k", 2)), "NOT_FOUND");  // a prefix
    ASSERT_OK(db_->CompactAll());  // the same from Level 1
  }
  EXPECT_EQ(ScanAll(db_.get()).size(), 3u);
}

TEST_F(EngineTest, SizeLimitsAreInvalidArgumentAndNotSticky) {
  Open();
  const std::string max_key(kMaxKeySize, 'k');
  ASSERT_OK(db_->Put(max_key, "v"));
  EXPECT_TRUE(db_->Put(max_key + "k", "v").is_invalid_argument());
  EXPECT_TRUE(db_->Delete(max_key + "k").is_invalid_argument());
  EXPECT_TRUE(db_->Put("k", std::string(kMaxValueSize + 1, 'v')).is_invalid_argument());
  // A large value, larger than the write buffer.
  const std::string big(1 << 20, 'b');
  ASSERT_OK(db_->Put("big", big));
  ASSERT_OK(db_->Put("after", "ok"));
  Reopen();
  EXPECT_EQ(Get(max_key), "v");
  EXPECT_EQ(Get("big"), big);
  EXPECT_EQ(Get("after"), "ok");
}

// One read path over the MemTable, a Level-0 table and Level 1.
TEST_F(EngineTest, ReadsMergeEverySource) {
  Open();
  ASSERT_OK(db_->Put("a", "a1"));
  ASSERT_OK(db_->Put("b", "b1"));
  ASSERT_OK(db_->Put("c", "c1"));
  ASSERT_OK(db_->CompactAll());  // Level 1
  ASSERT_OK(db_->Put("b", "b2"));
  ASSERT_OK(db_->Put("d", "d2"));
  ASSERT_OK(db_->FlushMemTable());  // Level 0
  ASSERT_OK(db_->Put("c", "c3"));
  ASSERT_OK(db_->Delete("a"));  // MemTable
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.level0_files, 1u);
  EXPECT_EQ(stats.level1_files, 1u);
  EXPECT_EQ(stats.flushes, 2u);
  EXPECT_EQ(stats.compactions, 1u);
  EXPECT_EQ(stats.last_sequence, 7u);

  EXPECT_EQ(Get("a"), "NOT_FOUND");
  EXPECT_EQ(Get("b"), "b2");
  EXPECT_EQ(Get("c"), "c3");
  EXPECT_EQ(Get("d"), "d2");
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"b", "b2"}, {"c", "c3"}, {"d", "d2"}}));
  ASSERT_OK(db_->CheckInvariants());
}

// ================================================================ Recovery

TEST_F(EngineTest, ReopenReplaysTheWal) {
  Open();
  KVMap model;
  for (int i = 0; i < 100; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i), "v" + std::to_string(i)));
    model[test::NumberKey(i)] = "v" + std::to_string(i);
  }
  ASSERT_OK(db_->Delete(test::NumberKey(7)));
  model.erase(test::NumberKey(7));
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model);
  EXPECT_EQ(db_->GetStats().last_sequence, 101u);
  // Recovery flushed the replayed entries; the new WAL starts empty.
  EXPECT_EQ(db_->GetStats().level0_files, 1u);
  EXPECT_EQ(CountFiles(FileType::kWalFile), 1);
}

TEST_F(EngineTest, SequenceNumbersContinueAcrossReopen) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  Reopen();
  ASSERT_OK(db_->Put("a", "2"));  // must shadow the recovered version
  EXPECT_EQ(Get("a"), "2");
  Reopen();
  EXPECT_EQ(Get("a"), "2");
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Put("a", "3"));
  Reopen();
  EXPECT_EQ(Get("a"), "3");
  EXPECT_EQ(db_->GetStats().last_sequence, 3u);
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(Get("a"), "3");
}

TEST_F(EngineTest, CloseWithoutFlushKeepsEveryWrite) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 100;
  options_.level0_stop_writes_trigger = 101;
  Open();
  KVMap model;
  Random rnd(5);
  for (int i = 0; i < 500; ++i) {
    const std::string key = test::NumberKey(rnd.Uniform(100));
    model[key] = test::RandomString(&rnd, 40);
    ASSERT_OK(db_->Put(key, model[key]));
  }
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
}

// A log written with a large write buffer is replayed with a small one:
// recovery flushes a table each time the MemTable fills.
TEST_F(EngineTest, RecoveryFlushesALargeLogIntoSeveralTables) {
  options_.write_buffer_size = 4 << 20;
  Open();
  KVMap model;
  for (int i = 0; i < 3000; ++i) {
    model[test::NumberKey(i)] = std::string(100, static_cast<char>('a' + i % 26));
    ASSERT_OK(db_->Put(test::NumberKey(i), model[test::NumberKey(i)]));
  }
  ASSERT_OK(db_->Close());
  options_.write_buffer_size = 32 * 1024;
  options_.level0_compaction_trigger = 100;
  options_.level0_stop_writes_trigger = 101;
  Open();
  EXPECT_GE(db_->GetStats().level0_files, 5u);
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
  // Every record went into exactly one table: merging them drops nothing.
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped, 0u);
  EXPECT_EQ(ScanAll(db_.get()), model);
}

// The tombstone must survive the flush into Level 0 (it hides the value in
// Level 1); only the compaction into the last level drops both.
TEST_F(EngineTest, TombstoneIsDroppedOnlyAtTheLastLevel) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->Put("other", "o"));
  ASSERT_OK(db_->CompactAll());
  ASSERT_OK(db_->Delete("k"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().level0_files, 1u);
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  Reopen();
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  const uint64_t dropped_before = db_->GetStats().compaction_entries_dropped;
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped - dropped_before, 2u);
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"other", "o"}}));
}

TEST_F(EngineTest, ObsoleteFilesAreDeleted) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 4;
  Open();
  for (int i = 0; i < 2000; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i % 300), std::string(30, 'x')));
  }
  ASSERT_OK(db_->CompactAll());
  const EngineStats stats = db_->GetStats();
  EXPECT_GT(stats.compactions, 3u);
  EXPECT_EQ(CountFiles(FileType::kTableFile), static_cast<int>(stats.level1_files));
  EXPECT_EQ(CountFiles(FileType::kWalFile), 1);
  EXPECT_EQ(CountFiles(FileType::kManifestFile), 1);
  EXPECT_EQ(CountFiles(FileType::kTempFile), 0);
}

TEST_F(EngineTest, LeftoversOfACrashAreRemovedAtOpen) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  // A table no manifest names, and a temporary file.
  ASSERT_OK(WriteStringToFile(env_.get(), "junk", std::string(kDb) + "/000999.sst", false));
  ASSERT_OK(WriteStringToFile(env_.get(), "junk", std::string(kDb) + "/001000.tmp", false));
  Open();
  for (const auto& name : Files()) {
    EXPECT_NE(name, "000999.sst");
    EXPECT_NE(name, "001000.tmp");
  }
  EXPECT_EQ(Get("a"), "1");
  // Numbers found on disk are never reused.
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->FlushMemTable());
  int above = 0;
  for (const auto& name : Files()) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == FileType::kTableFile &&
        number > FileNumber(1000)) {
      ++above;
    }
  }
  EXPECT_EQ(above, 1);
}

TEST_F(EngineTest, DamagedWalRecordFailsOpenAndChangesNothing) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->Put("c", "3"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string log = NewestLog(env_.get());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), log, &contents));
  contents[wal::kFileHeaderSize + 20] ^= 0x10;  // inside the second record
  ASSERT_OK(WriteStringToFile(env_.get(), contents, log, false));
  const FileImage before = SaveFiles(env_.get(), kDb);

  const Status s = TryOpen();
  EXPECT_TRUE(s.is_corruption()) << s.to_string();
  EXPECT_NE(s.message().find(".log"), std::string::npos) << s.to_string();
  EXPECT_EQ(db_, nullptr);
  EXPECT_EQ(SaveFiles(env_.get(), kDb), before);
}

// Cut the WAL at every byte (a crash while writing): recovery returns the
// complete records before the cut, and a write after the recovery survives
// the next one (it goes to a new WAL, not after the torn record).
TEST_F(EngineTest, TornWalTailIsRecoveredAndLaterWritesSurvive) {
  const std::vector<std::pair<std::string, std::string>> writes = {
      {"a", "1"}, {"bb", "22"}, {"ccc", "333"}};
  Open();
  for (const auto& [k, v] : writes) {
    ASSERT_OK(db_->Put(k, v));
  }
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string log = NewestLog(env_.get());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), log, &contents));
  const FileImage saved = SaveFiles(env_.get(), kDb);
  std::vector<size_t> ends;
  size_t end = wal::kFileHeaderSize;
  for (const auto& [k, v] : writes) {
    end += wal::kHeaderSize + k.size() + v.size();
    ends.push_back(end);
  }
  ASSERT_EQ(ends.back(), contents.size());

  for (size_t cut = 0; cut <= contents.size(); ++cut) {
    db_.reset();
    env_ = NewMemEnv();
    options_.env = env_.get();
    LoadFiles(env_.get(), kDb, saved);
    ASSERT_OK(WriteStringToFile(env_.get(), contents.substr(0, cut), log, false));
    Open();
    KVMap expected;
    for (size_t i = 0; i < writes.size(); ++i) {
      if (ends[i] <= cut) {
        expected.insert(writes[i]);
      }
    }
    ASSERT_EQ(ScanAll(db_.get()), expected) << "cut " << cut;
    ASSERT_OK(db_->Put("later", "x"));
    Reopen();
    expected["later"] = "x";
    ASSERT_EQ(ScanAll(db_.get()), expected) << "cut " << cut;
  }
}

// A damaged data block fails the reads that need it, with Corruption from
// Get and from the iterator's status, not with wrong data or a scan that
// just ends. Reads that do not touch the table, and writes, go on.
TEST_F(EngineTest, DamagedTableFailsOnlyTheReadsThatNeedIt) {
  Open();
  for (char c = 'a'; c <= 'm'; ++c) {
    ASSERT_OK(db_->Put(std::string(1, c), std::string(20, c)));
  }
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  std::string table;
  for (const auto& name : Files()) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == FileType::kTableFile) {
      table = std::string(kDb) + "/" + name;
    }
  }
  ASSERT_FALSE(table.empty());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), table, &contents));
  contents[5] ^= 0x01;  // inside the first entry of the only data block
  ASSERT_OK(WriteStringToFile(env_.get(), contents, table, false));

  Open();  // tables are read lazily
  EXPECT_EQ(Get("c").rfind("ERROR: Corruption", 0), 0u) << Get("c");
  EXPECT_EQ(Get("z"), "NOT_FOUND");  // past the table's key range
  auto it = db_->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().is_corruption()) << it->status().to_string();
  auto range = db_->Scan("b", "e");
  range->SeekToFirst();
  EXPECT_FALSE(range->Valid());
  EXPECT_TRUE(range->status().is_corruption()) << range->status().to_string();
  ASSERT_OK(db_->Put("z", "new"));
  EXPECT_EQ(Get("z"), "new");
}

// Files whose names the engine does not use are never deleted, neither at
// Open nor when obsolete files are removed after a flush or compaction.
TEST_F(EngineTest, FilesOfOtherProgramsAreKept) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  const std::vector<std::string> foreign = {"notes.txt", "000123", "MANIFEST-old",
                                            "000005.sst.bak"};
  for (const auto& name : foreign) {
    ASSERT_OK(WriteStringToFile(env_.get(), "x", std::string(kDb) + "/" + name, false));
  }
  Open();
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->CompactAll());
  Reopen();
  const std::vector<std::string> files = Files();
  for (const auto& name : foreign) {
    EXPECT_NE(std::find(files.begin(), files.end(), name), files.end()) << name;
  }
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "2");
}

// ========================================================== Scans/iterators

class EngineScanTest : public EngineTest {
 protected:
  void SetUp() override {
    Open();
    // a..j spread over Level 1, Level 0 and the MemTable, with older
    // versions and deleted keys in between.
    for (char c = 'a'; c <= 'j'; ++c) {
      ASSERT_OK(db_->Put(std::string(1, c), "old"));
    }
    ASSERT_OK(db_->Put("bb", "deleted later"));
    ASSERT_OK(db_->CompactAll());
    for (char c = 'a'; c <= 'j'; c += 2) {
      ASSERT_OK(db_->Put(std::string(1, c), "new"));
    }
    ASSERT_OK(db_->FlushMemTable());
    ASSERT_OK(db_->Delete("bb"));
    ASSERT_OK(db_->Put("e", "newest"));
    for (char c = 'a'; c <= 'j'; ++c) {
      model_[std::string(1, c)] = (c - 'a') % 2 == 0 ? "new" : "old";
    }
    model_["e"] = "newest";
  }
  KVMap model_;
};

TEST_F(EngineScanTest, ScanReturnsTheHalfOpenRange) {
  EXPECT_EQ(ScanRange(db_.get(), "c", "f"), ModelRange(model_, "c", "f"));
  EXPECT_EQ(ScanRange(db_.get(), "c", "f").size(), 3u);  // c, d, e
  EXPECT_EQ(ScanRange(db_.get(), "bb", "cc"), (KVMap{{"c", "new"}}));
  EXPECT_TRUE(ScanRange(db_.get(), "c", "c").empty());
  EXPECT_TRUE(ScanRange(db_.get(), "f", "c").empty());
  EXPECT_TRUE(ScanRange(db_.get(), "k", "z").empty());
  EXPECT_EQ(ScanRange(db_.get(), "", "\xff"), model_);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(EngineScanTest, SeekStaysInsideTheRange) {
  auto it = db_->Scan("c", "f");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Seek("a");  // below the range: clamps to its start
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Seek("dd");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "e");
  EXPECT_EQ(it->value(), "newest");
  it->Next();
  EXPECT_FALSE(it->Valid());  // f is the exclusive end
  it->Seek("f");
  EXPECT_FALSE(it->Valid());
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  EXPECT_OK(it->status());
}

TEST_F(EngineScanTest, NewIteratorStartsUnpositioned) {
  auto it = db_->NewIterator();
  EXPECT_FALSE(it->Valid());
  EXPECT_OK(it->status());
  it->Seek("i");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "i");
  it->Next();
  EXPECT_EQ(it->key(), "j");
  it->Next();
  EXPECT_FALSE(it->Valid());
}

// An iterator reads the state at its creation, through later writes,
// flushes and compactions.
TEST_F(EngineScanTest, IteratorReadsASnapshot) {
  auto it = db_->NewIterator();
  ASSERT_OK(db_->Put("a", "changed"));
  ASSERT_OK(db_->Delete("b"));
  ASSERT_OK(db_->Put("zz", "added"));
  ASSERT_OK(db_->CompactAll());
  it->SeekToFirst();
  EXPECT_EQ(Collect(it.get()), model_);
  auto now = db_->NewIterator();
  now->SeekToFirst();
  KVMap expected = model_;
  expected["a"] = "changed";
  expected.erase("b");
  expected["zz"] = "added";
  EXPECT_EQ(Collect(now.get()), expected);
}

TEST_F(EngineScanTest, IteratorKeepsCompactedTablesAlive) {
  auto it = db_->NewIterator();
  const int tables_before = CountFiles(FileType::kTableFile);
  ASSERT_OK(db_->CompactAll());
  // The inputs are obsolete but still read by `it`.
  EXPECT_GT(CountFiles(FileType::kTableFile),
            static_cast<int>(db_->GetStats().level1_files));
  it->SeekToFirst();
  EXPECT_EQ(Collect(it.get()), model_);
  it.reset();
  EXPECT_EQ(CountFiles(FileType::kTableFile),
            static_cast<int>(db_->GetStats().level1_files));
  EXPECT_GT(tables_before, 0);
}

// ================================================= Options and lifecycle

TEST_F(EngineTest, CreateIfMissingAndErrorIfExists) {
  options_.create_if_missing = false;
  EXPECT_TRUE(TryOpen().is_invalid_argument());
  EXPECT_TRUE(Files().empty());  // nothing was created
  options_.create_if_missing = true;
  Open();
  ASSERT_OK(db_->Close());
  options_.error_if_exists = true;
  EXPECT_TRUE(TryOpen().is_invalid_argument());
  options_.error_if_exists = false;
  options_.create_if_missing = false;
  Open();
}

TEST_F(EngineTest, OptionsOutOfRangeAreInvalidArgument) {
  const std::vector<std::pair<const char*, std::function<void(Options*)>>> bad = {
      {"null comparator", [](Options* o) { o->comparator = nullptr; }},
      {"write buffer", [](Options* o) { o->write_buffer_size = 1023; }},
      {"block size", [](Options* o) { o->block_size = 0; }},
      {"negative bloom bits", [](Options* o) { o->bloom_bits_per_key = -1; }},
      {"restart interval", [](Options* o) { o->block_restart_interval = 0; }},
      {"compaction trigger", [](Options* o) { o->level0_compaction_trigger = 1; }},
      {"stop trigger", [](Options* o) {
         o->level0_compaction_trigger = 4;
         o->level0_stop_writes_trigger = 4;
       }},
      {"target file size", [](Options* o) { o->target_file_size = 0; }},
      {"negative shard bits", [](Options* o) { o->cache_shard_bits = -1; }},
      {"too many shard bits", [](Options* o) { o->cache_shard_bits = 9; }},
  };
  for (const auto& [name, change] : bad) {
    Options o = options_;
    change(&o);
    std::unique_ptr<StorageEngine> db;
    EXPECT_TRUE(StorageEngine::Open(kDb, o, &db).is_invalid_argument()) << name;
    EXPECT_EQ(db, nullptr) << name;
  }
  EXPECT_TRUE(Files().empty());

  // The boundaries themselves are accepted.
  options_.write_buffer_size = 1024;
  options_.bloom_bits_per_key = 0;
  options_.block_restart_interval = 1;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  options_.cache_shard_bits = 8;
  options_.block_cache_capacity = 0;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(Get("k"), "v");
  options_.cache_shard_bits = 0;  // the lower end, with a cache this time
  options_.block_cache_capacity = 1 << 20;
  Reopen();
  EXPECT_EQ(Get("k"), "v");
}

// A failed Open empties *db, also when it held an engine before.
TEST_F(EngineTest, FailedOpenLeavesNoEngine) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  Options bad = options_;
  bad.write_buffer_size = 0;
  EXPECT_TRUE(StorageEngine::Open(kDb, bad, &db_).is_invalid_argument());
  EXPECT_EQ(db_, nullptr);
  Open();  // the engine was closed, so the lock is free
  EXPECT_EQ(Get("k"), "v");
}

TEST_F(EngineTest, SecondOpenFailsWhileTheDatabaseIsLocked) {
  Open();
  std::unique_ptr<StorageEngine> other;
  const Status s = StorageEngine::Open(kDb, options_, &other);
  EXPECT_TRUE(s.is_io_error()) << s.to_string();
  EXPECT_EQ(other, nullptr);
  ASSERT_OK(db_->Put("k", "v"));  // the first engine is unaffected
  ASSERT_OK(db_->Close());
  ASSERT_OK(StorageEngine::Open(kDb, options_, &other));
  EXPECT_EQ(GetString(other.get(), "k"), "v");
}

class ReverseComparator final : public Comparator {
 public:
  int Compare(std::string_view a, std::string_view b) const override {
    return BytewiseComparator()->Compare(b, a);
  }
  const char* Name() const override { return "test.ReverseComparator"; }
};

TEST_F(EngineTest, OtherComparatorIsRejectedAtOpen) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  static const ReverseComparator reverse;
  options_.comparator = &reverse;
  const Status s = TryOpen();
  EXPECT_TRUE(s.is_invalid_argument()) << s.to_string();
}

TEST_F(EngineTest, ReverseComparatorOrdersScans) {
  static const ReverseComparator reverse;
  options_.comparator = &reverse;
  Open();
  for (const char* k : {"a", "b", "c"}) {
    ASSERT_OK(db_->Put(k, k));
  }
  ASSERT_OK(db_->CompactAll());
  std::vector<std::string> keys;
  auto it = db_->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
  }
  EXPECT_EQ(keys, (std::vector<std::string>{"c", "b", "a"}));
  EXPECT_EQ(Get("b"), "b");
}

TEST_F(EngineTest, CloseIsFinal) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  EXPECT_TRUE(db_->Close().is_invalid_argument());
  EXPECT_TRUE(db_->Put("b", "2").is_invalid_argument());
  EXPECT_TRUE(db_->Delete("a").is_invalid_argument());
  std::string value;
  EXPECT_TRUE(db_->Get("a", &value).is_invalid_argument());
  EXPECT_TRUE(db_->Sync().is_invalid_argument());
  EXPECT_TRUE(db_->FlushMemTable().is_invalid_argument());
  EXPECT_TRUE(db_->CompactAll().is_invalid_argument());
  std::vector<std::unique_ptr<Iterator>> its;
  its.push_back(db_->Scan("a", "z"));
  its.push_back(db_->NewIterator());
  for (auto& it : its) {
    it->SeekToFirst();
    EXPECT_FALSE(it->Valid());
    EXPECT_TRUE(it->status().is_invalid_argument());
  }
  Open();
  EXPECT_EQ(Get("a"), "1");
}

TEST_F(EngineTest, WritesWaitWhileLevel0IsFull) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Open();
  KVMap model;
  for (int i = 0; i < 3000; ++i) {
    const std::string key = test::NumberKey(i % 400);
    model[key] = std::to_string(i);
    ASSERT_OK(db_->Put(key, model[key]));
    ASSERT_LE(db_->GetStats().level0_files, 3u) << "write " << i;
  }
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
}

// While Level 0 holds level0_stop_writes_trigger files, a write that needs
// a new MemTable waits for the compaction. The compaction is held at its
// first read of a table, so the wait is certain.
TEST_F(EngineTest, WritesWaitWhileLevel0IsAtTheStopTrigger) {
  // Three Level-0 tables, made with compactions off.
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 100;
  options_.level0_stop_writes_trigger = 101;
  Open();
  for (const char* key : {"a", "b", "c"}) {
    ASSERT_OK(db_->Put(key, "v"));
    ASSERT_OK(db_->FlushMemTable());
  }
  ASSERT_OK(db_->Close());

  struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool held = false;  // the compaction waits at its first read
    bool open = false;
  };
  auto gate = std::make_shared<Gate>();
  fault_.SetReadHook([gate](const std::string& fname, uint64_t offset) {
    if (!fname.ends_with(".sst") || offset != 0) {
      return;  // not a data block: Table::Open reads the footer and index
    }
    std::unique_lock<std::mutex> lock(gate->mu);
    gate->held = true;
    gate->cv.notify_all();
    gate->cv.wait(lock, [&] { return gate->open; });
  });
  options_.env = &fault_;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Open();  // the compaction of the three tables starts at once
  {
    std::unique_lock<std::mutex> lock(gate->mu);
    EXPECT_TRUE(gate->cv.wait_for(lock, std::chrono::seconds(30),
                                  [&] { return gate->held; }));
  }
  const int logs = CountFiles(FileType::kWalFile);
  const std::string value(100, 'x');
  std::thread writer([&] {
    for (int i = 0; i < 50; ++i) {
      EXPECT_OK(db_->Put(test::NumberKey(i), value));
    }
  });
  // The writer fills the MemTable, then waits: no new WAL, and so no new
  // MemTable, while the compaction is held.
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  while (std::chrono::steady_clock::now() < until &&
         CountFiles(FileType::kWalFile) == logs) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_EQ(CountFiles(FileType::kWalFile), logs);
  {
    std::lock_guard<std::mutex> lock(gate->mu);
    gate->open = true;
  }
  gate->cv.notify_all();
  writer.join();
  for (int i = 0; i < 50; ++i) {
    EXPECT_EQ(Get(test::NumberKey(i)), value);
  }
  EXPECT_EQ(Get("a"), "v");
  EXPECT_LE(db_->GetStats().level0_files, 3u);
  ASSERT_OK(db_->CheckInvariants());
}

// A compaction starts as soon as Level 0 holds level0_compaction_trigger
// files.
TEST_F(EngineTest, CompactionStartsWhenLevel0ReachesTheTrigger) {
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Open();
  for (const char* key : {"a", "b"}) {
    ASSERT_OK(db_->Put(key, "v"));
    ASSERT_OK(db_->FlushMemTable());
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (db_->GetStats().compactions == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "no compaction";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.level0_files, 0u);
  EXPECT_EQ(stats.level1_files, 1u);
}

// ======================================================= Edges and errors

// Get and Scan see every write acknowledged before them, after many
// writes too.
TEST_F(EngineTest, ReadsSeeEveryEarlierWrite) {
  Open();
  KVMap model;
  for (int i = 0; i < 100; ++i) {
    const std::string key = test::NumberKey(i % 10);
    model[key] = std::to_string(i);
    ASSERT_OK(db_->Put(key, model[key]));
    EXPECT_EQ(Get(key), model[key]) << "write " << i;
  }
  EXPECT_EQ(ScanRange(db_.get(), "", "\xff"), model);
}

TEST_F(EngineTest, ValueOfTheMaximumSizeIsAccepted) {
  Open();
  ASSERT_OK(db_->Put("k", std::string(kMaxValueSize, 'v')));
  std::string value;
  ASSERT_OK(db_->Get("k", &value));
  EXPECT_EQ(value.size(), kMaxValueSize);
}

// FlushMemTable with an empty MemTable writes nothing.
TEST_F(EngineTest, FlushWithNothingToFlushDoesNothing) {
  Open();
  const auto files = Files();
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().flushes, 0u);
  EXPECT_EQ(Files(), files);
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().flushes, 1u);
}

TEST_F(EngineTest, CheckInvariantsFindsATableOfTheWrongSize) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->CheckInvariants());
  ASSERT_EQ(CountFiles(FileType::kTableFile), 1);
  for (const auto& name : Files()) {
    if (name.ends_with(".sst")) {
      std::unique_ptr<WritableFile> file;
      ASSERT_OK(env_->NewAppendableFile(std::string(kDb) + "/" + name, &file));
      ASSERT_OK(file->Append("x"));
      ASSERT_OK(file->Close());
    }
  }
  EXPECT_TRUE(db_->CheckInvariants().is_corruption());
}

// A database written by hand: a manifest whose last sequence number is
// last_sequence, and WAL 2 with a put of each key.
void WriteDatabase(Env* env, SequenceNumber last_sequence,
                   const std::vector<std::string>& wal_keys) {
  ASSERT_OK(env->CreateDir(kDb));
  VersionEdit edit;
  edit.comparator_name = BytewiseComparator()->Name();
  edit.log_number = FileNumber(2);
  edit.next_file_number = FileNumber(3);
  edit.last_sequence = last_sequence;
  std::string record;
  edit.EncodeTo(&record);
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env->NewWritableFile(ManifestFileName(kDb, FileNumber(1)), &file));
  ASSERT_OK(wal::Writer(file.get()).AddPut("", record));
  ASSERT_OK(file->Close());
  ASSERT_OK(WriteStringToFile(env, "MANIFEST-000001\n", CurrentFileName(kDb)));
  ASSERT_OK(env->NewWritableFile(WalFileName(kDb, FileNumber(2)), &file));
  wal::Writer wal(file.get());
  for (const auto& key : wal_keys) {
    ASSERT_OK(wal.AddPut(key, "v"));
  }
  ASSERT_OK(file->Close());
}

// The last write takes kMaxSequenceNumber; the next one is refused, and
// the engine goes on.
TEST_F(EngineTest, SequenceNumbersEndAtTheMaximum) {
  WriteDatabase(env_.get(), kMaxSequenceNumber - 1, {});
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  EXPECT_TRUE(db_->Put("b", "2").is_invalid_argument());
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "NOT_FOUND");
  Reopen();
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(db_->GetStats().last_sequence, kMaxSequenceNumber);
}

// A WAL with more records than sequence numbers left fails Open.
TEST_F(EngineTest, ReplayPastTheLastSequenceNumberIsCorruption) {
  WriteDatabase(env_.get(), kMaxSequenceNumber - 1, {"a", "b"});
  const Status s = TryOpen();
  EXPECT_TRUE(s.is_corruption()) << s.to_string();
}

// Close syncs the WAL and reports a failed sync.
TEST_F(EngineTest, CloseReportsAFailedWalSync) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  fault_.SetFailSync(true);
  EXPECT_TRUE(db_->Close().is_io_error());
  fault_.ClearFaults();
  Open();
  EXPECT_EQ(Get("k"), "v");  // appended before the sync
}

// After Close every call is InvalidArgument, also after a background error
// (which Close returned).
TEST_F(EngineTest, CallsAfterCloseAreInvalidArgumentAfterAnErrorToo) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  fault_.SetFailSync(true);
  EXPECT_TRUE(db_->Sync().is_io_error());  // sticky from now on
  fault_.ClearFaults();
  EXPECT_TRUE(db_->Close().is_io_error());
  EXPECT_TRUE(db_->Put("k", "v").is_invalid_argument());
  EXPECT_TRUE(db_->Delete("k").is_invalid_argument());
  EXPECT_TRUE(db_->Sync().is_invalid_argument());
  EXPECT_TRUE(db_->FlushMemTable().is_invalid_argument());
  EXPECT_TRUE(db_->CompactAll().is_invalid_argument());
}

// A block read once is served by the block cache; without a cache every
// lookup reads the file.
TEST_F(EngineTest, BlockCacheServesRepeatedReads) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(Get("k"), "v");
  fault_.ResetCounters();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(fault_.random_reads(), 0u);

  options_.block_cache_capacity = 0;
  Reopen();
  EXPECT_EQ(Get("k"), "v");
  fault_.ResetCounters();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(fault_.random_reads(), 1u);
}

// Open fails if the manifest cannot be updated; the WAL it made for the
// new session is removed again, and the next Open works.
TEST_F(EngineTest, FailedManifestUpdateAtOpenRemovesTheNewWal) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());  // an empty WAL: Open flushes nothing
  ASSERT_OK(db_->Close());
  const int logs = CountFiles(FileType::kWalFile);
  options_.env = &fault_;
  fault_.SetFailing(test::FaultOp::kRename, true);  // CURRENT is renamed into place
  const Status s = TryOpen();
  EXPECT_TRUE(s.is_io_error()) << s.to_string();
  EXPECT_EQ(db_, nullptr);
  EXPECT_EQ(CountFiles(FileType::kWalFile), logs);
  EXPECT_EQ(CountFiles(FileType::kTempFile), 0);
  fault_.ClearFaults();
  Open();
  EXPECT_EQ(Get("k"), "v");
}

// ===================================================================== D-01

// 50,000 random puts and deletes on 500 keys, with small buffers and files
// so that flushes and compactions run all the time. After every operation:
// the touched key, a random key and a random small range are compared with
// a std::map model; every 1,000 operations the whole state, the
// invariants, and an iterator taken 1,000 operations earlier (an old
// snapshot); every 10,000 operations (from op 5,000) the engine is
// reopened.
TEST_F(EngineTest, D01_MatchesStdMapAfterEveryOperation) {
  options_.write_buffer_size = 8 * 1024;
  options_.block_size = 512;
  options_.level0_compaction_trigger = 3;
  options_.level0_stop_writes_trigger = 6;
  options_.target_file_size = 16 * 1024;
  Open();
  Random rnd(301);
  KVMap model;
  std::unique_ptr<Iterator> snapshot;
  KVMap snapshot_model;
  constexpr int kOps = 50000;
  constexpr uint64_t kKeys = 500;
  for (int i = 0; i < kOps; ++i) {
    const std::string key = test::NumberKey(rnd.Uniform(kKeys));
    if (rnd.Uniform(10) < 7) {
      const std::string value = test::RandomString(&rnd, rnd.Uniform(120));
      ASSERT_OK(db_->Put(key, value));
      model[key] = value;
    } else {
      ASSERT_OK(db_->Delete(key));
      model.erase(key);
    }
    ASSERT_EQ(Get(key), Expected(model, key)) << "op " << i;
    const std::string probe = test::NumberKey(rnd.Uniform(kKeys + 20));
    ASSERT_EQ(Get(probe), Expected(model, probe)) << "op " << i;
    const uint64_t lo = rnd.Uniform(kKeys);
    const std::string start = test::NumberKey(lo);
    const std::string end = test::NumberKey(lo + rnd.Uniform(8));
    ASSERT_EQ(ScanRange(db_.get(), start, end), ModelRange(model, start, end))
        << "op " << i;

    if (i % 1000 == 999) {
      ASSERT_EQ(ScanAll(db_.get()), model) << "op " << i;
      ASSERT_OK(db_->CheckInvariants());
      if (snapshot) {
        snapshot->SeekToFirst();
        ASSERT_EQ(Collect(snapshot.get()), snapshot_model) << "op " << i;
      }
      snapshot = db_->NewIterator();
      snapshot_model = model;
    }
    if (i % 10000 == 4999) {
      snapshot.reset();  // iterators end before the engine
      Reopen();
      ASSERT_EQ(ScanAll(db_.get()), model) << "after reopen at op " << i;
    }
  }
  const EngineStats stats = db_->GetStats();
  // Counted since the last reopen (5,000 operations).
  EXPECT_GT(stats.flushes, 20u);
  EXPECT_GT(stats.compactions, 5u);
}

// ======================================================== Crash workloads

struct WorkOp {
  enum Kind { kPut, kDelete, kFlush, kCompact } kind;
  std::string key;
  std::string value;
};

std::vector<WorkOp> CrashWorkload(int n) {
  Random rnd(17);
  std::vector<WorkOp> ops;
  for (int i = 0; i < n; ++i) {
    WorkOp op{WorkOp::kPut, test::NumberKey(rnd.Uniform(30)), ""};
    const uint64_t r = rnd.Uniform(25);
    if (r == 0) {
      op.kind = WorkOp::kFlush;
    } else if (r == 1) {
      op.kind = WorkOp::kCompact;
    } else if (r < 6) {
      op.kind = WorkOp::kDelete;
    } else {
      op.value = test::RandomString(&rnd, 10 + rnd.Uniform(60));
    }
    ops.push_back(std::move(op));
  }
  return ops;
}

Status Execute(StorageEngine* db, const WorkOp& op) {
  switch (op.kind) {
    case WorkOp::kPut:
      return db->Put(op.key, op.value);
    case WorkOp::kDelete:
      return db->Delete(op.key);
    case WorkOp::kFlush:
      return db->FlushMemTable();
    case WorkOp::kCompact:
      return db->CompactAll();
  }
  return Status::OK();
}

void ApplyOp(KVMap* model, const WorkOp& op) {
  if (op.kind == WorkOp::kPut) {
    (*model)[op.key] = op.value;
  } else if (op.kind == WorkOp::kDelete) {
    model->erase(op.key);
  }
}

KVMap ModelAfter(const std::vector<WorkOp>& ops, size_t n) {
  KVMap model;
  for (size_t i = 0; i < n && i < ops.size(); ++i) {
    ApplyOp(&model, ops[i]);
  }
  return model;
}

// Small buffers and files: the workload flushes and compacts often.
Options CrashOptions(Env* env) {
  Options options;
  options.env = env;
  options.write_buffer_size = 1024;
  options.block_size = 1024;
  options.level0_compaction_trigger = 2;
  options.level0_stop_writes_trigger = 3;
  options.target_file_size = 2048;
  return options;
}

// Opens the database in the image and checks that it is usable: a new
// write survives a further reopen. Returns the recovered contents.
KVMap RecoverImage(const test::PowerCutEnv::Image& image, uint64_t crash_point) {
  auto env = NewMemEnv();
  EXPECT_OK(test::PowerCutEnv::Restore(image, env.get()));
  const Options options = CrashOptions(env.get());
  std::unique_ptr<StorageEngine> db;
  const Status s = StorageEngine::Open(kDb, options, &db);
  EXPECT_OK(s) << "crash point " << crash_point;
  if (!s.ok()) {
    return {{"<open failed>", s.to_string()}};
  }
  const KVMap state = ScanAll(db.get());
  EXPECT_OK(db->CheckInvariants()) << "crash point " << crash_point;
  EXPECT_OK(db->Put("zzz-after-crash", "x"));
  EXPECT_OK(db->Close());
  db.reset();
  EXPECT_OK(StorageEngine::Open(kDb, options, &db));
  if (db) {
    KVMap expected = state;
    expected["zzz-after-crash"] = "x";
    EXPECT_EQ(ScanAll(db.get()), expected) << "crash point " << crash_point;
  }
  return state;
}

// A power cut before each mutating file-system call of a workload with
// sync_wal: recovery returns exactly the acknowledged writes (plus, at
// most, the one write in flight at the cut). Covers flushes, compactions,
// WAL switches and manifest updates.
TEST(EngineCrashTest, EveryCrashPointKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(60);
  uint64_t n = 1;
  for (;; ++n) {
    ASSERT_LT(n, 50000u);
    auto base = NewMemEnv();
    test::PowerCutEnv env(base.get());
    env.SetCrashPoint(n);
    Options options = CrashOptions(&env);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    size_t acked = 0;  // ops that returned before the cut
    for (size_t i = 0; i < ops.size(); ++i) {
      ASSERT_OK(Execute(db.get(), ops[i]));
      if (env.mutating_ops() < n) {
        acked = i + 1;
      }
    }
    ASSERT_OK(db->Close());
    db.reset();
    const auto image = env.crash_image();
    if (!image) {
      break;  // this run had fewer than n mutating calls
    }
    const KVMap state = RecoverImage(*image, n);
    const KVMap before = ModelAfter(ops, acked);
    const KVMap after = ModelAfter(ops, acked + 1);
    ASSERT_TRUE(state == before || state == after)
        << "crash point " << n << ", " << acked << " ops acknowledged, "
        << state.size() << " keys recovered, expected " << before.size();
  }
  EXPECT_GT(n, 200u);
  std::printf("crash points: %llu\n", static_cast<unsigned long long>(n));
}

// Without sync_wal, Sync() is the durability point: after a power cut the
// state is the model after some prefix of the writes that includes every
// write before the last completed Sync().
TEST(EngineCrashTest, EveryCrashPointKeepsTheWritesBeforeSync) {
  auto ops = CrashWorkload(60);
  for (size_t i = 0; i < ops.size(); i += 10) {
    ops[i].kind = WorkOp::kFlush;  // a flush also syncs; keep some
  }
  uint64_t n = 1;
  for (;; n += 2) {
    ASSERT_LT(n, 50000u);
    auto base = NewMemEnv();
    test::PowerCutEnv env(base.get());
    env.SetCrashPoint(n);
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, CrashOptions(&env), &db));
    size_t synced = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
      ASSERT_OK(Execute(db.get(), ops[i]));
      if (i % 7 == 6) {
        ASSERT_OK(db->Sync());
        if (env.mutating_ops() < n) {
          synced = i + 1;
        }
      }
    }
    ASSERT_OK(db->Close());
    db.reset();
    const auto image = env.crash_image();
    if (!image) {
      break;
    }
    const KVMap state = RecoverImage(*image, n);
    bool is_prefix = false;
    for (size_t m = synced; m <= ops.size() && !is_prefix; ++m) {
      is_prefix = state == ModelAfter(ops, m);
    }
    ASSERT_TRUE(is_prefix) << "crash point " << n << ", synced through op "
                           << synced;
  }
  EXPECT_GT(n, 100u);
}

TEST(EngineDurabilityTest, SyncCoversWritesOfEarlierMemTables) {
  auto base = NewMemEnv();
  test::PowerCutEnv env(base.get());
  Options options = CrashOptions(&env);
  options.level0_compaction_trigger = 100;
  options.level0_stop_writes_trigger = 101;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  KVMap model;
  for (int i = 0; i < 200; ++i) {
    model[test::NumberKey(i)] = std::string(20, 'v');
    ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
  }
  ASSERT_OK(db->Sync());
  const auto image = env.DurableImage();
  ASSERT_OK(db->Put("unsynced", "x"));
  EXPECT_EQ(RecoverImage(image, 0), model);
  ASSERT_OK(db->Close());
}

// ========================================================= Failed calls

// Fail each file-system call of a workload in turn (a process crash keeps
// everything written). Every operation returns OK or the I/O error; the
// next Open succeeds and returns the acknowledged writes, plus at most the
// write that failed while it was being logged.
TEST(EngineFaultTest, EveryFailedCallKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(40);
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 50000u);
    auto base = NewMemEnv();
    test::FaultInjectionEnv env(base.get());
    Options options = CrashOptions(&env);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    env.FailNthCall(k);
    KVMap acked;
    std::optional<WorkOp> in_flight;  // failed write that may be logged
    for (const auto& op : ops) {
      const Status s = Execute(db.get(), op);
      if (s.ok()) {
        ApplyOp(&acked, op);
        in_flight.reset();
      } else {
        ASSERT_TRUE(s.is_io_error()) << "call " << k << ": " << s.to_string();
        if (!in_flight && (op.kind == WorkOp::kPut || op.kind == WorkOp::kDelete)) {
          in_flight = op;
        }
      }
    }
    const Status close_status = db->Close();
    db.reset();
    const bool injected = env.fault_injected();
    env.ClearFaults();
    if (!injected) {
      ASSERT_OK(close_status);
    }

    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "call " << k;
    const KVMap state = ScanAll(db.get());
    KVMap with_in_flight = acked;
    if (in_flight) {
      ApplyOp(&with_in_flight, *in_flight);
    }
    ASSERT_TRUE(state == acked || state == with_in_flight) << "call " << k;
    ASSERT_OK(db->CheckInvariants()) << "call " << k;
    ASSERT_OK(db->Close());  // waits for background work of this session
    // Open removed what the failed session left behind.
    for (const auto& name : test::ListDir(base.get(), kDb)) {
      EXPECT_EQ(name.find(".tmp"), std::string::npos) << "call " << k;
    }
    if (!injected) {
      break;
    }
  }
  EXPECT_GT(k, 200u);
}

// Fail each call of a recovery that replays and flushes several MemTables.
// Open returns the error or succeeds; either way the next Open succeeds
// with every write.
TEST(EngineFaultTest, EveryFailedCallDuringRecoveryIsHarmless) {
  FileImage saved;
  KVMap model;
  {
    auto env = NewMemEnv();
    Options options = CrashOptions(env.get());
    options.write_buffer_size = 1 << 20;  // all in the WAL
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    for (int i = 0; i < 50; ++i) {
      model[test::NumberKey(i)] = std::string(40, 'v');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db->Close());
    saved = SaveFiles(env.get(), kDb);
  }
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 50000u);
    auto base = NewMemEnv();
    LoadFiles(base.get(), kDb, saved);
    test::FaultInjectionEnv env(base.get());
    Options options = CrashOptions(&env);  // 1 KiB: several flushes
    // No compaction after the recovery: only Open's own calls can fail.
    options.level0_compaction_trigger = 100;
    options.level0_stop_writes_trigger = 101;
    env.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open(kDb, options, &db);
    const bool injected = env.fault_injected();
    env.ClearFaults();
    if (s.ok()) {
      EXPECT_EQ(ScanAll(db.get()), model) << "call " << k;
      db->Close().IgnoreError();
      db.reset();
    }
    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "call " << k;
    ASSERT_EQ(ScanAll(db.get()), model) << "call " << k;
    ASSERT_OK(db->CheckInvariants()) << "call " << k;
    ASSERT_OK(db->Close());
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
  }
  EXPECT_GT(k, 50u);
}

// A flush that fails (disk full) stops further writes with the error; the
// writes stay in the WAL and come back at the next Open.
TEST(EngineFaultTest, FailedFlushStopsWritesAndReopenRecoversThem) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  Options options = CrashOptions(&env);
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(db->Put(test::NumberKey(i), "v"));
  }
  env.SetFaultSuffix(".tmp");  // table files are written as .tmp first
  env.SetFailing(test::FaultOp::kAppend, true);
  const Status flush = db->FlushMemTable();
  EXPECT_TRUE(flush.is_io_error()) << flush.to_string();
  EXPECT_TRUE(db->Put("later", "x").is_io_error());  // sticky
  EXPECT_EQ(GetString(db.get(), test::NumberKey(3)), "v");  // reads go on
  EXPECT_TRUE(db->Close().is_io_error());
  db.reset();
  env.ClearFaults();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(GetString(db.get(), test::NumberKey(i)), "v");
  }
  EXPECT_EQ(GetString(db.get(), "later"), "NOT_FOUND");
}

// A failed Sync is reported, and the engine stops taking writes: it cannot
// tell what of the WAL is durable. Reads go on, and a reopen recovers what
// the WAL holds.
TEST(EngineFaultTest, FailedSyncIsStickyAndReopenRecovers) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  Options options;
  options.env = &env;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  ASSERT_OK(db->Put("a", "1"));
  ASSERT_OK(db->Sync());
  ASSERT_OK(db->Put("b", "2"));
  env.SetFailSync(true);
  const Status sync = db->Sync();
  EXPECT_TRUE(sync.is_io_error()) << sync.to_string();
  env.ClearFaults();
  EXPECT_TRUE(db->Put("c", "3").is_io_error());  // sticky
  EXPECT_TRUE(db->Sync().is_io_error());
  EXPECT_EQ(GetString(db.get(), "b"), "2");
  EXPECT_TRUE(db->Close().is_io_error());
  db.reset();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  EXPECT_EQ(GetString(db.get(), "a"), "1");
  EXPECT_EQ(GetString(db.get(), "b"), "2");  // appended before the failure
  EXPECT_EQ(GetString(db.get(), "c"), "NOT_FOUND");
}

// ===================================================================== S-02

// 16 threads at once (design doc 6.2): 6 writers on their own keys, 7
// readers checking that a key's version never goes back, 2 scanners
// checking order and the shape of values, and one thread forcing flushes
// and compactions. Afterwards the state is exactly the last write of each
// key, also after a reopen. CI runs this under ThreadSanitizer.
TEST(EngineConcurrencyTest, S02_SixteenThreadsMixed) {
  auto env = NewMemEnv();
  Options options;
  options.env = env.get();
  options.write_buffer_size = 8 * 1024;
  options.level0_compaction_trigger = 3;
  options.level0_stop_writes_trigger = 8;
  options.target_file_size = 16 * 1024;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));

  constexpr int kWriters = 6, kReaders = 7, kScanners = 2;
  constexpr int kThreads = kWriters + kReaders + kScanners + 1;
  static_assert(kThreads == 16);
  constexpr int kKeysPerWriter = 40;
  constexpr int kWritesPerWriter = 2000;
  auto key_of = [](int w, int j) {
    return "w" + std::to_string(w) + "-" + test::NumberKey(j, 3);
  };
  // value = key ":" version
  auto version_of = [](const std::string& key, const std::string& value) -> long {
    if (value.compare(0, key.size() + 1, key + ":") != 0) {
      return -1;
    }
    return std::stol(value.substr(key.size() + 1));
  };

  std::latch start(kThreads);
  std::atomic<int> writers_done{0};
  std::atomic<int> errors{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      start.arrive_and_wait();
      for (int i = 0; i < kWritesPerWriter; ++i) {
        const std::string key = key_of(w, i % kKeysPerWriter);
        const Status s = i % 50 == 49 ? db->Delete(key)
                                      : db->Put(key, key + ":" + std::to_string(i));
        if (!s.ok()) {
          ++errors;
        }
      }
      ++writers_done;
    });
  }
  for (int r = 0; r < kReaders; ++r) {
    threads.emplace_back([&, r] {
      Random rnd(100 + r);
      std::map<std::string, long> last_seen;
      start.arrive_and_wait();
      while (writers_done.load() < kWriters) {
        const std::string key =
            key_of(static_cast<int>(rnd.Uniform(kWriters)), static_cast<int>(rnd.Uniform(kKeysPerWriter)));
        std::string value;
        const Status s = db->Get(key, &value);
        if (s.is_not_found()) {
          continue;  // deleted (deletes also have increasing positions)
        }
        const long v = s.ok() ? version_of(key, value) : -1;
        if (v < 0 || v < last_seen[key]) {
          ++errors;
        }
        last_seen[key] = v;
      }
    });
  }
  for (int sc = 0; sc < kScanners; ++sc) {
    threads.emplace_back([&, sc] {
      Random rnd(200 + sc);
      start.arrive_and_wait();
      while (writers_done.load() < kWriters) {
        const int w = static_cast<int>(rnd.Uniform(kWriters));
        auto it = db->Scan(key_of(w, 0), key_of(w + 1, 0));
        std::string prev;
        for (; it->Valid(); it->Next()) {
          const std::string key(it->key());
          if ((!prev.empty() && key <= prev) || version_of(key, std::string(it->value())) < 0) {
            ++errors;
          }
          prev = key;
        }
        if (!it->status().ok()) {
          ++errors;
        }
      }
    });
  }
  threads.emplace_back([&] {
    start.arrive_and_wait();
    for (int i = 0; writers_done.load() < kWriters; ++i) {
      const Status s = i % 3 == 2 ? db->CompactAll() : db->FlushMemTable();
      if (!s.ok()) {
        ++errors;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  });
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(errors.load(), 0);

  KVMap expected;
  for (int w = 0; w < kWriters; ++w) {
    for (int i = 0; i < kWritesPerWriter; ++i) {
      const std::string key = key_of(w, i % kKeysPerWriter);
      if (i % 50 == 49) {
        expected.erase(key);
      } else {
        expected[key] = key + ":" + std::to_string(i);
      }
    }
  }
  EXPECT_EQ(ScanAll(db.get()), expected);
  ASSERT_OK(db->CheckInvariants());
  ASSERT_OK(db->Close());
  db.reset();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  EXPECT_EQ(ScanAll(db.get()), expected);
}

// ========================================================= Real file system

TEST(EngineStdEnvTest, WorksOnTheRealFileSystem) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::string dir = (std::filesystem::temp_directory_path() /
                           ("lsm_engine_test_" + std::to_string(stamp)))
                              .generic_string();
  struct Cleanup {
    std::string dir;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }
  } cleanup{dir};

  Options options;  // env = nullptr: Env::Default()
  options.write_buffer_size = 1 << 20;  // few fsyncs: they are slow
  options.level0_compaction_trigger = 2;
  options.level0_stop_writes_trigger = 4;
  KVMap model;
  {
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(dir, options, &db));
    std::unique_ptr<StorageEngine> second;
    EXPECT_TRUE(StorageEngine::Open(dir, options, &second).is_io_error());
    for (int i = 0; i < 1000; ++i) {
      const std::string key = test::NumberKey(i % 300);
      model[key] = std::to_string(i);
      ASSERT_OK(db->Put(key, model[key]));
      if (i == 500) {
        ASSERT_OK(db->FlushMemTable());
      }
    }
    for (int i = 0; i < 300; i += 7) {
      ASSERT_OK(db->Delete(test::NumberKey(i)));
      model.erase(test::NumberKey(i));
    }
    ASSERT_OK(db->CompactAll());
    ASSERT_OK(db->Sync());
    ASSERT_OK(db->Close());
  }
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(dir, options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->CheckInvariants());
}

}  // namespace
}  // namespace lsm
