// VersionEdit: one change to the set of live files, as stored in the
// manifest (design doc, section 2.3 "File Manifest"; 9.2).
//
// Encoding: a sequence of fields, each a varint32 tag followed by its value:
//   1 comparator name    length-prefixed string
//   2 log number         varint64  (WAL files below it are obsolete)
//   3 next file number   varint64
//   4 last sequence      varint64
//   5 deleted file       varint32 level | varint64 number
//   6 new file           varint32 level | varint64 number | varint64 size |
//                        varint64 entries | lp smallest | lp largest
// An unknown tag, a truncated field or a level outside [0, kNumLevels) is
// Corruption.
#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db/builder.h"
#include "db/dbformat.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr int kNumLevels = 2;  // Level 0 (flushes) and Level 1

class VersionEdit {
 public:
  std::optional<std::string> comparator_name;
  std::optional<FileNumber> log_number;
  std::optional<FileNumber> next_file_number;
  std::optional<SequenceNumber> last_sequence;
  std::set<std::pair<int, FileNumber>> deleted_files;
  std::vector<std::pair<int, FileMetaData>> new_files;

  void AddFile(int level, FileMetaData meta) {
    new_files.emplace_back(level, std::move(meta));
  }
  void DeleteFile(int level, FileNumber number) {
    deleted_files.emplace(level, number);
  }

  // Appends the encoding to *dst.
  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(std::string_view input);
};

}  // namespace lsm
