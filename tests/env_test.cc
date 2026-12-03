// The Env contract (lsm/env.h), checked with exact status codes against both
// implementations: the real file system and the in-memory one; then what
// only the real file system shows.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "lsm/env.h"
#include "test_util.h"

namespace lsm {
namespace {

class EnvContractTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    if (GetParam()) {
      mem_env_ = NewMemEnv();
      env_ = mem_env_.get();
      dir_ = "/mem/envtest";
    } else {
      env_ = Env::Default();
      const auto stamp =
          std::chrono::steady_clock::now().time_since_epoch().count();
      dir_ = (std::filesystem::temp_directory_path() /
              ("lsm_env_test_" + std::to_string(stamp)))
                 .generic_string();
    }
    ASSERT_OK(env_->CreateDir(dir_));
  }

  void TearDown() override {
    if (!GetParam()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }

  std::string Path(const std::string& name) const { return dir_ + "/" + name; }

  std::unique_ptr<Env> mem_env_;
  Env* env_ = nullptr;
  std::string dir_;
};

TEST_P(EnvContractTest, WrittenBytesReadBackSequentially) {
  const std::string fname = Path("data.bin");
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(fname, &w));
  ASSERT_OK(w->Append("hello "));
  ASSERT_OK(w->Append("world"));
  ASSERT_OK(w->Close());

  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(fname, &seq));
  ASSERT_OK(seq->Skip(6));
  char scratch[16];
  std::string_view result;
  ASSERT_OK(seq->Read(16, &result, scratch));
  EXPECT_EQ(result, "world");
  ASSERT_OK(seq->Read(16, &result, scratch));
  EXPECT_TRUE(result.empty());  // end of file is not an error
}

TEST_P(EnvContractTest, RandomReadsAreShortOnlyAtEndOfFile) {
  const std::string fname = Path("data.bin");
  ASSERT_OK(WriteStringToFile(env_, "hello world", fname));
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &r));
  char scratch[16];
  std::string_view result;
  ASSERT_OK(r->Read(6, 5, &result, scratch));
  EXPECT_EQ(result, "world");
  ASSERT_OK(r->Read(8, 10, &result, scratch));
  EXPECT_EQ(result, "rld");
  ASSERT_OK(r->Read(100, 4, &result, scratch));
  EXPECT_TRUE(result.empty());
}

TEST_P(EnvContractTest, LongFileReadsBackFromEveryOffset) {
  const std::string fname = Path("long.bin");
  std::string data;
  for (int i = 0; i < 1000; ++i) {
    data.push_back(static_cast<char>(i * 7 % 251));
  }
  ASSERT_OK(WriteStringToFile(env_, data, fname));

  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(fname, &seq));
  char scratch[128];
  std::string_view result;
  std::string read_back;
  do {
    ASSERT_OK(seq->Read(sizeof(scratch), &result, scratch));
    read_back.append(result);
  } while (!result.empty());
  EXPECT_EQ(read_back, data);

  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &r));
  ASSERT_OK(r->Read(500, 100, &result, scratch));
  EXPECT_EQ(result, data.substr(500, 100));
  ASSERT_OK(r->Read(990, 100, &result, scratch));
  EXPECT_EQ(result, data.substr(990));
}

TEST_P(EnvContractTest, GetFileSizeCountsAppendedBytes) {
  const std::string fname = Path("sized");
  ASSERT_OK(WriteStringToFile(env_, std::string(1234, 'x'), fname));
  uint64_t size = 0;
  ASSERT_OK(env_->GetFileSize(fname, &size));
  EXPECT_EQ(size, 1234u);
}

TEST_P(EnvContractTest, AppendableFileKeepsExistingContents) {
  const std::string fname = Path("append.log");
  ASSERT_OK(WriteStringToFile(env_, "abc", fname));
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewAppendableFile(fname, &w));
  ASSERT_OK(w->Append("def"));
  ASSERT_OK(w->Close());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, fname, &contents));
  EXPECT_EQ(contents, "abcdef");
}

TEST_P(EnvContractTest, NewWritableFileTruncates) {
  const std::string fname = Path("t");
  ASSERT_OK(WriteStringToFile(env_, "long old contents", fname));
  ASSERT_OK(WriteStringToFile(env_, "new", fname));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, fname, &contents));
  EXPECT_EQ(contents, "new");
}

