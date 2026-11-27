// Sequential WAL reader used for crash recovery.
//
// Reading stops at the first record that cannot be trusted, and end()
// tells why:
//  * kClean:      the log ended after a complete record;
//  * kTornTail:   the last record (or the file header) was cut short by the
//                 end of the file, or the log ends in zero bytes -- a write
//                 interrupted by a crash; status() stays OK;
//  * kCorruption: a checksum mismatch, an unknown type, a DELETE with a
//                 value, a length above the limits, or a bad file header;
//  * kIOError:    the file could not be read;
//  * kNotSupported: the file has a newer format version.
// In every case each record before that point has been returned, and every
// later ReadRecord call returns false with the same status.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "db/dbformat.h"
#include "lsm/env.h"
#include "lsm/status.h"
#include "wal/log_format.h"

namespace lsm::wal {

enum class LogEnd {
  kNotReached,  // still reading
  kClean,
  kTornTail,
  kCorruption,
  kIOError,
  kNotSupported,
};

class Reader {
 public:
  explicit Reader(SequentialFile* file,
                  EntryLimits limits = kDefaultEntryLimits);
  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  // Reads the next record. Returns false once the log has ended.
  bool ReadRecord(Record* record);

  LogEnd end() const { return end_; }
  const Status& status() const { return status_; }
  bool tail_truncated() const { return end_ == LogEnd::kTornTail; }
  // File offset just past the last record that was returned (or past the
  // file header).
  uint64_t valid_bytes() const { return valid_bytes_; }

 private:
  // Reads up to n bytes into *out, stopping early only at end of file.
  Status ReadUpTo(size_t n, std::string* out);
  // Each Stop* sets the final state; it is set once.
  bool StopClean();
  bool StopTorn();
  bool StopCorrupt(const char* reason);
  bool StopError(const Status& s, LogEnd end);
  bool ReadFileHeader();
  // True if every remaining byte of the file is zero.
  bool RestIsZero(bool* io_failed);

  SequentialFile* file_;
  EntryLimits limits_;
  LogEnd end_ = LogEnd::kNotReached;
  Status status_;
  bool file_header_read_ = false;
  uint64_t valid_bytes_ = 0;
  std::unique_ptr<char[]> scratch_;
  std::string header_;
  std::string payload_;
};

}  // namespace lsm::wal
