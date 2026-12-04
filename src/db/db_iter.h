// The engine's user-facing iterator: turns a merged stream of internal keys
// into user keys at one snapshot sequence number.
//
// For each user key it yields the newest version with sequence <= the
// snapshot, and skips the key if that version is a tombstone. Bounds are
// [lower, upper) on user keys.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "db/dbformat.h"
#include "lsm/iterator.h"

namespace lsm {

// pin keeps the sources of `internal` alive (MemTables, Version).
std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<Iterator> internal,
                                        const Comparator* user_comparator,
                                        SequenceNumber snapshot,
                                        std::optional<std::string> lower,
                                        std::optional<std::string> upper,
                                        std::shared_ptr<const void> pin);

}  // namespace lsm
