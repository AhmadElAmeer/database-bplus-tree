// Tests for the pager and the B+ tree. Plain C++, no framework:
// each test is a function; CHECK records a failure and carries on.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <unistd.h>

#include "bpt/btree.hpp"

using namespace bpt;
namespace fs = std::filesystem;

static int failures = 0, checks = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        checks++;                                                                         \
        if (!(cond)) {                                                                    \
            failures++;                                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed\n";    \
        }                                                                                 \
    } while (0)

template <class E, class F>
static bool throws(F f) {
    try {
        f();
    } catch (const E&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

struct TempFile {
    std::string path;
    TempFile() {
        static int n = 0;
        path = (fs::temp_directory_path() / ("bpt_test_" + std::to_string(::getpid()) + "_" + std::to_string(n++) + ".db")).string();
        fs::remove(path);
    }
    ~TempFile() { fs::remove(path); }
};

static std::string rand_bytes(std::mt19937& rng, std::size_t lo, std::size_t hi, bool binary = false) {
    std::size_t n = std::uniform_int_distribution<std::size_t>(lo, hi)(rng);
    std::string s(n, 'a');
    for (auto& c : s) c = binary ? char(rng() & 0xFF) : char('a' + rng() % 26);
    return s;
}

// Everything in the tree, by scanning, must equal the model.
static bool same_contents(BTree& t, const std::map<std::string, std::string>& m) {
    auto it = m.begin();
    bool ok = true;
    t.scan("", "", [&](std::string_view k, std::string_view v) {
        if (it == m.end() || it->first != k || it->second != v) {
            ok = false;
            return false;
        }
        ++it;
        return true;
    });
    return ok && it == m.end() && t.size() == m.size();
}

static void test_basics() {
    TempFile f;
    BTree t(f.path);
    CHECK(t.size() == 0);
    CHECK(!t.get("a"));
    CHECK(!t.erase("a"));
    t.put("b", "2");
    t.put("a", "1");
    t.put("c", "3");
    CHECK(t.get("a") == "1" && t.get("b") == "2" && t.get("c") == "3");
    t.put("b", "two");                         // replace
    CHECK(t.get("b") == "two" && t.size() == 3);
    CHECK(t.erase("b") && !t.get("b") && t.size() == 2);
    t.put("e", "");                            // empty value is a value
    CHECK(t.get("e") == "");
    auto st = t.check();
    CHECK(st.height == 1 && st.keys == 3 && st.pages == 2);
}

static void test_limits() {
    TempFile f;
    BTree t(f.path);
    CHECK(throws<std::invalid_argument>([&] { t.put("", "x"); }));
    CHECK(throws<std::invalid_argument>([&] { t.put(std::string(256, 'k'), "x"); }));
    CHECK(throws<std::invalid_argument>([&] { t.put("k", std::string(1025, 'v')); }));
    CHECK(!t.erase(""));
    // The largest entries still give at least three per page, so splits always work.
    for (int i = 0; i < 300; i++) t.put(std::string(250, 'k') + std::to_string(1000 + i), std::string(1024, char('a' + i % 26)));
    auto st = t.check();
    CHECK(st.keys == 300 && st.height >= 3);
    for (int i = 0; i < 300; i += 2) CHECK(t.erase(std::string(250, 'k') + std::to_string(1000 + i)));
    t.check();
}

static void test_binary_keys_sort_like_memcmp() {
    TempFile f;
    BTree t(f.path);
    std::vector<std::string> keys = {std::string("\x00", 1), std::string("\x00\x00", 2), "\x7f", "\x80", "\xff", "a", "ab",
                                     std::string("a\x00", 2), "b"};
    for (auto& k : keys) t.put(k, k);
    std::sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) {
        int c = std::memcmp(a.data(), b.data(), std::min(a.size(), b.size()));
        return c < 0 || (c == 0 && a.size() < b.size());
    });
    std::vector<std::string> got;
    t.scan("", "", [&](std::string_view k, std::string_view) {
        got.emplace_back(k);
        return true;
    });
    CHECK(got == keys);
}

// The main test: random operations against std::map, with invariant checks,
// reopening the file, and range scans compared against the model.
static void differential(std::uint32_t seed, Options opt, std::size_t ops, std::size_t key_space, std::size_t max_key,
                         std::size_t max_value, bool binary) {
    TempFile f;
    std::mt19937 rng(seed);
    std::map<std::string, std::string> model;
    std::vector<std::string> pool;                       // reuse keys so deletes and updates hit
    auto t = std::make_unique<BTree>(f.path, opt);
    for (std::size_t step = 0; step < ops; step++) {
        int op = int(rng() % 100);
        std::string k;
        if (!pool.empty() && rng() % 3) k = pool[rng() % pool.size()];
        else {
            k = rand_bytes(rng, 1, max_key, binary);
            if (pool.size() < key_space) pool.push_back(k);
        }
        if (op < 50) {
            std::string v = rand_bytes(rng, 0, max_value, binary);
            t->put(k, v);
            model[k] = v;
        } else if (op < 80) {
            bool had = model.erase(k) > 0;
            if (t->erase(k) != had) {
                CHECK(false);
                return;
            }
        } else if (op < 95) {
            auto got = t->get(k);
            auto it = model.find(k);
            if ((it == model.end()) != !got || (got && *got != it->second)) {
                CHECK(false);
                return;
            }
        } else {
            std::string lo = rand_bytes(rng, 0, 3, binary), hi = rand_bytes(rng, 0, 3, binary);
            if (!hi.empty() && hi < lo) std::swap(lo, hi);
            std::size_t limit = rng() % 20 + 1, n = 0;
            auto it = model.lower_bound(lo);
            bool ok = true;
            t->scan(lo, hi, [&](std::string_view key, std::string_view v) {
                if (it == model.end() || it->first != key || it->second != v) ok = false;
                ++it;
                return ok && ++n < limit;
            });
            if (ok && n < limit) ok = it == model.end() || (!hi.empty() && it->first >= hi);   // stopped at the right place
            if (!ok) {
                CHECK(false);
                return;
            }
        }
        if (step % 2000 == 1999) t->check();
        if (step % 25000 == 24999) {                     // close and reopen: everything must persist
            t.reset();
            t = std::make_unique<BTree>(f.path, opt);
            CHECK(same_contents(*t, model));
        }
    }
    auto st = t->check();
    CHECK(st.keys == model.size());
    CHECK(same_contents(*t, model));
    checks++;
}

static std::size_t scale = 1;   // --quick divides the random-operation counts (for sanitizer builds)

static void test_differential() {
    // small pool (constant eviction) / large pool; with and without the rightmost split;
    // small entries (deep trees, many keys per page) and large ones (few per page).
    differential(1, {4, true}, 120000 / scale, 3000, 12, 40, false);
    differential(2, {64, false}, 120000 / scale, 3000, 12, 40, false);
    differential(3, {8, true}, 60000 / scale, 800, 200, 1024, true);
    differential(4, {16, false}, 60000 / scale, 800, 255, 600, true);
    differential(5, {256, true}, 150000 / scale, 20000, 6, 8, false);
}

static void test_sequential_inserts_and_full_deletes() {
    for (bool rightmost : {true, false}) {
        for (int order = 0; order < 3; order++) {
            TempFile f;
            BTree t(f.path, {32, rightmost});
            const int n = 20000;
            char buf[16];
            for (int i = 0; i < n; i++) {
                std::snprintf(buf, sizeof buf, "%08d", i);
                t.put(buf, "value-" + std::string(buf));
            }
            auto full = t.check();
            CHECK(full.keys == n);
            std::vector<int> idx(n);
            for (int i = 0; i < n; i++) idx[i] = order == 1 ? n - 1 - i : i;
            if (order == 2) std::shuffle(idx.begin(), idx.end(), std::mt19937(7));
            for (int c = 0; c < n; c++) {
                std::snprintf(buf, sizeof buf, "%08d", idx[c]);
                CHECK(t.erase(buf));
                if (c % 997 == 0) t.check();
            }
            auto empty = t.check();
            CHECK(empty.keys == 0 && empty.height == 1);
            CHECK(empty.free_pages == empty.pages - 2);      // everything but meta and the root leaf is free
            // Refilling reuses the free pages instead of growing the file.
            for (int i = 0; i < n; i++) {
                std::snprintf(buf, sizeof buf, "%08d", i);
                t.put(buf, "value-" + std::string(buf));
            }
            auto again = t.check();
            CHECK(again.pages == full.pages);
        }
    }
}

static void test_fill_factor() {
    auto fill = [](bool rightmost, bool sequential) {
        TempFile f;
        BTree t(f.path, {64, rightmost});
        std::mt19937 rng(3);
        char buf[16];
        for (int i = 0; i < 50000; i++) {
            int k = sequential ? i : int(rng() % 100000000);
            std::snprintf(buf, sizeof buf, "%09d", k);
            t.put(buf, "0123456789");
        }
        return t.check().leaf_fill;
    };
    double seq_opt = fill(true, true), seq_plain = fill(false, true), rnd = fill(true, false);
    std::cout << "leaf fill: sequential with rightmost split " << seq_opt << ", without " << seq_plain
              << ", random " << rnd << "\n";
    CHECK(seq_opt > 0.97);
    CHECK(seq_plain > 0.45 && seq_plain < 0.55);   // classic half-full pages
    CHECK(rnd > 0.62 && rnd < 0.75);               // random inserts: about ln 2 = 0.69
}

static void test_persistence_and_pool_stats() {
    TempFile f;
    {
        BTree t(f.path, {16, true});
        for (int i = 0; i < 5000; i++) t.put("k" + std::to_string(i), std::to_string(i * i));
    }
    BTree t(f.path, {16, true});
    CHECK(t.size() == 5000);
    CHECK(t.get("k4321") == std::to_string(4321 * 4321));
    t.pager().drop_cache();
    t.pager().reset_stats();
    t.get("k1234");
    // A cold lookup reads exactly one page per level.
    CHECK(t.pager().stats().disk_reads == t.check().height);
}

static void flip_byte(const std::string& path, std::size_t offset) {
    std::fstream io(path, std::ios::in | std::ios::out | std::ios::binary);
    io.seekg(static_cast<std::streamoff>(offset));
    char c;
    io.get(c);
    io.seekp(static_cast<std::streamoff>(offset));
    io.put(char(c ^ 0x5A));
}

static void test_corruption_is_detected() {
    TempFile f;
    {
        BTree t(f.path);
        for (int i = 0; i < 2000; i++) t.put("key" + std::to_string(i), "value");
    }
    flip_byte(f.path, 3 * PAGE_SIZE + 100);                 // somewhere inside a node page
    BTree t(f.path);
    CHECK(throws<CorruptPage>([&] { t.check(); }));
    {
        TempFile g;
        std::ofstream(g.path) << "not a database, and not page aligned";
        CHECK(throws<CorruptPage>([&] { BTree x(g.path); }));
    }
    {
        TempFile g;
        std::ofstream out(g.path, std::ios::binary);
        std::string zeros(PAGE_SIZE * 2, '\0');
        out << zeros;
        out.close();
        CHECK(throws<CorruptPage>([&] { BTree x(g.path); }));   // checksum of an all-zero page doesn't match
    }
}

static void test_shrinking_values_rebalance() {
    TempFile f;
    BTree t(f.path, {32, false});
    for (int i = 0; i < 400; i++) t.put("k" + std::to_string(1000 + i), std::string(900, 'v'));
    for (int i = 0; i < 400; i++) {
        t.put("k" + std::to_string(1000 + i), "v");          // nodes shrink without any delete
        if (i % 50 == 0) t.check();
    }
    auto st = t.check();
    CHECK(st.keys == 400 && st.leaves <= 4);
}

// Long keys make internal nodes hold few entries, so deleting most of a big
// tree exercises every rebalancing path, internal redistribution included.
static void test_every_rebalancing_path() {
    TempFile f;
    BTree t(f.path, {32, false});
    std::mt19937 rng(11);
    std::map<std::string, std::string> model;
    for (int i = 0; i < 6000; i++) {
        std::string k = rand_bytes(rng, 120, 250);
        t.put(k, "v");
        model[k] = "v";
    }
    std::vector<std::string> keys;
    for (auto& kv : model) keys.push_back(kv.first);
    std::shuffle(keys.begin(), keys.end(), rng);
    for (std::size_t i = 0; i < keys.size() * 19 / 20; i++) {
        CHECK(t.erase(keys[i]));
        model.erase(keys[i]);
        if (i % 300 == 0) t.check();
    }
    t.check();
    CHECK(same_contents(t, model));
    const auto& c = t.counters();
    std::cout << "rebalancing: leaf merges " << c.leaf_merges << ", leaf redistributions " << c.leaf_redistributions
              << ", internal merges " << c.internal_merges << ", internal redistributions " << c.internal_redistributions
              << ", root shrinks " << c.root_shrinks << "\n";
    CHECK(c.leaf_merges > 0 && c.leaf_redistributions > 0 && c.internal_merges > 0 && c.internal_redistributions > 0);
    CHECK(c.root_shrinks > 0);
}

// Splitting by entry count instead of bytes overflows a page when entry sizes vary.
static void test_split_balances_bytes_not_entries() {
    TempFile f;
    BTree t(f.path, {16, false});
    for (int i = 0; i < 3; i++) t.put("z" + std::to_string(i), std::string(1000, 'Z'));
    for (int i = 0; i < 200; i++) {
        char b[8];
        std::snprintf(b, sizeof b, "a%03d", i);
        t.put(b, "x");
    }
    auto st = t.check();
    CHECK(st.keys == 203);
}

static void test_scan_bounds_and_early_stop() {
    TempFile f;
    BTree t(f.path, {8, true});
    for (int i = 0; i < 1000; i++) {
        char b[8];
        std::snprintf(b, sizeof b, "%04d", i);
        t.put(b, "");
    }
    std::vector<std::string> got;
    t.scan("0100", "0105", [&](std::string_view k, std::string_view) {
        got.emplace_back(k);
        return true;
    });
    CHECK((got == std::vector<std::string>{"0100", "0101", "0102", "0103", "0104"}));
    got.clear();
    t.scan("0998", "", [&](std::string_view k, std::string_view) {
        got.emplace_back(k);
        return true;
    });
    CHECK((got == std::vector<std::string>{"0998", "0999"}));
    int n = 0;
    t.scan("", "", [&](std::string_view, std::string_view) { return ++n < 3; });
    CHECK(n == 3);
    n = 0;
    t.scan("0500.5", "0501", [&](std::string_view, std::string_view) { return ++n, true; });
    CHECK(n == 0);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--quick") scale = 6;
    test_basics();
    test_limits();
    test_binary_keys_sort_like_memcmp();
    test_scan_bounds_and_early_stop();
    test_persistence_and_pool_stats();
    test_shrinking_values_rebalance();
    test_every_rebalancing_path();
    test_split_balances_bytes_not_entries();
    test_corruption_is_detected();
    test_fill_factor();
    test_sequential_inserts_and_full_deletes();
    test_differential();
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
