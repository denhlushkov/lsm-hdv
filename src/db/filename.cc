#include "db/filename.h"

#include <cstdio>
#include <limits>

namespace lsm {

namespace {

constexpr std::string_view kManifestPrefix = "MANIFEST-";

std::string MakeFileName(const std::string& dbname, FileNumber number,
                         const char* suffix) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "/%06llu.%s",
                static_cast<unsigned long long>(number.value), suffix);
  return dbname + buf;
}

// Parses a non-empty decimal number; false on overflow or other text.
bool ParseNumber(std::string_view digits, uint64_t* value) {
  if (digits.empty()) {
    return false;
  }
  uint64_t v = 0;
  for (char c : digits) {
    if (c < '0' || c > '9') {
      return false;
    }
    const auto d = static_cast<uint64_t>(c - '0');
    if (v > (std::numeric_limits<uint64_t>::max() - d) / 10) {
      return false;
    }
    v = v * 10 + d;
  }
  *value = v;
  return true;
}

}  // namespace

std::string WalFileName(const std::string& dbname, FileNumber number) {
  return MakeFileName(dbname, number, "log");
}

std::string TableFileName(const std::string& dbname, FileNumber number) {
  return MakeFileName(dbname, number, "sst");
}

std::string TempFileName(const std::string& dbname, FileNumber number) {
  return MakeFileName(dbname, number, "tmp");
}

std::string ManifestFileName(const std::string& dbname, FileNumber number) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "/MANIFEST-%06llu",
                static_cast<unsigned long long>(number.value));
  return dbname + buf;
}

std::string CurrentFileName(const std::string& dbname) {
  return dbname + "/CURRENT";
}

std::string LockFileName(const std::string& dbname) { return dbname + "/LOCK"; }

bool ParseFileName(std::string_view filename, FileNumber* number,
                   FileType* type) {
  uint64_t value = 0;
  if (filename == "CURRENT") {
    *type = FileType::kCurrentFile;
  } else if (filename == "LOCK") {
    *type = FileType::kLockFile;
  } else if (filename.starts_with(kManifestPrefix)) {
    if (!ParseNumber(filename.substr(kManifestPrefix.size()), &value)) {
      return false;
    }
    *type = FileType::kManifestFile;
  } else {
    const size_t dot = filename.find('.');
    if (dot == std::string_view::npos ||
        !ParseNumber(filename.substr(0, dot), &value)) {
      return false;
    }
    const std::string_view suffix = filename.substr(dot);
    if (suffix == ".log") {
      *type = FileType::kWalFile;
    } else if (suffix == ".sst") {
      *type = FileType::kTableFile;
    } else if (suffix == ".tmp") {
      *type = FileType::kTempFile;
    } else {
      return false;
    }
  }
  *number = FileNumber(value);
  return true;
}

}  // namespace lsm
