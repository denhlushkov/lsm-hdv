// F-02: the WAL reader on arbitrary bytes.
//
// Oracle: the records returned, encoded again, are exactly the first
// valid_bytes() bytes of the input (so they are an exact prefix of what was
// written, types and lengths included); the end of the log matches the
// status (clean or torn tail: OK and the whole input or a strict prefix of
// it was consumed; damage: Corruption; another format version:
// NotSupported); and every record obeys the format's rules.
#include <memory>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "lsm/env.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::vector<std::string> seeds = {""};
  std::string log;
  wal::EncodeFileHeader(&log);
  seeds.push_back(log);
  wal::EncodeRecord(wal::RecordType::kPut, "key", "value", &log);
  wal::EncodeRecord(wal::RecordType::kDelete, "key", "", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "", "", &log);
  seeds.push_back(log);
  wal::EncodeRecord(wal::RecordType::kPut, std::string(130, 'k'),
                    std::string(300, 'v'), &log);
  seeds.push_back(log);
  seeds.push_back(log.substr(0, log.size() - 7));  // torn tail
  seeds.push_back(log + std::string(20, '\0'));    // zero tail
  return seeds;
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  const std::string input(reinterpret_cast<const char*>(data), size);
  auto env = NewMemEnv();
  FUZZ_CHECK(WriteStringToFile(env.get(), input, "/f.log", false).ok());
  std::unique_ptr<SequentialFile> file;
  FUZZ_CHECK(env->NewSequentialFile("/f.log", &file).ok());

  wal::Reader reader(file.get());
  wal::Record record;
  std::string reencoded;
  size_t records = 0;
  while (reader.ReadRecord(&record)) {
    FUZZ_CHECK(++records <= size);  // every record has a header
    FUZZ_CHECK(record.type == wal::RecordType::kPut ||
               record.type == wal::RecordType::kDelete);
    FUZZ_CHECK(record.type == wal::RecordType::kPut || record.value.empty());
    FUZZ_CHECK(record.key.size() <= kMaxKeySize);
    FUZZ_CHECK(record.value.size() <= kMaxValueSize);
    if (reencoded.empty()) {
      wal::EncodeFileHeader(&reencoded);
    }
    wal::EncodeRecord(record.type, record.key, record.value, &reencoded);
  }
  FUZZ_CHECK(!reader.ReadRecord(&record));  // the end is final

  const uint64_t valid = reader.valid_bytes();
  FUZZ_CHECK(valid <= size);
  if (records == 0 && valid == wal::kFileHeaderSize) {
    wal::EncodeFileHeader(&reencoded);  // a valid header and no record
  }
  FUZZ_CHECK(reencoded.size() == valid);
  FUZZ_CHECK(input.compare(0, valid, reencoded) == 0);

  const Status& s = reader.status();
  switch (reader.end()) {
    case wal::LogEnd::kClean:
      FUZZ_CHECK(s.ok());
      FUZZ_CHECK(valid == size);
      break;
    case wal::LogEnd::kTornTail:
      FUZZ_CHECK(s.ok());
      FUZZ_CHECK(valid < size);
      break;
    case wal::LogEnd::kCorruption:
      FUZZ_CHECK(s.is_corruption());
      break;
    case wal::LogEnd::kNotSupported:
      FUZZ_CHECK(s.is_not_supported());
      FUZZ_CHECK(records == 0);  // only the file header has a version
      break;
    case wal::LogEnd::kIOError:     // MemEnv reads do not fail
    case wal::LogEnd::kNotReached:  // the reader has stopped
      FUZZ_CHECK(false);
      break;
  }
  return 0;
}
