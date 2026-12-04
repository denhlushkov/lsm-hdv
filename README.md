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

ctest runs 474 tests: 450 GoogleTest cases (`lsm_tests`), 17 RapidCheck
properties (`lsm_property_tests`), a smoke run of each of the 5 fuzz
targets, and short runs of the crash and soak tools on the real file system
(see below). To replay a failing property, pass the seed that RapidCheck
prints:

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
| `LSM_BUILD_TOOLS` | `ON` | Build `lsm_cli`, `lsm_crashtest` and `lsm_soak` (`tools/`) |
| `LSM_COVERAGE` | `OFF` | Instrument for coverage: `llvm-cov` with clang, `gcov` with GCC |
| `LSM_MULL` | `OFF` | Mutation testing of the core library with Mull (clang); set `LSM_MULL_PLUGIN` to the Mull IR frontend |
| `LSM_SANITIZE` | empty | Sanitizers to enable, e.g. `address,undefined` or `thread` (GCC/Clang) |
| `LSM_WERROR` | `OFF` | Treat warnings as errors |

On Linux, sanitizer runs may need address-space randomization turned off:
`setarch "$(uname -m)" -R ctest --test-dir build`.

## Testing in a real environment

The unit tests run mostly on an in-memory file system, which makes their
crash and fault loops exhaustive. The programs in [tools/](tools/) run the
engine on the real file system, in real processes. They work the same on
Windows and Linux, and are built into `build/tools/`.

**Use it by hand** with `lsm_cli`. Give it a command, or none for an
interactive shell:

```sh
lsm_cli C:/data/mydb put city Kyiv
lsm_cli C:/data/mydb get city
lsm_cli C:/data/mydb              # interactive: put, get, del, scan, count,
                                  # stats, flush, compact, check, help, quit
```

**Kill a writer at random moments** with `lsm_crashtest`:

```sh
lsm_crashtest loop --rounds=200             # kill after 20-1000 ms, 200 times
lsm_crashtest loop --rounds=50 --sync       # with fsync after every write
```

Each round starts a writer process. The writer runs puts and deletes with
small MemTables, so flushes and compactions run all the time, and records
every operation that returned OK. The loop kills the writer hard
(`TerminateProcess` on Windows, `SIGKILL` on Linux), reopens the database,
and checks it:

- every acknowledged write is there, plus at most the one in flight;
- nothing else is there;
- `Get` agrees for every key, and `CheckInvariants` passes.

A kill can land anywhere: in recovery, in a write, a flush, a compaction or
a manifest update. If a round fails, the directory is kept, and you can
inspect it with `lsm_cli DIR/db` or re-run `lsm_crashtest check`.

**Run a long workload** with `lsm_soak`. It runs random puts, deletes, gets
and scans on disk, compares every result with a `std::map`, and reopens the
engine regularly:

```sh
lsm_soak --seconds=3600 --keys=200000       # an hour; prints progress every 10 s
```

Watch the printed throughput and directory size. A run that slows down or
keeps growing points to a leak of files or memory.

**Power cuts.** A killed process cannot lose data that the OS already holds;
only a power cut can. To test one, use a virtual machine:

1. Inside the VM, start a writer: `lsm_crashtest write --dir=/data/pc --start=0 --sync`.
   It fsyncs every write, then fsyncs a line for it in `/data/pc/acks.txt`.
2. After a few seconds, turn the VM off hard (Hyper-V "Turn Off", VirtualBox
   "Power off"; not a shutdown).
3. Boot the VM and run `lsm_crashtest check --dir=/data/pc`. It reads the
   count from `acks.txt` and fails if any acknowledged write was lost.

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
  jobs in [.github/workflows/ci.yml](.github/workflows/ci.yml): one per
  module, each mutating only that module and running only its unit tests.
  Results are in [docs/DESIGN.md](docs/DESIGN.md), section 9.5; every
  mutant that survived is triaged in section 9.9.
- **Benchmarks:** `build/bench/lsm_bench [--num=N] [--value_size=B]
  [--reads=R] [--dir=PATH] [--mem]` in a Release build.

CI ([.github/workflows/ci.yml](.github/workflows/ci.yml)) builds and tests
with GCC, with clang under ASan+UBSan and under TSan, and with MinGW on
Windows; it also runs the coverage gate, libFuzzer on every target, Mull
and the benchmarks.
