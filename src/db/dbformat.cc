#include "db/dbformat.h"

#include "util/coding.h"

namespace lsm {

void AppendInternalKey(std::string* result, const ParsedInternalKey& key) {
  result->append(key.user_key.data(), key.user_key.size());
  PutFixed64(result, PackTag(key.sequence, key.type));
}

std::string MakeInternalKey(std::string_view user_key, SequenceNumber seq,
                            ValueType type) {
  std::string result;
  result.reserve(user_key.size() + kTagSize);
  AppendInternalKey(&result, ParsedInternalKey(user_key, seq, type));
  return result;
}

bool ParseInternalKey(std::string_view internal_key,
                      ParsedInternalKey* result) {
  const size_t n = internal_key.size();
  if (n < kTagSize) {
    return false;
  }
  const UnpackedTag tag = UnpackTag(DecodeFixed64(internal_key.data() + n - kTagSize));
  if (!IsValidValueType(tag.type)) {
    return false;
  }
  result->user_key = internal_key.substr(0, n - kTagSize);
  result->sequence = tag.sequence;
  result->type = static_cast<ValueType>(tag.type);
  return true;
}

InternalKeyComparator::InternalKeyComparator(const Comparator* user_comparator)
    : user_comparator_(user_comparator),
      name_(std::string("lsm.InternalKeyComparator:") +
            user_comparator->Name()) {}

bool InternalKeyComparator::IsWellFormed(std::string_view key) const {
  ParsedInternalKey parsed;
  return ParseInternalKey(key, &parsed);
}

int InternalKeyComparator::Compare(std::string_view a,
                                   std::string_view b) const {
  assert(a.size() >= kTagSize && b.size() >= kTagSize);
  int r = user_comparator_->Compare(ExtractUserKey(a), ExtractUserKey(b));
  if (r == 0) {
    const uint64_t atag = DecodeFixed64(a.data() + a.size() - kTagSize);
    const uint64_t btag = DecodeFixed64(b.data() + b.size() - kTagSize);
    if (atag > btag) {
      r = -1;  // newer (larger sequence) sorts first
    } else if (atag < btag) {
      r = +1;
    }
  }
  return r;
}

}  // namespace lsm
