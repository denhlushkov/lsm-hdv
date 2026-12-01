#include "db/db_iter.h"

#include <cassert>

namespace lsm {

namespace {

class DBIterator final : public Iterator {
 public:
  DBIterator(std::unique_ptr<Iterator> internal, const Comparator* ucmp,
             SequenceNumber snapshot, std::optional<std::string> lower,
             std::optional<std::string> upper, std::shared_ptr<const void> pin)
      : internal_(std::move(internal)),
        ucmp_(ucmp),
        snapshot_(snapshot),
        lower_(std::move(lower)),
        upper_(std::move(upper)),
        pin_(std::move(pin)) {}

  bool Valid() const override { return valid_; }
  std::string_view key() const override {
    assert(valid_);
    return key_;
  }
  std::string_view value() const override {
    assert(valid_);
    return internal_->value();
  }
  Status status() const override { return status_; }

  void SeekToFirst() override {
    if (lower_) {
      Seek(*lower_);
      return;
    }
    if (!status_.ok()) {
      return;
    }
    internal_->SeekToFirst();
    FindNextVisible(/*skip_current=*/false);
  }

  void Seek(std::string_view target) override {
    if (!status_.ok()) {
      return;
    }
    if (lower_ && ucmp_->Compare(target, *lower_) < 0) {
      target = *lower_;
    }
    internal_->Seek(LookupKey(target, snapshot_).internal_key());
    FindNextVisible(/*skip_current=*/false);
  }

  void Next() override {
    assert(valid_);
    // key_ holds the current user key; skip its older versions.
    internal_->Next();
    FindNextVisible(/*skip_current=*/true);
  }

 private:
  // Moves internal_ to the newest visible version of the next user key
  // that has a value. With skip_current, entries of key_ are skipped first.
  void FindNextVisible(bool skip_current) {
    valid_ = false;
    bool skipping = skip_current;
    while (internal_->Valid()) {
      ParsedInternalKey parsed;
      if (!ParseInternalKey(internal_->key(), &parsed)) {
        status_ = Status::Corruption("malformed internal key");
        return;
      }
      if (upper_ && ucmp_->Compare(parsed.user_key, *upper_) >= 0) {
        break;
      }
      const bool hidden = parsed.sequence > snapshot_;
      const bool shadowed =
          skipping && ucmp_->Compare(parsed.user_key, key_) == 0;
      if (!hidden && !shadowed) {
        key_.assign(parsed.user_key.data(), parsed.user_key.size());
        if (parsed.type == kTypeValue) {
          valid_ = true;
          return;
        }
        skipping = true;  // a tombstone hides the older versions of key_
      }
      internal_->Next();
    }
    if (!internal_->status().ok()) {
      status_ = internal_->status();
    }
  }

  std::unique_ptr<Iterator> internal_;
  const Comparator* const ucmp_;
  const SequenceNumber snapshot_;
  const std::optional<std::string> lower_;
  const std::optional<std::string> upper_;
  std::shared_ptr<const void> pin_;
  bool valid_ = false;
  std::string key_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<Iterator> internal,
                                        const Comparator* user_comparator,
                                        SequenceNumber snapshot,
                                        std::optional<std::string> lower,
                                        std::optional<std::string> upper,
                                        std::shared_ptr<const void> pin) {
  return std::make_unique<DBIterator>(std::move(internal), user_comparator,
                                      snapshot, std::move(lower),
                                      std::move(upper), std::move(pin));
}

}  // namespace lsm
