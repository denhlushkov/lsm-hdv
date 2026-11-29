// Property-based tests with RapidCheck (design doc, level L2).
//
// Generators. RapidCheck grows a size parameter from 0 to 100 during a run,
// and gen::inRange draws from only the first (size / 100) part of its range.
// Parameters that must take values from their whole range from the first
// case on are drawn with Full(), which resizes the generator to the full
// size (it still shrinks towards the minimum). Keys come from a small
// alphabet ({a, b}, length 0..4) so that keys are often prefixes and
// suffixes of each other, and one value in eight has a length around the
// one-byte varint boundary or is long.
//
// Replay a failure with RC_PARAMS="seed=<seed>" (the seed is printed in the
// failure message); a counterexample is then kept as a unit test.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <rapidcheck.h>
#include <rapidcheck/gtest.h>

#include "cache/lru_cache.h"
#include "db/dbformat.h"
#include "db/version_set.h"
#include "filter/bloom_filter.h"
#include "lsm/db.h"
#include "memtable/memtable.h"
#include "sstable/block.h"
#include "sstable/block_builder.h"
#include "sstable/format.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"
#include "table_fixtures.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using test::KVMap;

// One put or delete. Keys come from the small alphabet.
struct Op {
  bool is_delete = false;
  std::string key;
  std::string value;
};

template <typename T>
rc::Gen<T> Full(rc::Gen<T> g) {
  return rc::gen::resize(100, std::move(g));
}

const std::vector<std::string>& AlphabetKeys() {
  static const std::vector<std::string> keys = test::SmallAlphabetKeys(4);
  return keys;
}

rc::Gen<std::string> AlphabetKey() { return rc::gen::elementOf(AlphabetKeys()); }

// Arbitrary bytes of one of the lengths around the varint boundary.
rc::Gen<std::string> BoundaryLengthString() {
  return rc::gen::mapcat(
      rc::gen::elementOf(test::LengthsAroundVarintBoundary()), [](size_t n) {
        return rc::gen::container<std::string>(n, rc::gen::arbitrary<char>());
      });
}

rc::Gen<std::string> Value() {
  return rc::gen::weightedOneOf<std::string>(
      {{7, rc::gen::arbitrary<std::string>()}, {1, BoundaryLengthString()}});
}

// Keys of every shape: small alphabet, arbitrary bytes, long shared prefixes.
rc::Gen<std::string> AnyKey() {
  return rc::gen::weightedOneOf<std::string>(
      {{3, AlphabetKey()},
       {2, rc::gen::arbitrary<std::string>()},
       {1, rc::gen::map(rc::gen::inRange(0, 1000), [](int i) {
          return test::KeysWithLongSharedPrefixes(i + 1).back();
        })}});
}

rc::Gen<KVMap> AnyMap() {
  return rc::gen::container<KVMap>(AnyKey(), Value());
}

}  // namespace
}  // namespace lsm

namespace rc {
template <>
struct Arbitrary<lsm::Op> {
  static Gen<lsm::Op> arbitrary() {
    return gen::build<lsm::Op>(
        // Deletes are 1 in 4 operations.
        gen::set(&lsm::Op::is_delete, gen::element(true, false, false, false)),
        gen::set(&lsm::Op::key, lsm::AlphabetKey()),
        gen::set(&lsm::Op::value, lsm::Value()));
  }
};
}  // namespace rc

namespace lsm {
namespace {

// Versions of each key in a history of ops with sequence numbers 1, 2, ...
class VersionModel {
 public:
  explicit VersionModel(const std::vector<Op>& ops) {
    SequenceNumber seq = 0;
    for (const Op& op : ops) {
      versions_[op.key].emplace_back(++seq, &op);
    }
    last_ = seq;
  }
  SequenceNumber last_sequence() const { return last_; }

  // Newest version of key with a sequence at most s.
  LookupResult Get(const std::string& key, SequenceNumber s,
                   std::string* value) const {
    auto it = versions_.find(key);
    if (it == versions_.end()) {
      return LookupResult::kNotPresent;
    }
    const Op* newest = nullptr;
    for (const auto& [seq, op] : it->second) {
      if (seq <= s) {
        newest = op;
      }
    }
    if (newest == nullptr) {
      return LookupResult::kNotPresent;
    }
    if (newest->is_delete) {
      return LookupResult::kDeleted;
    }
    *value = newest->value;
    return LookupResult::kFound;
  }