TEST_P(EnvContractTest, GetChildrenListsNames) {
  ASSERT_OK(WriteStringToFile(env_, "1", Path("a.sst")));
  ASSERT_OK(WriteStringToFile(env_, "2", Path("b.log")));
  EXPECT_EQ(test::ListDir(env_, dir_),
            (std::vector<std::string>{"a.sst", "b.log"}));
}

TEST_P(EnvContractTest, GetChildrenListsNamesInADirectoryWithALongPath) {
  const std::string deep = Path(std::string(50, 'd'));
  ASSERT_OK(env_->CreateDir(deep));
  ASSERT_OK(WriteStringToFile(env_, "1", deep + "/a"));
  EXPECT_EQ(test::ListDir(env_, deep), (std::vector<std::string>{"a"}));
}

TEST_P(EnvContractTest, OutputsAreReplacedNotAppended) {
  ASSERT_OK(WriteStringToFile(env_, "abc", Path("f")));
  std::vector<std::string> names = {"stale"};
  ASSERT_OK(env_->GetChildren(dir_, &names));
  EXPECT_EQ(names, std::vector<std::string>{"f"});
  std::string data = "stale";
  ASSERT_OK(ReadFileToString(env_, Path("f"), &data));
  EXPECT_EQ(data, "abc");
}

// A failed call leaves no object behind, not even one passed in.
TEST_P(EnvContractTest, FailedOpenOrLockLeavesNoObject) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f")));
  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(Path("f"), &seq));
  EXPECT_TRUE(env_->NewSequentialFile(Path("missing"), &seq).is_not_found());
  EXPECT_EQ(seq, nullptr);
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(Path("f"), &r));
  EXPECT_TRUE(env_->NewRandomAccessFile(Path("missing"), &r).is_not_found());
  EXPECT_EQ(r, nullptr);
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(Path("g"), &w));
  EXPECT_TRUE(env_->NewWritableFile(Path("nodir/g"), &w).is_not_found());
  EXPECT_EQ(w, nullptr);
  std::unique_ptr<FileLock> held;
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &held));
  ASSERT_OK(env_->LockFile(Path("LOCK2"), &lock));
  EXPECT_TRUE(env_->LockFile(Path("LOCK"), &lock).is_io_error());
  EXPECT_EQ(lock, nullptr);
}

// Reading a directory as a file fails, at the open or at the first read.
TEST_P(EnvContractTest, DirectoryIsNotReadableAsAFile) {
  char scratch[16];
  std::string_view result;
  std::unique_ptr<SequentialFile> seq;
  Status s = env_->NewSequentialFile(dir_, &seq);
  if (s.ok()) {
    s = seq->Read(sizeof(scratch), &result, scratch);
  }
  EXPECT_FALSE(s.ok());
  std::unique_ptr<RandomAccessFile> r;
  s = env_->NewRandomAccessFile(dir_, &r);
  if (s.ok()) {
    s = r->Read(0, sizeof(scratch), &result, scratch);
  }
  EXPECT_FALSE(s.ok());
}

TEST_P(EnvContractTest, MissingFileIsNotFoundForEveryOperation) {
  const std::string missing = Path("missing");
  std::unique_ptr<SequentialFile> seq;
  EXPECT_TRUE(env_->NewSequentialFile(missing, &seq).is_not_found());
  std::unique_ptr<RandomAccessFile> r;
  EXPECT_TRUE(env_->NewRandomAccessFile(missing, &r).is_not_found());
  uint64_t size = 0;
  EXPECT_TRUE(env_->GetFileSize(missing, &size).is_not_found());
  EXPECT_TRUE(env_->RemoveFile(missing).is_not_found());
  EXPECT_TRUE(env_->RenameFile(missing, Path("x")).is_not_found());
  EXPECT_FALSE(env_->FileExists(missing));
}

TEST_P(EnvContractTest, MissingDirectoryIsNotFound) {
  const std::string missing_dir = Path("no/such/dir");
  std::vector<std::string> children;
  EXPECT_TRUE(env_->GetChildren(missing_dir, &children).is_not_found());
  EXPECT_TRUE(env_->SyncDir(missing_dir).is_not_found());
  std::unique_ptr<FileLock> lock;
  EXPECT_TRUE(env_->LockFile(missing_dir + "/LOCK", &lock).is_not_found());
}

