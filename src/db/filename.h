// Names of the files inside a database directory.
//   <dbname>/000007.log        WAL file #7 (one per MemTable)
//   <dbname>/000012.sst        SSTable #12
//   <dbname>/000012.tmp        file being written (renamed when complete)
//   <dbname>/MANIFEST-000005   manifest: log of version edits
//   <dbname>/CURRENT           name of the live manifest
//   <dbname>/LOCK              held while the database is open
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "db/dbformat.h"

namespace lsm {

enum class FileType {
  kWalFile,
  kTableFile,
  kTempFile,
  kManifestFile,
  kCurrentFile,
  kLockFile,
};

std::string WalFileName(const std::string& dbname, FileNumber number);
std::string TableFileName(const std::string& dbname, FileNumber number);
std::string TempFileName(const std::string& dbname, FileNumber number);
std::string ManifestFileName(const std::string& dbname, FileNumber number);
std::string CurrentFileName(const std::string& dbname);
std::string LockFileName(const std::string& dbname);

// Parses a file name (without directory). Returns false for foreign files.
// CURRENT and LOCK get number 0.
bool ParseFileName(std::string_view filename, FileNumber* number,
                   FileType* type);

}  // namespace lsm