 private:
  std::map<std::string, std::vector<std::pair<SequenceNumber, const Op*>>>
      versions_;
  SequenceNumber last_ = 0;
};

std::shared_ptr<MemTable> FillMemTable(const InternalKeyComparator& icmp,
                                       const std::vector<Op>& ops) {
  auto mem = MemTable::Create(icmp);
  SequenceNumber seq = 1;
  for (const Op& op : ops) {
    const Status s = op.is_delete ? mem->Delete(seq, op.key)
                                  : mem->Put(seq, op.key, op.value);
    RC_ASSERT(s.ok());
    ++seq;
  }
  return mem;
}

using Entries = std::vector<std::pair<std::string, std::string>>;

Entries Drain(Iterator* it) {
  Entries out;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  RC_ASSERT(it->status().ok());
  return out;
}

// Writes the MemTable to /t.sst as a table of internal keys.
std::shared_ptr<Table> FlushToTable(Env* env, const TableOptions& topts,
                                    const MemTable& mem) {
  std::unique_ptr<WritableFile> file;
  RC_ASSERT(env->NewWritableFile("/t.sst", &file).ok());
  TableBuilder builder(topts, file.get());
  auto mit = mem.NewIterator();
  for (mit->SeekToFirst(); mit->Valid(); mit->Next()) {
    builder.Add(mit->key(), mit->value());
  }
  RC_ASSERT(builder.Finish().ok());
  RC_ASSERT(file->Close().ok());
  std::shared_ptr<Table> table;
  RC_ASSERT(test::OpenTable(env, "/t.sst", topts, nullptr, &table).ok());
  return table;
}

// ---------------------------------------------------------------- encoding

RC_GTEST_PROP(CodingProperty, VarintRoundTrip,
              (const std::vector<uint64_t>& values)) {
  std::string buf;
  for (uint64_t v : values) {
    PutVarint64(&buf, v);
  }
  std::string_view input(buf);
  for (uint64_t expected : values) {
    uint64_t actual = 0;
    RC_ASSERT(GetVarint64(&input, &actual));
    RC_ASSERT(actual == expected);
  }
  RC_ASSERT(input.empty());
}

// Over well-formed internal keys the comparator is a total order: the one
// of (user key ascending, sequence descending, type descending).
RC_GTEST_PROP(ComparatorProperty, InternalKeyOrderIsTheTupleOrder, ()) {
  InternalKeyComparator icmp(BytewiseComparator());
  struct Key {
    std::string user;
    SequenceNumber seq;
    ValueType type;
    std::string encoded;
  };
  auto make = [&] {
    Key k;
    k.user = *AnyKey();
    k.seq = *rc::gen::weightedOneOf<SequenceNumber>(
        {{3, rc::gen::inRange<SequenceNumber>(0, 4)},
         {1, rc::gen::inRange<SequenceNumber>(0, kMaxSequenceNumber)},
         {1, rc::gen::just(kMaxSequenceNumber)}});
    k.type = *rc::gen::element(kTypeValue, kTypeDeletion);
    k.encoded = MakeInternalKey(k.user, k.seq, k.type);
    RC_ASSERT(icmp.IsWellFormed(k.encoded));
    return k;
  };
  const Key a = make(), b = make(), c = make();
  auto sign = [](int x) { return (x > 0) - (x < 0); };
  auto tuple_cmp = [](const Key& x, const Key& y) {
    if (int r = x.user.compare(y.user); r != 0) {
      return r < 0 ? -1 : 1;
    }
    if (x.seq != y.seq) {
      return x.seq > y.seq ? -1 : 1;
    }
    if (x.type != y.type) {
      return x.type > y.type ? -1 : 1;
    }
    return 0;
  };
  for (const auto* x : {&a, &b, &c}) {
    RC_ASSERT(icmp.Compare(x->encoded, x->encoded) == 0);
    for (const auto* y : {&a, &b, &c}) {
      const int r = sign(icmp.Compare(x->encoded, y->encoded));
      RC_ASSERT(r == -sign(icmp.Compare(y->encoded, x->encoded)));
      RC_ASSERT(r == tuple_cmp(*x, *y));
    }
  }
  if (icmp.Compare(a.encoded, b.encoded) <= 0 &&
      icmp.Compare(b.encoded, c.encoded) <= 0) {
    RC_ASSERT(icmp.Compare(a.encoded, c.encoded) <= 0);
  }
}

// ------------------------------------------------------------------- block

void CheckBlockMatches(const KVMap& entries, int restart_interval) {
  BlockBuilder builder(restart_interval, BytewiseComparator());
  for (const auto& [k, v] : entries) {
    builder.Add(k, v);
  }
  std::shared_ptr<const Block> block;
  RC_ASSERT(Block::Create(std::string(builder.Finish()), &block).ok());

  auto it = NewBlockIterator(block, BytewiseComparator());
  const Entries decoded = Drain(it.get());
  RC_ASSERT(decoded == Entries(entries.begin(), entries.end()));

  // Seek agrees with std::map::lower_bound, for present and absent targets.
  for (int i = 0; i < 4; ++i) {
    const std::string target = *AnyKey();
    it->Seek(target);
    const auto expected = entries.lower_bound(target);
    if (expected == entries.end()) {
      RC_ASSERT(!it->Valid());
    } else {
      RC_ASSERT(it->Valid());
      RC_ASSERT(std::string(it->key()) == expected->first);
      RC_ASSERT(std::string(it->value()) == expected->second);
    }
    RC_ASSERT(it->status().ok());
  }
}

// P-01: decodeBlock(encodeBlock(entries)) == entries.
RC_GTEST_PROP(BlockProperty, P01_EncodeDecodeRoundTrip, ()) {
  CheckBlockMatches(*AnyMap(), *Full(rc::gen::inRange(1, 33)));
}

// The same with arbitrary byte strings as keys.
RC_GTEST_PROP(BlockProperty, P01_ArbitraryKeysRoundTrip,
              (const std::map<std::string, std::string>& entries)) {
  CheckBlockMatches(entries, *Full(rc::gen::inRange(1, 33)));
}

size_t CommonPrefix(std::string_view a, std::string_view b) {
  size_t n = 0;
  while (n < a.size() && n < b.size() && a[n] == b[n]) {
    ++n;
  }
  return n;
}

// Decodes a raw block from its format (design doc 9.2) and checks the
// restart rule for interval r: entry j is a restart point exactly when j is
// a multiple of r, the restart array lists exactly those entries, a restart
// entry stores its full key, and every other entry shares exactly the
// longest common prefix with the key before it.
Entries DecodeRawBlock(std::string_view contents, int r) {
  RC_ASSERT(contents.size() >= size_t{4});
  const uint32_t count = DecodeFixed32(contents.data() + contents.size() - 4);
  RC_ASSERT(contents.size() >= 4 * (size_t{count} + 1));
  const size_t restart_offset = contents.size() - 4 * (size_t{count} + 1);
  std::vector<uint32_t> restarts;
  for (uint32_t i = 0; i < count; ++i) {
    restarts.push_back(DecodeFixed32(contents.data() + restart_offset + 4 * i));
  }

  Entries entries;
  std::vector<uint32_t> expected_restarts;
  std::string_view in = contents.substr(0, restart_offset);
  std::string prev;
  for (size_t j = 0; !in.empty(); ++j) {
    const auto offset = static_cast<uint32_t>(restart_offset - in.size());
    uint32_t shared = 0, non_shared = 0, value_len = 0;
    RC_ASSERT(GetVarint32(&in, &shared));
    RC_ASSERT(GetVarint32(&in, &non_shared));
    RC_ASSERT(GetVarint32(&in, &value_len));
    RC_ASSERT(shared <= prev.size());
    RC_ASSERT(in.size() >= size_t{non_shared} + value_len);
    std::string key = prev.substr(0, shared);
    key.append(in.substr(0, non_shared));
    in.remove_prefix(non_shared);
    std::string value(in.substr(0, value_len));
    in.remove_prefix(value_len);
    if (j % static_cast<size_t>(r) == 0) {
      expected_restarts.push_back(offset);
      RC_ASSERT(shared == 0u);
    } else {
      RC_ASSERT(shared == CommonPrefix(prev, key));
    }
    prev = key;
    entries.emplace_back(std::move(key), std::move(value));
  }
  RC_ASSERT(restarts == expected_restarts);
  return entries;
}

std::string_view BlockAt(const std::string& file, const BlockHandle& h) {
  RC_ASSERT(h.offset() + h.size() + kBlockTrailerSize <= file.size());
  const std::string_view contents(file.data() + h.offset(), h.size());
  RC_ASSERT(DecodeFixed32(file.data() + h.offset() + h.size()) ==
            crc32::Value(contents));
  return contents;
}

// PP3: the configured restart interval, checked on the raw blocks of a
// table: data blocks with interval r, the index block with r = 1.
RC_GTEST_PROP(TableProperty, PP3_RestartIntervalOnRawBlocks, ()) {
  const KVMap data = *rc::gen::nonEmpty(AnyMap());
  const int r = *Full(rc::gen::inRange(1, 33));
  auto env = NewMemEnv();
  TableOptions topts = test::PlainTableOptions();
  topts.block_restart_interval = r;
  topts.block_size = *Full(rc::gen::inRange<size_t>(16, 1024));
  RC_ASSERT(test::WriteTable(env.get(), "/t.sst", topts, data).status.ok());
  std::string file;
  RC_ASSERT(ReadFileToString(env.get(), "/t.sst", &file).ok());

  Footer footer;
  RC_ASSERT(footer
                .DecodeFrom(std::string_view(file).substr(
                    file.size() - Footer::kEncodedLength))
                .ok());
  const Entries index = DecodeRawBlock(BlockAt(file, footer.index_handle()), 1);
  Entries all;
  for (const auto& [last_key, encoded_handle] : index) {
    BlockHandle handle;
    std::string_view in(encoded_handle);
    RC_ASSERT(handle.DecodeFrom(&in).ok());
    const Entries block = DecodeRawBlock(BlockAt(file, handle), r);
    RC_ASSERT(!block.empty());
    RC_ASSERT(block.back().first == last_key);  // index key = last key
    all.insert(all.end(), block.begin(), block.end());
  }
  RC_ASSERT(all == Entries(data.begin(), data.end()));
}

// ---------------------------------------------------------------- memtable

// P-02: a lookup returns the last operation on the key: its value, or
// kDeleted after a delete (and kNotPresent for a key never written).
RC_GTEST_PROP(MemTableProperty, P02_ReadAfterDelete,
              (const std::vector<Op>& ops)) {
  InternalKeyComparator icmp(BytewiseComparator());
  auto mem = FillMemTable(icmp, ops);
  const VersionModel model(ops);
  for (const auto& key : AlphabetKeys()) {
    std::string expected, value;
    const LookupResult want = model.Get(key, kMaxSequenceNumber, &expected);
    const LookupResult got = mem->Get(LookupKey(key, kMaxSequenceNumber), &value);
    RC_ASSERT(got == want);
    if (want == LookupResult::kFound) {
      RC_ASSERT(value == expected);
    }
  }
}

// P-03: iteration yields strictly increasing keys, and the table flushed
// from a MemTable holds exactly the MemTable's entries.
RC_GTEST_PROP(IteratorProperty, P03_StrictlyIncreasingKeys,
              (const std::vector<Op>& ops)) {
  InternalKeyComparator icmp(BytewiseComparator());
  auto mem = FillMemTable(icmp, ops);
  auto env = NewMemEnv();
  TableOptions topts(&icmp, /*filter_over_user_keys=*/true);
  topts.block_size = *Full(rc::gen::inRange<size_t>(16, 512));
  auto table = FlushToTable(env.get(), topts, *mem);

  auto mit = mem->NewIterator();
  const Entries from_mem = Drain(mit.get());
  RC_ASSERT(from_mem.size() == ops.size());
  for (size_t i = 1; i < from_mem.size(); ++i) {
    RC_ASSERT(icmp.Compare(from_mem[i - 1].first, from_mem[i].first) < 0);
  }
  auto tit = table->NewIterator();
  RC_ASSERT(Drain(tit.get()) == from_mem);
}

// ------------------------------------------------------------------- table

// PP1: a lookup of any key at any snapshot s in a flushed table returns the
// newest version of the key with a sequence at most s (value or tombstone),
// or nothing if there is none.
RC_GTEST_PROP(TableProperty, PP1_LookupAtEverySnapshotMatchesVersionModel,
              (const std::vector<Op>& ops)) {
  InternalKeyComparator icmp(BytewiseComparator());
  auto mem = FillMemTable(icmp, ops);
  const VersionModel model(ops);
  auto env = NewMemEnv();
  TableOptions topts(&icmp, /*filter_over_user_keys=*/true);
  topts.block_size = *Full(rc::gen::inRange<size_t>(16, 256));
  topts.block_restart_interval = *Full(rc::gen::inRange(1, 17));
  topts.bloom_bits_per_key = *Full(rc::gen::inRange(0, 16));
  auto table = FlushToTable(env.get(), topts, *mem);

  for (SequenceNumber s = 0; s <= model.last_sequence(); ++s) {
    for (const auto& key : AlphabetKeys()) {
      std::string expected, value;
      const LookupResult want = model.Get(key, s, &expected);
      LookupResult got = LookupResult::kNotPresent;
      RC_ASSERT(TableGet(*table, LookupKey(key, s), BytewiseComparator(),
                         &value, &got)
                    .ok());
      RC_ASSERT(got == want);
      if (want == LookupResult::kFound) {
        RC_ASSERT(value == expected);
      }
    }
  }
}

// Every written pair is readable by Get and by a scan; absent keys are not.
RC_GTEST_PROP(TableProperty, BuildReadRoundTrip, ()) {
  const KVMap data = *AnyMap();
  auto env = NewMemEnv();
  TableOptions topts = test::PlainTableOptions();
  topts.block_size = *Full(rc::gen::inRange<size_t>(16, 4096));
  topts.block_restart_interval = *Full(rc::gen::inRange(1, 20));
  topts.bloom_bits_per_key = *Full(rc::gen::inRange(0, 16));
  RC_ASSERT(test::WriteTable(env.get(), "/t.sst", topts, data).status.ok());
  LRUCache cache(8192, 0);
  std::shared_ptr<Table> table;
  RC_ASSERT(test::OpenTable(env.get(), "/t.sst", topts, &cache, &table).ok());

  std::string value;
  bool found = false;
  for (const auto& [k, v] : data) {
    RC_ASSERT(table->Get(k, &value, &found).ok());
    RC_ASSERT(found);
    RC_ASSERT(value == v);
  }
  for (int i = 0; i < 8; ++i) {
    const std::string probe = *AnyKey();
    RC_ASSERT(table->Get(probe, &value, &found).ok());
    RC_ASSERT(found == (data.count(probe) > 0));
  }
  Status s;
  RC_ASSERT(test::ScanTable(*table, &s) == data);
  RC_ASSERT(s.ok());
}

// PP2: two tables with the same block layout but different bytes, on one
// small shared cache, each return their own data in any interleaving.
RC_GTEST_PROP(TableProperty, PP2_TwoTablesOnOneCacheReturnTheirOwnData, ()) {
  const auto keys =
      *rc::gen::nonEmpty(rc::gen::container<std::set<std::string>>(AnyKey()));
  KVMap a, b;
  for (const auto& k : keys) {
    std::string v = *rc::gen::nonEmpty(rc::gen::arbitrary<std::string>());
    a[k] = v;
    for (char& c : v) {
      c = static_cast<char>(c ^ 0x5a);  // same length, other bytes
    }
    b[k] = v;
  }
  auto env = NewMemEnv();
  TableOptions topts = test::PlainTableOptions();
  topts.block_size = *Full(rc::gen::inRange<size_t>(16, 256));
  RC_ASSERT(test::WriteTable(env.get(), "/a.sst", topts, a).status.ok());
  RC_ASSERT(test::WriteTable(env.get(), "/b.sst", topts, b).status.ok());
  LRUCache cache(*Full(rc::gen::inRange<size_t>(64, 4096)),
                 *Full(rc::gen::inRange(0, 3)));
  std::shared_ptr<Table> ta, tb;
  RC_ASSERT(test::OpenTable(env.get(), "/a.sst", topts, &cache, &ta).ok());
  RC_ASSERT(test::OpenTable(env.get(), "/b.sst", topts, &cache, &tb).ok());

  const std::vector<std::string> key_list(keys.begin(), keys.end());
  const auto reads = *rc::gen::container<std::vector<std::pair<bool, size_t>>>(
      rc::gen::pair(rc::gen::arbitrary<bool>(),
                    rc::gen::inRange<size_t>(0, key_list.size())));
  for (const auto& [from_a, i] : reads) {
    const KVMap& expected = from_a ? a : b;
    const Table& table = from_a ? *ta : *tb;
    std::string value;
    bool found = false;
    RC_ASSERT(table.Get(key_list[i], &value, &found).ok());
    RC_ASSERT(found);
    RC_ASSERT(value == expected.at(key_list[i]));
  }
  Status s;
  RC_ASSERT(test::ScanTable(*ta, &s) == a);
  RC_ASSERT(s.ok());
  RC_ASSERT(test::ScanTable(*tb, &s) == b);
  RC_ASSERT(s.ok());
}

// --------------------------------------------------------------------- WAL

rc::Gen<Op> BinaryOp() {
  return rc::gen::build<Op>(
      rc::gen::set(&Op::is_delete, rc::gen::element(true, false, false, false)),
      rc::gen::set(&Op::key, rc::gen::weightedOneOf<std::string>(
                                 {{3, rc::gen::arbitrary<std::string>()},
                                  {1, BoundaryLengthString()}})),
      rc::gen::set(&Op::value, Value()));
}

// Writes the ops as a WAL; returns the file and the offset at which each
// record ends.
std::string WriteLog(const std::vector<Op>& ops, std::vector<size_t>* ends) {
  auto env = NewMemEnv();
  std::unique_ptr<WritableFile> file;
  RC_ASSERT(env->NewWritableFile("/w.log", &file).ok());
  wal::Writer writer(file.get());
  ends->clear();
  for (const Op& op : ops) {
    RC_ASSERT((op.is_delete ? writer.AddDelete(op.key)
                            : writer.AddPut(op.key, op.value))
                  .ok());
    ends->push_back(writer.bytes_written());
  }
  RC_ASSERT(file->Close().ok());
  std::string contents;
  RC_ASSERT(ReadFileToString(env.get(), "/w.log", &contents).ok());
  return contents;
}

struct LogRead {
  std::vector<Op> records;
  Status status;
  wal::LogEnd end = wal::LogEnd::kNotReached;
};

LogRead ReadLog(const std::string& contents) {
  auto env = NewMemEnv();
  RC_ASSERT(WriteStringToFile(env.get(), contents, "/w.log", false).ok());
  std::unique_ptr<SequentialFile> file;
  RC_ASSERT(env->NewSequentialFile("/w.log", &file).ok());
  wal::Reader reader(file.get());
  LogRead out;
  wal::Record rec;
  while (reader.ReadRecord(&rec)) {
    out.records.push_back(
        Op{rec.type == wal::RecordType::kDelete, rec.key, rec.value});
  }
  out.status = reader.status();
  out.end = reader.end();
  return out;
}

bool SameRecords(const std::vector<Op>& got, const std::vector<Op>& want,
                 size_t n) {
  if (got.size() != n) {
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    if (got[i].is_delete != want[i].is_delete || got[i].key != want[i].key ||
        got[i].value != (want[i].is_delete ? "" : want[i].value)) {
      return false;
    }
  }
  return true;
}

// Round trip for arbitrary binary keys and values, ending cleanly.
RC_GTEST_PROP(WalProperty, WriteReadRoundTrip, ()) {
  const auto ops = *rc::gen::container<std::vector<Op>>(BinaryOp());
  std::vector<size_t> ends;
  const LogRead read = ReadLog(WriteLog(ops, &ends));
  RC_ASSERT(SameRecords(read.records, ops, ops.size()));
  RC_ASSERT(read.status.ok());
  RC_ASSERT(read.end == wal::LogEnd::kClean);
}

// One changed byte anywhere: the reader returns exactly the records before
// the damaged one and reports Corruption (NotSupported for the version
// field of the file header). Intact records after the damage are never
// reported as a clean end.
RC_GTEST_PROP(WalProperty, ChangedByteGivesPrefixAndCorruption, ()) {
  const auto ops = *rc::gen::nonEmpty(rc::gen::container<std::vector<Op>>(BinaryOp()));
  std::vector<size_t> ends;
  std::string contents = WriteLog(ops, &ends);
  const size_t pos = *Full(rc::gen::inRange<size_t>(0, contents.size()));
  contents[pos] = static_cast<char>(contents[pos] ^ *rc::gen::inRange(1, 256));

  size_t damaged = 0;  // index of the record that holds pos
  while (damaged < ends.size() && ends[damaged] <= pos) {
    ++damaged;
  }
  const LogRead read = ReadLog(contents);
  RC_ASSERT(SameRecords(read.records, ops, pos < wal::kFileHeaderSize ? 0 : damaged));
  if (pos >= 4 && pos < wal::kFileHeaderSize) {
    RC_ASSERT(read.status.is_not_supported());
  } else {
    RC_ASSERT(read.status.is_corruption());
  }
}

// A cut at any byte (a crash while writing): every complete record before
// the cut, OK, and a clean end exactly when the cut is at a boundary.
RC_GTEST_PROP(WalProperty, CutGivesCompletePrefix, ()) {
  const auto ops = *rc::gen::container<std::vector<Op>>(BinaryOp());
  std::vector<size_t> ends;
  const std::string contents = WriteLog(ops, &ends);
  const size_t cut = *Full(rc::gen::inRange<size_t>(0, contents.size() + 1));
  const LogRead read = ReadLog(contents.substr(0, cut));
  const size_t complete = static_cast<size_t>(
      std::upper_bound(ends.begin(), ends.end(), cut) - ends.begin());
  RC_ASSERT(SameRecords(read.records, ops, complete));
  RC_ASSERT(read.status.ok());
  const bool at_boundary = cut == 0 || cut == wal::kFileHeaderSize ||
                           std::find(ends.begin(), ends.end(), cut) != ends.end();
  RC_ASSERT(read.end == (at_boundary ? wal::LogEnd::kClean : wal::LogEnd::kTornTail));
}

// ------------------------------------------------------- filter and cache

// Bloom filter built through FilterBlockBuilder: no false negatives.
RC_GTEST_PROP(BloomProperty, NoFalseNegatives,
              (const std::vector<std::string>& extra)) {
  const int bits = *Full(rc::gen::inRange(1, 25));
  auto policy = BloomFilterPolicy::Create(bits);
  RC_ASSERT(policy.has_value());
  FilterBlockBuilder builder(*policy);
  std::vector<std::string> keys = *rc::gen::container<std::vector<std::string>>(AnyKey());
  keys.insert(keys.end(), extra.begin(), extra.end());
  for (const auto& k : keys) {
    builder.AddKey(k);
  }
  const std::string filter = builder.Finish();
  for (const auto& k : keys) {
    RC_ASSERT(BloomFilterPolicy::KeyMayMatch(k, filter));
  }
}

// LRU cache with any number of shards: usage never exceeds the capacity of
// the cache or of a shard, and the most recent insert of an entry that fits
// in every shard is retrievable.
RC_GTEST_PROP(LRUCacheProperty, BoundedUsageAndRecentEntryPresent,
              (const std::vector<std::pair<uint8_t, uint8_t>>& inserts)) {
  const size_t capacity = *Full(rc::gen::inRange<size_t>(1, 400));
  const int shard_bits = *Full(rc::gen::inRange(0, 5));
  LRUCache cache(capacity, shard_bits);
  size_t smallest_shard = capacity;
  for (size_t i = 0; i < cache.NumShards(); ++i) {
    smallest_shard = std::min(smallest_shard, cache.ShardCapacity(i));
  }
  for (const auto& [key, charge] : inserts) {
    const std::string k = std::to_string(key % 32);
    cache.Insert(k, std::make_shared<int>(key), charge);
    RC_ASSERT(cache.TotalCharge() <= capacity);
    for (size_t i = 0; i < cache.NumShards(); ++i) {
      RC_ASSERT(cache.GetShardStats(i).usage <= cache.ShardCapacity(i));
    }
    if (charge <= smallest_shard) {
      auto v = cache.LookupAs<int>(k);
      RC_ASSERT(v != nullptr);
      RC_ASSERT(*v == static_cast<int>(key));
    }
  }
}

// --------------------------------------------------------------------- Env

// Random sequences of file operations on existing and missing names give
// the same status codes and contents on MemEnv and on the real file system.
struct EnvOp {
  int kind;  // see RunEnvOp
  int name;
  int other;
  std::string data;
};

std::string RunEnvOp(Env* env, const std::string& dir, const EnvOp& op) {
  static const char* const kNames[] = {"a", "b", "c", "missing_dir/x"};
  const std::string path = dir + "/" + kNames[op.name];
  const std::string other = dir + "/" + kNames[op.other];
  auto code = [](const Status& s) { return std::string(StatusCodeName(s.code())); };
  switch (op.kind) {
    case 0:
      return "write " + code(WriteStringToFile(env, op.data, path, false));
    case 1: {
      std::unique_ptr<WritableFile> f;
      Status s = env->NewAppendableFile(path, &f);
      if (s.ok()) {
        s = f->Append(op.data);
        const Status c = f->Close();
        if (s.ok()) {
          s = c;
        }
      }
      return "append " + code(s);
    }
    case 2: {
      std::string contents;
      const Status s = ReadFileToString(env, path, &contents);
      return "read " + code(s) + " " + (s.ok() ? contents : "");
    }
    case 3:
      return "remove " + code(env->RemoveFile(path));
    case 4:
      if (path == other) {
        return "skip";
      }
      return "rename " + code(env->RenameFile(path, other));
    case 5: {
      uint64_t size = 0;
      const Status s = env->GetFileSize(path, &size);
      return "size " + code(s) + " " + (s.ok() ? std::to_string(size) : "");
    }
    case 6:
      return std::string("exists ") + (env->FileExists(path) ? "1" : "0");
    default: {
      std::vector<std::string> names;
      const Status s = env->GetChildren(dir, &names);
      std::sort(names.begin(), names.end());
      std::string out = "children " + code(s);
      for (const auto& n : names) {
        out += " " + n;
      }
      return out;
    }
  }
}

RC_GTEST_PROP(EnvProperty, MemEnvBehavesLikeTheFileSystem, ()) {
  const auto ops = *rc::gen::container<std::vector<EnvOp>>(rc::gen::build<EnvOp>(
      rc::gen::set(&EnvOp::kind, rc::gen::inRange(0, 8)),
      rc::gen::set(&EnvOp::name, rc::gen::inRange(0, 4)),
      rc::gen::set(&EnvOp::other, rc::gen::inRange(0, 4)),
      rc::gen::set(&EnvOp::data, rc::gen::arbitrary<std::string>())));

  static std::atomic<int> counter{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::string real_dir =
      (std::filesystem::temp_directory_path() /
       ("lsm_env_prop_" + std::to_string(stamp) + "_" +
        std::to_string(counter.fetch_add(1))))
          .generic_string();
  struct Cleanup {
    std::string dir;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }
  } cleanup{real_dir};

  auto mem = NewMemEnv();
  Env* real = Env::Default();
  RC_ASSERT(mem->CreateDir("/mem/dir").ok());
  RC_ASSERT(real->CreateDir(real_dir).ok());
  for (const EnvOp& op : ops) {
    const std::string want = RunEnvOp(real, real_dir, op);
    const std::string got = RunEnvOp(mem.get(), "/mem/dir", op);
    RC_ASSERT(got == want);
  }
}

// ------------------------------------------------------------------ engine

KVMap ScanAll(StorageEngine* db) {
  KVMap out;
  auto it = db->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace(std::string(it->key()), std::string(it->value()));
  }
  RC_ASSERT(it->status().ok());
  return out;
}

// P-04: compaction does not change what a scan returns; and the engine
// agrees with a std::map model before and after it.
RC_GTEST_PROP(EngineProperty, P04_ScanIsTheSameAfterCompaction,
              (const std::vector<Op>& ops)) {
  auto env = NewMemEnv();
  Options options;
  options.env = env.get();
  options.write_buffer_size = 1024;
  options.block_size = *Full(rc::gen::inRange<size_t>(16, 512));
  options.level0_compaction_trigger = 1000;  // compact only when asked
  options.level0_stop_writes_trigger = 1001;
  options.target_file_size = *Full(rc::gen::inRange<size_t>(64, 4096));
  const int flush_every = *Full(rc::gen::inRange(1, 30));
  std::unique_ptr<StorageEngine> db;
  RC_ASSERT(StorageEngine::Open("/db", options, &db).ok());

  KVMap model;
  for (size_t i = 0; i < ops.size(); ++i) {
    const Op& op = ops[i];
    if (op.is_delete) {
      RC_ASSERT(db->Delete(op.key).ok());
      model.erase(op.key);
    } else {
      RC_ASSERT(db->Put(op.key, op.value).ok());
      model[op.key] = op.value;
    }
    if ((i + 1) % static_cast<size_t>(flush_every) == 0) {
      RC_ASSERT(db->FlushMemTable().ok());
    }
  }
  const KVMap before = ScanAll(db.get());
  RC_ASSERT(before == model);
  RC_ASSERT(db->CompactAll().ok());
  RC_ASSERT(db->GetStats().level0_files == 0u);
  RC_ASSERT(db->CheckInvariants().ok());
  RC_ASSERT(ScanAll(db.get()) == before);
  for (const auto& key : AlphabetKeys()) {
    std::string value;
    const Status s = db->Get(key, &value);
    const auto it = model.find(key);
    if (it == model.end()) {
      RC_ASSERT(s.is_not_found());
    } else {
      RC_ASSERT(s.ok());
      RC_ASSERT(value == it->second);
    }
  }
  RC_ASSERT(db->Close().ok());
}

}  // namespace
}  // namespace lsm