TEST_P(EnvContractTest, FilesAreCreatedOnlyInExistingDirectories) {
  std::unique_ptr<WritableFile> w;
  EXPECT_TRUE(env_->NewWritableFile(Path("nodir/f"), &w).is_not_found());
  EXPECT_TRUE(env_->NewAppendableFile(Path("nodir/f"), &w).is_not_found());
  EXPECT_FALSE(env_->FileExists(Path("nodir")));
}

TEST_P(EnvContractTest, CreateDirMakesParentsAndAcceptsExisting) {
  const std::string nested = Path("p/q/r");
  ASSERT_OK(env_->CreateDir(nested));
  ASSERT_OK(env_->CreateDir(nested));
  ASSERT_OK(WriteStringToFile(env_, "x", nested + "/f"));
  EXPECT_TRUE(env_->FileExists(nested + "/f"));
}

TEST_P(EnvContractTest, CreateDirUnderAFileFailsAndCreatesNothing) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f")));
  EXPECT_FALSE(env_->CreateDir(Path("f/sub")).ok());
  EXPECT_FALSE(env_->FileExists(Path("f/sub")));
}

TEST_P(EnvContractTest, RemoveFileOnDirectoryIsIOError) {
  ASSERT_OK(env_->CreateDir(Path("sub")));
  EXPECT_TRUE(env_->RemoveFile(Path("sub")).is_io_error());
}

TEST_P(EnvContractTest, RemoveFileDeletesTheName) {
  ASSERT_OK(WriteStringToFile(env_, "1", Path("gone")));
  ASSERT_OK(env_->RemoveFile(Path("gone")));
  EXPECT_FALSE(env_->FileExists(Path("gone")));
  EXPECT_TRUE(env_->RemoveFile(Path("gone")).is_not_found());
}

TEST_P(EnvContractTest, RenameMovesTheFile) {
  ASSERT_OK(WriteStringToFile(env_, "payload", Path("a")));
  ASSERT_OK(env_->RenameFile(Path("a"), Path("b")));
  EXPECT_FALSE(env_->FileExists(Path("a")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("b"), &contents));
  EXPECT_EQ(contents, "payload");
}

TEST_P(EnvContractTest, RenameReplacesAnExistingTarget) {
  ASSERT_OK(WriteStringToFile(env_, "new", Path("src")));
  ASSERT_OK(WriteStringToFile(env_, "old", Path("dst")));
  ASSERT_OK(env_->RenameFile(Path("src"), Path("dst")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("dst"), &contents));
  EXPECT_EQ(contents, "new");
  EXPECT_EQ(test::ListDir(env_, dir_), std::vector<std::string>{"dst"});
}

TEST_P(EnvContractTest, RenameIntoAMissingDirectoryIsNotFound) {
  ASSERT_OK(WriteStringToFile(env_, "payload", Path("a")));
  EXPECT_TRUE(env_->RenameFile(Path("a"), Path("nodir/a")).is_not_found());
  EXPECT_TRUE(env_->FileExists(Path("a")));
}

TEST_P(EnvContractTest, RenameOntoADirectoryIsIOError) {
  ASSERT_OK(WriteStringToFile(env_, "payload", Path("a")));
  ASSERT_OK(env_->CreateDir(Path("sub")));
  EXPECT_TRUE(env_->RenameFile(Path("a"), Path("sub")).is_io_error());
  EXPECT_TRUE(env_->FileExists(Path("a")));
}

TEST_P(EnvContractTest, WritesAfterCloseAreIOErrors) {
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(Path("closed"), &w));
  ASSERT_OK(w->Append("x"));
  ASSERT_OK(w->Close());
  EXPECT_TRUE(w->Append("y").is_io_error());
  EXPECT_TRUE(w->Flush().is_io_error());
  EXPECT_TRUE(w->Sync().is_io_error());
  EXPECT_OK(w->Close());  // idempotent
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("closed"), &contents));
  EXPECT_EQ(contents, "x");
}

TEST_P(EnvContractTest, SyncDirOfExistingDirectorySucceeds) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f"), /*sync=*/true));
  EXPECT_OK(env_->SyncDir(dir_));
}

TEST_P(EnvContractTest, SecondLockOnSameFileFails) {
  std::unique_ptr<FileLock> first;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &first));
  std::unique_ptr<FileLock> second;
  EXPECT_TRUE(env_->LockFile(Path("LOCK"), &second).is_io_error());
  EXPECT_EQ(second, nullptr);
}

TEST_P(EnvContractTest, ReleasedLockCanBeTakenAgain) {
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
}

