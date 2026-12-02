# database-bplus-tree

[![CI](https://github.com/AhmadElAmeer/database-bplus-tree/actions/workflows/ci.yml/badge.svg)](https://github.com/AhmadElAmeer/database-bplus-tree/actions/workflows/ci.yml)

A disk-resident B+ tree in C++20 that maps byte-string keys (1–255 bytes) to values (up to 1 KiB). It stores everything in 4 KiB pages in a single file and has:
- an LRU buffer pool;
- CRC-32 checksums on every page;
- insert, replace, delete with merge and redistribution;
- range scans along a linked leaf chain;
- a free list that reuses deleted pages.

There are no dependencies. A command-line tool, `bptctl`, is included, and a benchmark compares the tree against `std::map` and SQLite.

```
$ bptctl fruit.db put apple red
$ bptctl fruit.db put banana yellow
$ printf 'cherry\tdark red\ndate\tbrown\n' | bptctl fruit.db load
loaded 2 pairs
$ bptctl fruit.db scan b d
banana	yellow
cherry	dark red
$ bptctl fruit.db check
keys 4
height 1
pages 2 (1 leaves, 0 internal, 0 free)
leaf fill 1.44608%
internal fill 0%
all invariants hold
```

## Problem

Every relational database stores its tables and indexes in B+ trees, and the textbook version leaves out most of what makes them hard:
- **Variable-length keys.** A new separator can be longer than the one it replaces, so a delete can make a parent *overflow* and split.
- **Rebalancing by bytes, not entry counts.**
- **Keeping the leaf chain and the free list consistent** through every split and merge.
- **Noticing when the file on disk is damaged.**

This project implements all of that. It is tested against `std::map` with an invariant checker that walks every page after thousands of operations, and it is measured against SQLite.

## Key results

**Correctness**
- **Model comparison:** 510,000 random operations across 5 configurations (puts, replacements, deletes, lookups, range scans) match `std::map` exactly. The configurations range from a 4-page buffer pool (constant eviction) to 256 pages, and from 2-byte keys to 255-byte binary keys with 1 KiB values.
- **Full verification every 2,000 operations,** and the file is closed and reopened every 25,000.
- **Every rebalancing path is exercised and counted.** Deleting 95% of a 6,000-key tree with long keys performs 371 leaf merges, 6 leaf redistributions, 25 internal merges, 3 internal redistributions and 1 root shrink.
- **Emptying a 20,000-key tree** (ascending, descending or random order) returns every page except the meta page and root to the free list. Refilling it reuses those pages, so the file doesn't grow.
- **A cold point lookup reads exactly one page per level.**
- **Corruption is detected:**
  - a flipped byte in a node page;
  - a file that isn't page-aligned;
  - an all-zero file (its checksum doesn't match).

**Fill factor: why databases special-case appends.** 50,000 inserts, measured by `check()`:

| Insert order | Split at the byte midpoint | With the append split |
|---|---:|---:|
| Sequential keys | 50.2% full | **99.6%** full |
| Random keys | 66.9% | 66.9% |

- **Random inserts** settle near the theoretical ln 2 ≈ 69% (Yao, 1978).
- **Sequential inserts with an even split** leave every page half empty forever.
- **The append split** fixes that: inserting at the right edge of the tree splits off just the new entry. At 1,000,000 sequential keys, the file is 42 MiB instead of 85 MiB and inserts are 48% faster. SQLite has a similar special case ("quick balance").

**Benchmark** (1,000,000 random 8-byte keys, 32-byte values; 2-core Xeon at 2.3 GHz, everything in the OS page cache; [docs/bench.txt](docs/bench.txt)):

| Engine | Random insert | Random point lookup | Range scans (100 keys each) | File |
|---|---:|---:|---:|---:|
| This tree, 1 MiB pool | 37,592 /s | 92,769 /s (1.03 page reads per lookup) | 2.6 M keys/s | 61.2 MiB |
| This tree, 256 MiB pool | 115,187 /s | **762,065 /s** | 6.8 M keys/s | 61.2 MiB |
| `std::map` (in memory) | 768,191 /s | 600,229 /s | 5.3 M keys/s | — |
| SQLite, 1 MiB cache | 381,998 /s | 261,475 /s | 10.0 M keys/s | 49.4 MiB |
| SQLite, 256 MiB cache | 711,116 /s | 259,807 /s | 8.2 M keys/s | 49.4 MiB |

SQLite runs as a `WITHOUT ROWID` table (itself a B-tree) with the journal and fsync off, in one transaction. Neither side pays for durability, so this compares data structures.

- **Cached lookups beat `std::map`.** A lookup walks each page's packed entries in place, without allocating, and 4 KiB pages are friendlier to the CPU cache than a red-black tree's pointer chasing.
- **Lookups beat SQLite's,** but SQLite's per-statement cost (bind, step, reset through its bytecode engine) dominates its lookups, so that comparison favours a bare API.
- **Inserts are 6–10× slower than SQLite's.** Each change decodes the whole node into a vector of strings and re-encodes it. That keeps the code short and easy to verify, and it's the first thing to change for speed. SQLite edits slotted pages in place.
- **The file is 24% bigger than SQLite's,** at 69% fill, with no key compression.
- **A small pool costs a `pread` plus a 4 KiB checksum per miss,** which is why the 1 MiB-pool rows are 2.6–8× slower.

## Overview

| Operation | How |
|---|---|
| `get(key)` | Descend from the root, walking the packed entries of each page in place (no decoding) |
| `put(key, value)` | Insert or replace at the leaf. An overfull node splits at its byte midpoint, or at the right edge for appends. Splits propagate up; a root split adds a level |
| `erase(key)` | Remove at the leaf. A node that drops below a quarter full is merged with a neighbour if both fit in one page, otherwise their entries are redistributed evenly. Merges propagate up; an internal root with one child is removed |
| `scan(lo, hi, fn)` | Descend to `lo`, then follow the leaf chain until `hi` |
| `check()` | Verifies every invariant (below) and reports height, page counts and fill |

**Invariants checked by `check()`:**
- all leaves are at the same depth;
- keys are strictly increasing, and each child's keys lie between its separators;
- the leaf chain matches the tree order, and its back links match;
- every page is reachable exactly once or is on the free list (no leaks, no cycles);
- the stored key count is correct;
- every node except the root and the rightmost path is at least a quarter full.

## Tech stack

- **C++20,** no dependencies.
- **CMake,** with `-Wall -Wextra -Wpedantic -Werror`.
- **GCC and Clang,** with AddressSanitizer and UBSan.
- **SQLite** (optional), only for the benchmark.
- **GitHub Actions.**

## Architecture

```
include/bpt/pager.hpp   Pager: file of 4 KiB pages, LRU buffer pool, CRC-32 per page, I/O counters
include/bpt/btree.hpp   BTree: get / put / erase / scan / check, Options, Counters
src/btree.cpp           node encoding, lookup, finish() (store or split), rebalance(), free list, check()
src/bptctl.cpp          command-line tool
bench/bench.cpp         against std::map and SQLite
tests/test_btree.cpp    unit, differential and property tests
tests/cli_test.sh       bptctl end to end
```

**Page layout** (little-endian):

```
page 0 (meta):  crc | type=4 | magic "BPTREE\0\1" | root | height | key count | free-list head | page size
node page:      crc | type (1 leaf, 2 internal) | key count | next leaf / leftmost child | previous leaf
                then packed entries:  leaf      u16 klen, u16 vlen, key, value
                                      internal  u16 klen, u32 child, key
free page:      crc | type=3 | next free page
```

- **One function stores every changed node.** `finish()` writes the node back. If it no longer fits, it splits it and returns the separator, and the parent absorbs it the same way on the way back up. If the node shrank below a quarter full, it tells the parent to rebalance it.
- **Deletes can split too.** Inserts and deletes go through that same path, so a delete whose redistribution produces a longer separator can split the parent. Fixed-size-key B+ trees never hit that case.

## Installation

```bash
git clone https://github.com/AhmadElAmeer/database-bplus-tree
cd database-bplus-tree
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

For the SQLite comparison, install `libsqlite3-dev` before running `cmake`. Without it, the benchmark simply skips SQLite.

## Usage

```bash
build/bptctl my.db put user:1 Ahmad
build/bptctl my.db get user:1
build/bptctl my.db del user:1
build/bptctl my.db scan "user:" "user;"      # every key starting with "user:"
build/bptctl my.db stats
build/bpt_bench 1000000
```

From C++:

```cpp
#include "bpt/btree.hpp"

bpt::BTree t("data.db", {.pool_pages = 1024, .rightmost_split = true});
t.put("user:1", "Ahmad");
if (auto v = t.get("user:1")) std::cout << *v << "\n";
t.scan("user:", "user;", [](std::string_view k, std::string_view v) { return true; });
t.flush();   // also done by the destructor
```

## Testing

```bash
ctest --test-dir build --output-on-failure    # 125,939 checks, about 17 s
python3 scripts/mutants.py                     # plants 26 bugs, one at a time
```

**Tests**
- **Differential:** random operations against `std::map` in five configurations, with `check()` and reopening throughout.
- **Basics:** put, get, replace, delete and empty values.
- **Limits:** the largest entries (255-byte keys, 1 KiB values) still fit at least three to a page; oversize input is rejected.
- **Ordering:** binary keys sort like `memcmp`.
- **Full emptying:** in three orders, with page reuse.
- **Fill factors:** sequential and random inserts, with and without the append split.
- **Persistence and I/O:** contents survive closing and reopening, and a cold lookup reads one page per level.
- **Corruption detection.**
- **Shrinking values:** values replaced by shorter ones trigger rebalancing without any delete.
- **Rebalancing paths:** every one occurs.
- **Splitting by bytes:** pages whose entry sizes vary a lot still split correctly.
- **Scans:** bounds and early stop.
- **CLI:** an end-to-end script.

CI runs everything with GCC and Clang, and again under AddressSanitizer and UBSan.

**Planted bugs: 26 of 26 caught.** The first run missed two:
- an internal redistribution that pushed up the wrong separator;
- splitting a leaf by entry count instead of bytes.

Both were missing tests, now added: the delete-heavy long-key test, and a page of mixed small and 1 KiB entries.

**Bugs found while building:**
1. **Separators that grow.** A delete-path redistribution can install a longer separator in the parent, which then no longer fits. The fix routes deletes through the same split path as inserts.
2. **Append splits undone.** The fresh right half of an append split was immediately "rebalanced" back to half-full pages, because it looked underfull. Now only a node that *shrank* asks for rebalancing.

## Technical challenges and design decisions

- **Decode, modify, re-encode.** Every change decodes the whole node, edits a vector and re-encodes it. That's simple and easy to verify; it costs insert speed. Lookups don't decode: they compare bytes in place.
- **Byte-based fill rules.** "At least a quarter full" is measured in bytes, and the maximum entry size (1,283 bytes) is chosen so both halves of any split and any redistribution meet it. The rightmost path is exempt, because of the append split.
- **The append split** works at every level. Internal nodes on the rightmost path keep one key on the right side.
- **Checksums on every page** catch silent corruption and torn writes on read. They don't give crash *consistency*: a crash in the middle of a split can leave the tree inconsistent. A write-ahead log is the plan for the Day 30 capstone.
- **The buffer pool hands out copies** (`read`, `write`). The one exception is `view`, a reference valid until the next pager call, used by lookups. That rules out the dangling-pointer bugs that pin counts usually exist to prevent.

## Future improvements

- **A write-ahead log** for atomic, durable operations (Day 30 capstone), and a snapshot checker that runs `check()` after a simulated crash at every write.
- **Slotted pages with in-place edits** to close the insert-speed gap with SQLite; prefix compression to close the file-size gap.
- **Overflow pages** for values larger than 1 KiB.
- **Concurrency:** latch coupling ("crabbing") for concurrent readers and writers.

## What this project teaches

- **How database storage engines lay out data:** pages, meta page, free list, checksums, a buffer pool with eviction.
- **B+ tree algorithms in full,** including variable-length keys, deletion with merge and redistribution, and root growth and shrinkage.
- **Why databases special-case sequential inserts,** and the ln 2 fill factor of random inserts.
- **Verification by model comparison and a whole-structure invariant checker,** plus sanitizers and planted bugs.

## License

MIT
