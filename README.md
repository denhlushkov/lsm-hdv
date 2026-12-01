# lsm-hdv

An embedded LSM-tree key-value storage engine written in C++20, with no
runtime dependencies.

The design document, in Ukrainian, is [docs/DESIGN.md](docs/DESIGN.md).
Section 9 of it records what is implemented, the decisions and format
details fixed during implementation, the mapping of tests to the
verification catalogue, and the results of the quality gates.

## Status

All milestones **M0–M5** of the design are implemented:

| Module | Contents |
|---|---|
| `src/util/` | Status, varint/fixed coding, CRC32 (IEEE 802.3), MurmurHash3, arena |
| `src/env/` | File system abstraction with a documented contract: real files (`Env::Default()`) and in-memory (`NewMemEnv()`) |
| `src/memtable/` | Concurrent SkipList (p = 1/4, max height 16, bidirectional iterators); MemTable with tombstones and a flush threshold |
| `src/wal/` | Write-ahead log writer and reader: versioned file header, header and record CRCs, torn-tail detection |
| `src/filter/` | Bloom filter: 10 bits/key and 7 probes using Kirsch–Mitzenmacher double hashing |
| `src/cache/` | Sharded LRU block cache (hash table + intrusive doubly linked list) |
| `src/sstable/` | Prefix-compressed data blocks with restart points; index, filter and a versioned footer; table builder and reader |
| `src/compaction/` | K-way merging iterator, compaction iterator, Level 0 → Level 1 compaction |
| `src/db/` | Internal keys, file names, flush, MANIFEST/CURRENT (`VersionSet`), the `StorageEngine` (`DBImpl`) with one background thread, recovery and snapshot iterators |

The public API is in [include/lsm/db.h](include/lsm/db.h):

```cpp
std::unique_ptr<lsm::StorageEngine> db;
lsm::Options options;  // 4 MB MemTable, 4 KB blocks, 32 MB cache, 10 bloom bits/key
lsm::Status s = lsm::StorageEngine::Open("/path/to/db", options, &db);
s = db->Put("key", "value");
std::string value;
s = db->Get("key", &value);           // OK, or NotFound
s = db->Delete("key");
for (auto it = db->Scan("a", "m"); it->Valid(); it->Next()) {  // [a, m)
  // it->key(), it->value(); check it->status() at the end
}
s = db->Close();
```

## Building and testing

You need CMake ≥ 3.20 and a C++20 compiler (tested with GCC 16 / MinGW-w64
on Windows, and with GCC 11 and Clang 14 on Linux). The build fetches
GoogleTest and RapidCheck with git. Ninja is optional; any CMake generator
works.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # add -G Ninja if you have it
cmake --build build
ctest --test-dir build --output-on-failure
```

ctest runs 392 tests: 370 GoogleTest cases (`lsm_tests`), 17 RapidCheck
properties (`lsm_property_tests`) and a smoke run of each of the 5 fuzz
targets. To replay a failing property, pass the seed that RapidCheck prints:

```sh
RC_PARAMS="seed=123456789" build/tests/lsm_property_tests
```

Options:

| Option | Default | Meaning |
|---|---|---|
| `LSM_BUILD_TESTS` | `ON` | Build the GoogleTest suite |
| `LSM_WITH_RAPIDCHECK` | `ON` | Build the property-based tests |
| `LSM_BUILD_FUZZERS` | `ON` | Build the fuzz targets with a standalone driver (any compiler; runs in ctest) |
| `LSM_LIBFUZZER` | `OFF` | Also build libFuzzer binaries of the fuzz targets (clang) |
| `LSM_BUILD_BENCHMARKS` | `ON` | Build `bench/lsm_bench` (B-01…B-03) |
| `LSM_COVERAGE` | `OFF` | Instrument for coverage: `llvm-cov` with clang, `gcov` with GCC |
| `LSM_MULL` | `OFF` | Instrument the core library for Mull (clang); set `LSM_MULL_PLUGIN` to the Mull IR frontend |
| `LSM_SANITIZE` | empty | Sanitizers to enable, e.g. `address,undefined` or `thread` (GCC/Clang) |
| `LSM_WERROR` | `OFF` | Treat warnings as errors |

On Linux, sanitizer runs may need address-space randomization turned off:
`setarch "$(uname -m)" -R ctest --test-dir build`.

## Fuzzing

Each target in [fuzz/](fuzz/) (`wal_reader`, `block`, `table`,
`version_edit`, `recovery`) checks a status oracle, not only the absence of
crashes. With clang:

```sh
cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_COMPILER=clang++ \
      -DLSM_LIBFUZZER=ON -DLSM_SANITIZE=address,undefined -DLSM_BUILD_TESTS=OFF
cmake --build build-fuzz
build-fuzz/fuzz/fuzz_table_standalone --write-seeds=corpus/table   # seed corpus
build-fuzz/fuzz/fuzz_table -max_total_time=600 corpus/table
```

Without libFuzzer, `fuzz_<target>_standalone [-runs=N] [-seed=S] [FILE|DIR]...`
runs deterministic mutations of the seeds and of the given inputs, and saves
a failing input as `fuzz-crash-input`.

## Coverage, mutation testing and benchmarks

- **Coverage (gate G-01):** configure with clang and `-DLSM_COVERAGE=ON`,
  build, then run `scripts/coverage.sh build` (set `LLVM_SUFFIX=-18` for
  versioned LLVM tools). It runs ctest, prints line and branch coverage of
  `src/`, writes an HTML report to `build/coverage-html`, and fails below
  92 % of lines or 90 % of branches.
- **Mutation testing (G-02):** see [mull.yml](mull.yml) and the `mutation`
  job in [.github/workflows/ci.yml](.github/workflows/ci.yml).
- **Benchmarks:** `build/bench/lsm_bench [--num=N] [--value_size=B]
  [--reads=R] [--dir=PATH] [--mem]` in a Release build.

CI ([.github/workflows/ci.yml](.github/workflows/ci.yml)) builds and tests
with GCC, with clang under ASan+UBSan and under TSan, and with MinGW on
Windows; it also runs the coverage gate, libFuzzer on every target, Mull
and the benchmarks.