// A lock that could not be taken is not held either.
TEST_P(EnvContractTest, FailedLockCanBeRetried) {
  std::unique_ptr<FileLock> lock;
  EXPECT_TRUE(env_->LockFile(Path("sub/LOCK"), &lock).is_not_found());
  ASSERT_OK(env_->CreateDir(Path("sub")));
  EXPECT_OK(env_->LockFile(Path("sub/LOCK"), &lock));
}

TEST_P(EnvContractTest, LockKeepsTheFileContents) {
  ASSERT_OK(WriteStringToFile(env_, "contents", Path("LOCK")));
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();  // Windows does not share a locked file
  std::string data;
  ASSERT_OK(ReadFileToString(env_, Path("LOCK"), &data));
  EXPECT_EQ(data, "contents");
}

TEST_P(EnvContractTest, EmptyDirectoryNameIsTheCurrentDirectory) {
  EXPECT_OK(env_->SyncDir(""));
}

INSTANTIATE_TEST_SUITE_P(BothEnvs, EnvContractTest,
                         ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& param_info) {
                           return param_info.param ? "MemEnv" : "StdEnv";
                         });

// The real file system only.
class StdEnvTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("lsm_stdenv_test_" + std::to_string(stamp));
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  Env* const env_ = Env::Default();
  std::filesystem::path dir_;
};

// A name without a directory part lives in the working directory.
TEST_F(StdEnvTest, RelativeNamesAreInTheWorkingDirectory) {
  const std::filesystem::path cwd = std::filesystem::current_path();
  std::filesystem::current_path(dir_);
  ASSERT_OK(WriteStringToFile(env_, "payload", "a"));
  const Status s = env_->RenameFile("a", "b");
  const bool moved = env_->FileExists("b");
  std::filesystem::current_path(cwd);
  EXPECT_OK(s);
  EXPECT_TRUE(moved);
}

#if !defined(_WIN32)
size_t OpenDescriptors() {
#if defined(__linux__)
  return static_cast<size_t>(
      std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                    std::filesystem::directory_iterator()));
#else
  return 0;  // not counted
#endif
}

// A lock held through another open file description, as by another process,
// makes LockFile fail until it is released. The failed call keeps no
// descriptor open.
TEST_F(StdEnvTest, LockHeldElsewhereFailsUntilReleased) {
  const std::string fname = (dir_ / "LOCK").string();
  const int fd = ::open(fname.c_str(), O_RDWR | O_CREAT, 0644);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(::flock(fd, LOCK_EX | LOCK_NB), 0);
  std::unique_ptr<FileLock> lock;
  const size_t fds = OpenDescriptors();
  EXPECT_TRUE(env_->LockFile(fname, &lock).is_io_error());
  EXPECT_EQ(OpenDescriptors(), fds);
  ::flock(fd, LOCK_UN);
  ::close(fd);
  EXPECT_OK(env_->LockFile(fname, &lock));
}

// A remove the file system refuses (here: in a read-only directory) is an
// IOError, not NotFound.
TEST_F(StdEnvTest, RefusedRemoveIsIOError) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores directory permissions";
  }
  const std::string fname = (dir_ / "f").string();
  ASSERT_OK(WriteStringToFile(env_, "x", fname));
  namespace fs = std::filesystem;
  fs::permissions(dir_, fs::perms::owner_read | fs::perms::owner_exec);
  const Status s = env_->RemoveFile(fname);
  fs::permissions(dir_, fs::perms::owner_all);
  EXPECT_TRUE(s.is_io_error()) << s.to_string();
  EXPECT_TRUE(env_->FileExists(fname));
}
#endif

TEST(MemEnvTest, RemovedFileStaysReadableThroughOpenHandle) {
  auto env = NewMemEnv();
  ASSERT_OK(WriteStringToFile(env.get(), "payload", "/f"));
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env->NewRandomAccessFile("/f", &r));
  ASSERT_OK(env->RemoveFile("/f"));
  char scratch[8];
  std::string_view result;
  ASSERT_OK(r->Read(0, 7, &result, scratch));
  EXPECT_EQ(result, "payload");
}

TEST(DirNameTest, ReturnsTheDirectoryPart) {
  EXPECT_EQ(DirName("db/000001.log"), "db");
  EXPECT_EQ(DirName("/a/b/c"), "/a/b");
  EXPECT_EQ(DirName("plain"), "");
}

}  // namespace
}  // namespace lsm
