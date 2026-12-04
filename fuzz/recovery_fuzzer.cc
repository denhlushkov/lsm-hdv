// F-02 end to end: StorageEngine::Open replaying an arbitrary WAL file.
//
// Oracle, with the WAL reader as the reference: if the reader finds damage
// (Corruption) or another format version (NotSupported), Open fails with
// that code; otherwise Open succeeds, the engine holds exactly the records
// the reader returned (applied in order), and it still holds them after
// another Close and Open (they are in tables then).
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace {

constexpr const char* kDb = "/db";

struct BaseDatabase {
  std::map<std::string, std::string> files;  // name -> contents
  std::string wal_name;
};

// An empty database after one session: CURRENT, a manifest and the empty
// WAL of that session.
const BaseDatabase& Base() {
  static const BaseDatabase base = [] {
    BaseDatabase b;
    auto env = lsm::NewMemEnv();
    lsm::Options options;
    options.env = env.get();
    std::unique_ptr<lsm::StorageEngine> db;
    FUZZ_CHECK(lsm::StorageEngine::Open(kDb, options, &db).ok());
    FUZZ_CHECK(db->Close().ok());
    db.reset();
    std::vector<std::string> names;
    FUZZ_CHECK(env->GetChildren(kDb, &names).ok());
    for (const auto& name : names) {
      std::string contents;
      FUZZ_CHECK(lsm::ReadFileToString(env.get(), std::string(kDb) + "/" + name,
                                       &contents).ok());
      if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
        b.wal_name = name;
      } else {
        b.files[name] = contents;
      }
    }
    FUZZ_CHECK(!b.wal_name.empty());
    return b;
  }();
  return base;
}

std::map<std::string, std::string> Contents(lsm::StorageEngine* db) {
  std::map<std::string, std::string> out;
  auto it = db->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace(std::string(it->key()), std::string(it->value()));
  }
  FUZZ_CHECK(it->status().ok());
  return out;
}

}  // namespace

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::string log;
  wal::EncodeFileHeader(&log);
  wal::EncodeRecord(wal::RecordType::kPut, "a", "1", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "b", std::string(150, 'x'), &log);
  wal::EncodeRecord(wal::RecordType::kDelete, "a", "", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "", "empty key", &log);
  return {"", log, log.substr(0, log.size() - 3)};
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  const std::string wal(reinterpret_cast<const char*>(data), size);
  const BaseDatabase& base = Base();
  auto env = NewMemEnv();
  FUZZ_CHECK(env->CreateDir(kDb).ok());
  for (const auto& [name, contents] : base.files) {
    FUZZ_CHECK(WriteStringToFile(env.get(), contents,
                                 std::string(kDb) + "/" + name, false).ok());
  }
  const std::string wal_path = std::string(kDb) + "/" + base.wal_name;
  FUZZ_CHECK(WriteStringToFile(env.get(), wal, wal_path, false).ok());

  // The reference: what the WAL reader makes of the same bytes.
  std::map<std::string, std::string> expected;
  Status reference;
  {
    std::unique_ptr<SequentialFile> file;
    FUZZ_CHECK(env->NewSequentialFile(wal_path, &file).ok());
    wal::Reader reader(file.get());
    wal::Record record;
    while (reader.ReadRecord(&record)) {
      if (record.type == wal::RecordType::kPut) {
        expected[record.key] = record.value;
      } else {
        expected.erase(record.key);
      }
    }
    reference = reader.status();
  }

  Options options;
  options.env = env.get();
  options.write_buffer_size = 4096;  // large logs flush during recovery
  std::unique_ptr<StorageEngine> db;
  const Status opened = StorageEngine::Open(kDb, options, &db);
  if (!reference.ok()) {
    FUZZ_CHECK(opened.code() == reference.code());
    return 0;
  }
  FUZZ_CHECK(opened.ok());
  FUZZ_CHECK(Contents(db.get()) == expected);
  FUZZ_CHECK(db->CheckInvariants().ok());
  FUZZ_CHECK(db->Close().ok());
  db.reset();
  FUZZ_CHECK(StorageEngine::Open(kDb, options, &db).ok());
  FUZZ_CHECK(Contents(db.get()) == expected);
  return 0;
}
